#include "DeadlockMatch.h"
#include "core/Log.h"
#include "core/MediaCache.h"

#include <QDeadlineTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSaveFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>

#include <zstd.h>

#include <algorithm>
#include <functional>
#include <memory>

namespace aeonis {

namespace DeadlockMatch {

namespace {
constexpr double MultikillGapSeconds = 12; // abates com até esse intervalo contam como multikill
const char *const ApiBase = "https://api.deadlock-api.com";

QString multikillName(int n)
{
    switch (n) {
    case 2: return QStringLiteral("Double Kill");
    case 3: return QStringLiteral("Triple Kill");
    case 4: return QStringLiteral("Quadra Kill");
    case 5: return QStringLiteral("Penta Kill");
    default: return n > 5 ? QStringLiteral("%1 Kills").arg(n) : QString();
    }
}

QString modeName(int matchMode)
{
    switch (matchMode) {
    case 1: return QStringLiteral("Normal");
    case 2: return QStringLiteral("Lobby privado");
    case 3: return QStringLiteral("Contra bots");
    case 4: return QStringLiteral("Ranqueada");
    default: return {};
    }
}
} // namespace

qint64 accountId(quint64 steamId64)
{
    constexpr quint64 Base = 76561197960265728ULL;
    return steamId64 > Base ? qint64(steamId64 - Base) : qint64(steamId64);
}

QString objectiveName(int id)
{
    // ECitadelTeamObjective: 1-4 guardiões, 5-8 walkers, 9 patrono, 10-11 santuários, 12-15 guardiões da base
    // (0 é o núcleo: destruído = fim da partida, não marca).
    if (id >= 1 && id <= 4)
        return QStringLiteral("Guardião");
    if (id >= 5 && id <= 8)
        return QStringLiteral("Walker");
    if (id == 9)
        return QStringLiteral("Patrono");
    if (id == 10 || id == 11)
        return QStringLiteral("Santuário");
    if (id >= 12 && id <= 15)
        return QStringLiteral("Guardião da base");
    return {};
}

Parsed parse(const QJsonObject &root, qint64 account, const EventOptions &options)
{
    Parsed out;
    const QJsonObject m = root.value(QLatin1String("match_info")).toObject();
    const QJsonArray players = m.value(QLatin1String("players")).toArray();
    QJsonObject me;
    for (const QJsonValue &v : players)
        if (v.toObject().value(QLatin1String("account_id")).toInteger() == account)
            me = v.toObject();
    const int slot = me.value(QLatin1String("player_slot")).toInt(-1);
    const int team = me.value(QLatin1String("team")).toInt(-1);
    if (me.isEmpty() || slot < 0)
        return out;
    out.ok = true;
    out.heroId = me.value(QLatin1String("hero_id")).toInt();

    QJsonObject &info = out.info;
    info.insert(QStringLiteral("kills"), me.value(QLatin1String("kills")).toInt());
    info.insert(QStringLiteral("deaths"), me.value(QLatin1String("deaths")).toInt());
    info.insert(QStringLiteral("assists"), me.value(QLatin1String("assists")).toInt());
    info.insert(QStringLiteral("level"), me.value(QLatin1String("level")).toInt());
    info.insert(QStringLiteral("cs"), me.value(QLatin1String("last_hits")).toInt());
    if (team >= 0 && m.contains(QLatin1String("winning_team")))
        info.insert(QStringLiteral("result"), m.value(QLatin1String("winning_team")).toInt(-2) == team ? QStringLiteral("Win") : QStringLiteral("Lose"));
    if (const QString mode = modeName(m.value(QLatin1String("match_mode")).toInt()); !mode.isEmpty())
        info.insert(QStringLiteral("mode"), mode);
    info.insert(QStringLiteral("matchId"), double(m.value(QLatin1String("match_id")).toInteger()));

    // Abates: as mortes dos outros jogadores em que o matador foi este jogador.
    QList<double> kills;
    for (const QJsonValue &v : players) {
        const QJsonObject p = v.toObject();
        for (const QJsonValue &d : p.value(QLatin1String("death_details")).toArray()) {
            const QJsonObject death = d.toObject();
            const double t = death.value(QLatin1String("game_time_s")).toDouble(-1);
            if (t < 0)
                continue;
            if (p.value(QLatin1String("player_slot")).toInt(-1) == slot)
                out.events.append({t, QStringLiteral("Morte"), options.deaths});
            else if (death.value(QLatin1String("killer_player_slot")).toInt(-1) == slot)
                kills.append(t);
        }
    }
    std::sort(kills.begin(), kills.end());
    int streak = 0;
    for (int i = 0; i < kills.size(); ++i) {
        streak = i > 0 && kills[i] - kills[i - 1] <= MultikillGapSeconds ? streak + 1 : 1;
        out.events.append({kills[i], QStringLiteral("Abate"), true});
        if (streak >= 2)
            out.events.append({kills[i], multikillName(streak), true});
    }
    // Objetivos inimigos destruídos (`team` é o dono da estrutura).
    for (const QJsonValue &v : m.value(QLatin1String("objectives")).toArray()) {
        const QJsonObject o = v.toObject();
        const double t = o.value(QLatin1String("destroyed_time_s")).toDouble();
        const QString name = objectiveName(o.value(QLatin1String("team_objective_id")).toInt(-1));
        if (t > 0 && !name.isEmpty() && o.value(QLatin1String("team")).toInt(team) != team)
            out.events.append({t, name, false});
    }
    for (const QJsonValue &v : m.value(QLatin1String("mid_boss")).toArray()) {
        const QJsonObject b = v.toObject();
        const double t = b.value(QLatin1String("destroyed_time_s")).toDouble();
        if (t > 0 && b.value(QLatin1String("team_claimed")).toInt(-1) == team)
            out.events.append({t, QStringLiteral("Chefe do meio"), false});
    }
    std::stable_sort(out.events.begin(), out.events.end(), [](const Event &a, const Event &b) { return a.gameTime < b.gameTime; });

    for (const QJsonValue &v : m.value(QLatin1String("match_pauses")).toArray()) {
        const QJsonObject p = v.toObject();
        const double length = p.value(QLatin1String("pause_duration_s")).toDouble();
        if (length > 0)
            out.pauses.append({p.value(QLatin1String("game_time_s")).toDouble(), length});
    }
    return out;
}

QDateTime wallTime(const QDateTime &clockZero, double gameTime, const QList<std::pair<double, double>> &pauses)
{
    double paused = 0;
    for (const auto &[at, length] : pauses)
        if (at < gameTime)
            paused += length;
    return clockZero.addMSecs(qint64((gameTime + paused) * 1000));
}

QList<double> assistTimes(const QByteArray &kills, const QByteArray &controllers, const QJsonObject &metadata, qint64 account)
{
    constexpr double TickRate = 64;
    constexpr qint64 EntityMask = 0x3FFF; // os 14 bits baixos do handle são o índice da entidade
    QHash<qint64, qint64> accountOf; // entidade do herói -> conta
    for (const QByteArray &line : controllers.split('\n')) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        const qint64 steam = o.value(QLatin1String("m_steamID")).toInteger();
        const qint64 entity = o.value(QLatin1String("m_hHeroPawn")).toInteger(EntityMask) & EntityMask;
        if (steam > 0 && entity != EntityMask)
            accountOf.insert(entity, accountId(quint64(steam)));
    }
    struct Kill { double seconds; bool assisted; };
    QHash<qint64, QList<Kill>> byVictim;
    for (const QByteArray &line : kills.split('\n')) {
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        if (!o.contains(QLatin1String("tick")))
            continue;
        bool assisted = false;
        for (const QJsonValue &a : o.value(QLatin1String("entindex_assisters")).toArray())
            assisted = assisted || accountOf.value(a.toInteger(-1), -1) == account;
        byVictim[accountOf.value(o.value(QLatin1String("entindex_victim")).toInteger(-1), -1)]
            .append({o.value(QLatin1String("tick")).toDouble() / TickRate, assisted});
    }
    // A n-ésima morte de cada jogador é a mesma nos dois lados: dá o instante exato, com pausas e tudo.
    QHash<qint64, QList<double>> deaths;
    for (const QJsonValue &v : metadata.value(QLatin1String("match_info")).toObject().value(QLatin1String("players")).toArray()) {
        const QJsonObject p = v.toObject();
        QList<double> &list = deaths[p.value(QLatin1String("account_id")).toInteger()];
        for (const QJsonValue &d : p.value(QLatin1String("death_details")).toArray())
            if (const double t = d.toObject().value(QLatin1String("game_time_s")).toDouble(-1); t >= 0)
                list.append(t);
        std::sort(list.begin(), list.end());
    }
    QList<double> times;
    for (auto it = byVictim.begin(); it != byVictim.end(); ++it) {
        QList<Kill> &list = it.value();
        const QList<double> known = deaths.value(it.key());
        if (list.size() != known.size()) // replay e metadata discordam: melhor sem marcador do que no lugar errado
            continue;
        std::sort(list.begin(), list.end(), [](const Kill &a, const Kill &b) { return a.seconds < b.seconds; });
        for (int i = 0; i < list.size(); ++i)
            if (list[i].assisted)
                times.append(known[i]);
    }
    std::sort(times.begin(), times.end());
    return times;
}

void addAssists(Parsed &parsed, const QList<double> &times, bool highlight)
{
    for (double t : times)
        parsed.events.append({t, QStringLiteral("Assistência"), highlight});
    std::stable_sort(parsed.events.begin(), parsed.events.end(), [](const Event &a, const Event &b) { return a.gameTime < b.gameTime; });
}

QByteArray unzstd(const QByteArray &data)
{
    constexpr qsizetype MaxSize = 8 << 20;
    const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    if (!ctx || data.isEmpty())
        return {};
    QByteArray out, chunk(qsizetype(ZSTD_DStreamOutSize()), Qt::Uninitialized);
    ZSTD_inBuffer in{data.constData(), size_t(data.size()), 0};
    for (;;) {
        ZSTD_outBuffer o{chunk.data(), size_t(chunk.size()), 0};
        const size_t before = in.pos;
        const size_t left = ZSTD_decompressStream(ctx.get(), &o, &in);
        if (ZSTD_isError(left) || out.size() + qsizetype(o.pos) > MaxSize)
            return {};
        out.append(chunk.constData(), qsizetype(o.pos));
        if (in.pos == in.size && left == 0)
            return out;
        if (o.pos == 0 && in.pos == before) // cortado no meio
            return {};
    }
}

} // namespace DeadlockMatch

// ---------------------------------------------------------------- consulta

static QString jobKey(const DeadlockMatchFetcher::Job &job) { return QStringLiteral("%1|%2").arg(job.matchId).arg(job.session); }

DeadlockMatchFetcher::DeadlockMatchFetcher(EventSource::Options options, const QString &pendingFile, QObject *parent)
    : QObject(parent), m_options(std::move(options)), m_pendingFile(pendingFile),
      m_base(QLatin1String(DeadlockMatch::ApiBase)), m_net(new QNetworkAccessManager(this))
{
}

int DeadlockMatchFetcher::retryDelay(const Job &job, const QDateTime &now)
{
    const qint64 age = job.queued.isValid() ? job.queued.secsTo(now) : 0;
    if (age >= GiveUpSeconds)
        return -1;
    return age < FastWindowSeconds ? RetrySeconds : SlowRetrySeconds;
}

QJsonObject DeadlockMatchFetcher::toJson(const Job &job)
{
    return QJsonObject{
        {QStringLiteral("matchId"), QString::number(job.matchId)},
        {QStringLiteral("accountId"), QString::number(job.accountId)},
        {QStringLiteral("clockZero"), job.clockZero.toUTC().toString(Qt::ISODateWithMs)},
        {QStringLiteral("session"), job.session},
        {QStringLiteral("queued"), job.queued.toUTC().toString(Qt::ISODateWithMs)},
        {QStringLiteral("steamAttempts"), job.steamAttempts},
    };
}

DeadlockMatchFetcher::Job DeadlockMatchFetcher::fromJson(const QJsonObject &o)
{
    Job job;
    job.matchId = o.value(QLatin1String("matchId")).toString().toLongLong();
    job.accountId = o.value(QLatin1String("accountId")).toString().toLongLong();
    job.clockZero = QDateTime::fromString(o.value(QLatin1String("clockZero")).toString(), Qt::ISODateWithMs).toLocalTime();
    job.session = o.value(QLatin1String("session")).toString();
    job.queued = QDateTime::fromString(o.value(QLatin1String("queued")).toString(), Qt::ISODateWithMs).toLocalTime();
    job.steamAttempts = o.value(QLatin1String("steamAttempts")).toInt();
    return job;
}

void DeadlockMatchFetcher::add(const Job &job)
{
    if (job.matchId <= 0 || job.accountId <= 0 || !job.clockZero.isValid() || job.session.isEmpty()) {
        Log::warn(QStringLiteral("Deadlock: sem dados para buscar os eventos da partida (id %1, conta %2, relógio %3).")
                      .arg(job.matchId).arg(job.accountId > 0 ? QStringLiteral("ok") : QStringLiteral("?"))
                      .arg(job.clockZero.isValid() ? QStringLiteral("ok") : QStringLiteral("?")));
        return;
    }
    if (m_seen.contains(jobKey(job))) // fim da partida e jogo fechado podem pedir a mesma
        return;
    m_seen.insert(jobKey(job));
    Job queued = job;
    if (!queued.queued.isValid())
        queued.queued = QDateTime::currentDateTime();
    setPending(queued, true);
    Log::info(QStringLiteral("Deadlock: buscando os eventos da partida %1 na deadlock-api.com.").arg(job.matchId));
    schedule(queued, FirstDelaySeconds);
}

void DeadlockMatchFetcher::resume()
{
    if (m_pendingFile.isEmpty())
        return;
    QFile f(m_pendingFile);
    if (!f.exists())
        return;
    if (!f.open(QIODevice::ReadOnly)) {
        Log::warn(QStringLiteral("Deadlock: não consegui ler %1: %2.").arg(m_pendingFile, f.errorString()));
        return;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();
    if (!doc.isArray()) { // ilegível: guarda de lado em vez de sobrescrever
        Log::warn(QStringLiteral("Deadlock: %1 ilegível; movido para .bad.").arg(m_pendingFile));
        QFile::remove(m_pendingFile + QStringLiteral(".bad"));
        QFile::rename(m_pendingFile, m_pendingFile + QStringLiteral(".bad"));
        return;
    }
    const QJsonArray list = doc.array();
    const QDateTime now = QDateTime::currentDateTime();
    int delay = 5;
    for (const QJsonValue &v : list) {
        Job job = fromJson(v.toObject());
        // A cota da Steam é do IP: reabrir o app não a renova. (Relógio do PC atrasado não pode travar a fila.)
        const QDateTime next = QDateTime::fromString(v.toObject().value(QLatin1String("steamNext")).toString(), Qt::ISODateWithMs).toLocalTime();
        if (next.isValid() && next <= now.addSecs(6 * 3600) && (!m_nextSteam.isValid() || next > m_nextSteam))
            m_nextSteam = next;
        if (!job.queued.isValid()) // arquivo editado à mão: o prazo conta de agora
            job.queued = now;
        if (job.matchId <= 0 || job.accountId <= 0 || !job.clockZero.isValid() || job.session.isEmpty()
            || m_seen.contains(jobKey(job)))
            continue;
        if (retryDelay(job, now) < 0) {
            Log::warn(QStringLiteral("Deadlock: a partida %1 não apareceu na deadlock-api.com em 48 h.").arg(job.matchId));
            continue;
        }
        m_seen.insert(jobKey(job));
        m_pending.append(job);
        Log::info(QStringLiteral("Deadlock: retomando a busca dos eventos da partida %1.").arg(job.matchId));
        schedule(job, delay);
        delay += 5; // uma de cada vez
    }
    savePending(); // tira as vencidas
}

void DeadlockMatchFetcher::setPending(const Job &job, bool pending)
{
    m_pending.removeIf([&](const Job &j) { return jobKey(j) == jobKey(job); });
    if (pending)
        m_pending.append(job);
    savePending();
}

void DeadlockMatchFetcher::savePending() const
{
    if (m_pendingFile.isEmpty())
        return;
    const bool steamBlocked = m_nextSteam.isValid() && m_nextSteam > QDateTime::currentDateTime();
    if (m_pending.isEmpty() && !steamBlocked) {
        if (QFile::exists(m_pendingFile) && !QFile::remove(m_pendingFile))
            Log::warn(QStringLiteral("Deadlock: não consegui apagar %1.").arg(m_pendingFile));
        return;
    }
    QJsonArray list;
    for (const Job &job : m_pending) {
        QJsonObject o = toJson(job);
        if (m_nextSteam.isValid())
            o.insert(QStringLiteral("steamNext"), m_nextSteam.toUTC().toString(Qt::ISODateWithMs));
        list.append(o);
    }
    if (list.isEmpty()) // fila vazia: guarda só o ritmo da Steam para a próxima partida (sem id, a retomada ignora)
        list.append(QJsonObject{{QStringLiteral("steamNext"), m_nextSteam.toUTC().toString(Qt::ISODateWithMs)}});
    QSaveFile f(m_pendingFile);
    if (!f.open(QIODevice::WriteOnly) || f.write(QJsonDocument(list).toJson()) < 0 || !f.commit())
        Log::warn(QStringLiteral("Deadlock: não consegui gravar %1: %2.").arg(m_pendingFile, f.errorString()));
}

void DeadlockMatchFetcher::schedule(const Job &job, int seconds)
{
    QTimer::singleShot(seconds * 1000, this, [this, job] { fetch(job); });
}

bool DeadlockMatchFetcher::steamAllowed(const Job &job, const QDateTime &now) const
{
    const auto oldEnough = [&](const Job &j) { return j.queued.secsTo(now) >= FirstSteamSeconds; };
    if (!oldEnough(job) || (m_nextSteam.isValid() && now < m_nextSteam))
        return false;
    // Uma vaga por vez: vai para a partida que menos tentou, a não ser que ela não a use (API com erro só para ela).
    if (m_nextSteam.isValid() && m_nextSteam.secsTo(now) > 2 * SlowRetrySeconds)
        return true;
    return std::none_of(m_pending.begin(), m_pending.end(), [&](const Job &j) {
        return j.matchId != job.matchId && oldEnough(j) && j.steamAttempts < job.steamAttempts;
    });
}

void DeadlockMatchFetcher::fetch(Job job, bool steam)
{
    if (steam) {
        ++job.steamAttempts;
        m_nextSteam = QDateTime::currentDateTime().addSecs(SteamIntervalSeconds);
        setPending(job, true);
    } else {
        ++job.attempts;
    }
    QNetworkRequest req(QUrl(QStringLiteral("%1/v1/matches/%2/metadata%3").arg(m_base).arg(job.matchId)
                                 .arg(steam ? QString() : QStringLiteral("?disable_steam=true"))));
    req.setTransferTimeout(60000);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Aeonis"));
    QNetworkReply *r = m_net->get(req);
    connect(r, &QNetworkReply::finished, this, [this, r, job, steam] {
        r->deleteLater();
        const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject root = status == 200 ? QJsonDocument::fromJson(r->readAll()).object() : QJsonObject();
        if (!root.contains(QLatin1String("match_info"))) {
            // Ainda não publicada (404), limite (429), servidor/proxy (5xx, 403) ou rede (0): tenta de novo até o
            // prazo. Qualquer status serve: desistir cedo perderia a partida, e o ritmo das tentativas é baixo.
            const QDateTime now = QDateTime::currentDateTime();
            if (steam && status == 429) {
                const int wait = qMax(int(SteamBlockedSeconds), qMin(r->rawHeader("retry-after").toInt(), 6 * 3600));
                m_nextSteam = now.addSecs(wait);
                savePending();
            }
            if (!steam && status == 404 && steamAllowed(job, now)) {
                fetch(job, true);
                return;
            }
            const int delay = retryDelay(job, now);
            if (steam || job.attempts == 1 || job.attempts % 10 == 0 || delay < 0)
                Log::info(QStringLiteral("Deadlock: partida %1 ainda indisponível na deadlock-api.com (tentativa %2%3, status %4%5).")
                              .arg(job.matchId).arg(steam ? job.steamAttempts : job.attempts)
                              .arg(steam ? QStringLiteral(" via Steam") : QString()).arg(status)
                              .arg(status == 0 ? QStringLiteral(", ") + r->errorString() : QString()));
            if (delay >= 0) {
                schedule(job, delay);
            } else {
                setPending(job, false);
                Log::warn(QStringLiteral("Deadlock: desisti dos eventos da partida %1 (último status %2).").arg(job.matchId).arg(status));
            }
            return;
        }
        const DeadlockMatch::Parsed parsed = DeadlockMatch::parse(root, job.accountId, m_options());
        if (!parsed.ok) {
            setPending(job, false);
            Log::warn(QStringLiteral("Deadlock: jogador não encontrado na partida %1.").arg(job.matchId));
            return;
        }
        if (parsed.info.value(QLatin1String("assists")).toInt() > 0)
            fetchAssists(job, parsed, root);
        else
            finish(job, parsed);
    });
}

namespace {
/// Resultado de um pedido: status HTTP e corpo (limitado).
void onReply(QObject *owner, QNetworkReply *r, std::function<void(int, const QByteArray &)> done)
{
    QObject::connect(r, &QNetworkReply::finished, owner, [r, done = std::move(done)] {
        r->deleteLater();
        done(r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(), r->read(4 << 20));
    });
}

QNetworkRequest apiRequest(const QString &url)
{
    QNetworkRequest req{QUrl(url)};
    req.setTransferTimeout(30000);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Aeonis"));
    return req;
}
} // namespace

void DeadlockMatchFetcher::fetchAssists(const Job &job, const DeadlockMatch::Parsed &parsed, const QJsonObject &metadata, int attempt)
{
    // A consulta roda no servidor (baixa e lê o replay, ~1 min). Qualquer falha tenta de novo algumas vezes e, no
    // fim, entrega a partida sem as assistências: elas nunca seguram os abates.
    const auto failed = [this, job, parsed, metadata, attempt](const QString &why) {
        Log::info(QStringLiteral("Deadlock: assistências da partida %1 indisponíveis (tentativa %2: %3).").arg(job.matchId).arg(attempt).arg(why));
        if (attempt < DemoTries)
            QTimer::singleShot(DemoRetrySeconds * 1000, this, [=, this] { fetchAssists(job, parsed, metadata, attempt + 1); });
        else
            finish(job, parsed);
    };
    const auto results = [this, job, parsed, metadata, failed](const QJsonArray &urls) {
        QList<QUrl> files;
        for (const QJsonValue &v : urls) {
            const QUrl u(v.toString());
            if (u.scheme() == QLatin1String("https") && u.host().endsWith(QLatin1String(".deadlock-api.com")))
                files.append(u);
        }
        if (files.size() != 2)
            return failed(QStringLiteral("resposta inesperada"));
        onReply(this, m_net->get(apiRequest(files[0].toString())), [=, this](int status, const QByteArray &kills) {
            if (status != 200)
                return failed(QStringLiteral("status %1").arg(status));
            onReply(this, m_net->get(apiRequest(files[1].toString())), [=, this](int status2, const QByteArray &controllers) {
                if (status2 != 200)
                    return failed(QStringLiteral("status %1").arg(status2));
                const QByteArray killRows = DeadlockMatch::unzstd(kills), controllerRows = DeadlockMatch::unzstd(controllers);
                if (killRows.isEmpty() || controllerRows.isEmpty()) // conexão caiu no meio do arquivo
                    return failed(QStringLiteral("arquivo incompleto"));
                const QList<double> times = DeadlockMatch::assistTimes(killRows, controllerRows, metadata, job.accountId);
                const int total = parsed.info.value(QLatin1String("assists")).toInt();
                if (times.size() != total)
                    Log::warn(QStringLiteral("Deadlock: %1 de %2 assistências localizadas na partida %3.").arg(times.size()).arg(total).arg(job.matchId));
                DeadlockMatch::Parsed all = parsed;
                DeadlockMatch::addAssists(all, times, m_options().assists);
                finish(job, all);
            });
        });
    };
    // Espera a consulta terminar: a cada 5 s, por até 3 min.
    const QDeadlineTimer deadline(3 * 60 * 1000);
    auto poll = std::make_shared<std::function<void(QString)>>();
    std::weak_ptr<std::function<void(QString)>> weak = poll;
    *poll = [this, weak, results, failed, deadline](const QString &id) {
        const auto self = weak.lock(); // mantém vivo enquanto houver espera
        QTimer::singleShot(5000, this, [=, this] {
            onReply(this, m_net->get(apiRequest(QStringLiteral("%1/v1/matches/demo/query/%2").arg(m_base, id))), [=](int, const QByteArray &body) {
                const QJsonObject o = QJsonDocument::fromJson(body).object();
                const QString state = o.value(QLatin1String("status")).toString();
                if (state == QLatin1String("done"))
                    results(o.value(QLatin1String("result_urls")).toArray());
                else if (state == QLatin1String("failed"))
                    failed(o.value(QLatin1String("error")).toString().left(200));
                else if (deadline.hasExpired())
                    failed(QStringLiteral("tempo esgotado"));
                else
                    (*self)(id);
            });
        });
    };
    const QJsonObject query{
        {QStringLiteral("match_id"), job.matchId},
        {QStringLiteral("format"), QStringLiteral("ndjson")},
        {QStringLiteral("queries"), QJsonArray{
            QStringLiteral("SELECT tick, entindex_victim, entindex_assisters FROM HeroKilledEvent ORDER BY tick"),
            QStringLiteral("SELECT DISTINCT \"m_steamID\", \"m_hHeroPawn\" FROM CCitadelPlayerController")}},
    };
    QNetworkRequest req = apiRequest(m_base + QStringLiteral("/v1/matches/demo/query"));
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    onReply(this, m_net->post(req, QJsonDocument(query).toJson(QJsonDocument::Compact)), [poll, failed](int status, const QByteArray &body) {
        // O id vai no caminho da próxima consulta: só letras e números.
        const QString id = QJsonDocument::fromJson(body).object().value(QLatin1String("job_id")).toString();
        if (id.isEmpty() || !std::all_of(id.begin(), id.end(), [](QChar c) { return c.isLetterOrNumber() || c == u'-'; }))
            return failed(QStringLiteral("status %1").arg(status));
        (*poll)(id);
    });
}

void DeadlockMatchFetcher::finish(const Job &job, const DeadlockMatch::Parsed &parsed)
{
    auto deliver = [this, job, parsed](const QString &hero) {
        Result res;
        res.job = job;
        res.info = parsed.info;
        if (!hero.isEmpty()) {
            res.info.insert(QStringLiteral("champion"), hero);
            res.info.insert(QStringLiteral("championId"), QStringLiteral("deadlock-%1").arg(parsed.heroId));
        }
        for (const DeadlockMatch::Event &e : parsed.events)
            res.events.append({DeadlockMatch::wallTime(job.clockZero, e.gameTime, parsed.pauses), e});
        Log::info(QStringLiteral("Deadlock: %1 eventos da partida %2.").arg(res.events.size()).arg(job.matchId));
        setPending(job, false);
        emit ready(res);
    };
    if (parsed.heroId <= 0) {
        deliver({});
        return;
    }
    // Nome (em português) e ícone do herói; sem eles a partida sai só com o KDA.
    QNetworkRequest req(QUrl(QStringLiteral("%1/v1/assets/heroes/%2?language=brazilian").arg(m_base).arg(parsed.heroId)));
    req.setTransferTimeout(15000);
    QNetworkReply *r = m_net->get(req);
    const QString iconPath = MediaCache::championIconPath(QStringLiteral("deadlock-%1").arg(parsed.heroId));
    connect(r, &QNetworkReply::finished, this, [this, r, deliver, iconPath] {
        r->deleteLater();
        const QJsonObject hero = r->error() == QNetworkReply::NoError ? QJsonDocument::fromJson(r->readAll()).object() : QJsonObject();
        const QString name = hero.value(QLatin1String("name")).toString();
        const QUrl icon(hero.value(QLatin1String("images")).toObject().value(QLatin1String("icon_image_small")).toString());
        // Só da CDN da própria API (o endereço vem na resposta) e com tamanho de ícone.
        const bool trusted = icon.scheme() == QLatin1String("https")
            && (icon.host() == QLatin1String("deadlock-api.com") || icon.host().endsWith(QLatin1String(".deadlock-api.com")));
        if (QFileInfo::exists(iconPath) || !trusted) {
            deliver(name);
            return;
        }
        QNetworkRequest img(icon);
        img.setTransferTimeout(15000);
        QNetworkReply *ri = m_net->get(img);
        connect(ri, &QNetworkReply::finished, this, [ri, deliver, name, iconPath] {
            ri->deleteLater();
            const QByteArray png = ri->read(2 << 20);
            if (ri->error() == QNetworkReply::NoError && png.startsWith("\x89PNG") && ri->atEnd()) {
                QSaveFile f(iconPath); // atômico: nunca fica um ícone pela metade
                if (f.open(QIODevice::WriteOnly) && f.write(png) == png.size())
                    f.commit();
            }
            deliver(name);
        });
    });
}

} // namespace aeonis
