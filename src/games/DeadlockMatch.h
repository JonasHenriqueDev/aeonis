#pragma once
// Eventos de uma partida de Deadlock depois que ela acaba. O jogo não tem API ao vivo e o console.log
// não registra abates; a deadlock-api.com (comunidade, não da Valve) publica o metadata da partida alguns
// minutos depois do fim: mortes de cada jogador (com quem matou), objetivos, chefe do meio e pausas,
// tudo em segundos do relógio da partida. As assistências não vêm com o instante no metadata: saem do replay,
// que a mesma API lê sob demanda. Só o id da partida (do console.log) vai nas consultas.

#include "EventSources.h"

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

class QNetworkAccessManager;

namespace aeonis {

namespace DeadlockMatch {

/// SteamID64 -> account id (32 bits), como a API identifica os jogadores.
qint64 accountId(quint64 steamId64);

struct Event {
    double gameTime = 0; // segundos no relógio da partida
    QString label;
    bool highlight = false; // vira clipe (abate, multikill; morte se a opção estiver ligada)
};

struct Parsed {
    bool ok = false; // achou o jogador na partida
    int heroId = 0;
    QJsonObject info; // kills, deaths, assists, level, cs, result, mode (sem o nome do herói)
    QList<Event> events; // em ordem de tempo
    QList<std::pair<double, double>> pauses; // (instante no relógio, duração em s)
};

/// Lê o JSON de /v1/matches/{id}/metadata para o jogador `accountId`.
Parsed parse(const QJsonObject &metadata, qint64 accountId, const EventOptions &options);
/// Instante real de `gameTime`: o relógio começa em `clockZero` (GameInProgress no log) e para nas pausas.
QDateTime wallTime(const QDateTime &clockZero, double gameTime, const QList<std::pair<double, double>> &pauses);
/// Instantes das assistências do jogador, em segundos do relógio da partida. `kills` e `controllers` são os
/// resultados NDJSON das consultas ao replay; as mortes do metadata alinham os ticks com o relógio.
QList<double> assistTimes(const QByteArray &kills, const QByteArray &controllers, const QJsonObject &metadata, qint64 accountId);
/// Junta as assistências aos eventos, em ordem de tempo.
void addAssists(Parsed &parsed, const QList<double> &times, bool highlight);
/// Descomprime um arquivo zstd; vazio se inválido ou grande demais.
QByteArray unzstd(const QByteArray &data);
/// Nome do objetivo destruído (`team_objective_id`); vazio = não marcar.
QString objectiveName(int id);

} // namespace DeadlockMatch

/// Consulta a API até o metadata aparecer (ou desistir) e entrega os eventos com o instante real.
/// As partidas pendentes ficam num arquivo: a API às vezes leva horas, e o app/PC pode fechar antes.
class DeadlockMatchFetcher : public QObject {
    Q_OBJECT
public:
    static constexpr int FirstDelaySeconds = 60;
    static constexpr int RetrySeconds = 90; // na primeira meia hora
    static constexpr int SlowRetrySeconds = 600; // depois dela
    static constexpr int FastWindowSeconds = 30 * 60;
    static constexpr int GiveUpSeconds = 48 * 3600;
    // Partida que a API ainda não tem: ela busca na Steam, com cota de 2 consultas por hora por IP, e as recusadas
    // (429) também contam. Por isso as tentativas acima só leem o que já foi publicado, e a Steam tem ritmo próprio.
    static constexpr int FirstSteamSeconds = 5 * 60;
    static constexpr int SteamIntervalSeconds = 31 * 60;
    static constexpr int SteamBlockedSeconds = 61 * 60; // depois de um 429: a janela inteira esvazia
    static constexpr int DemoTries = 3; // consultas ao replay (assistências) antes de entregar sem elas
    static constexpr int DemoRetrySeconds = 120;

    struct Job {
        qint64 matchId = 0;
        qint64 accountId = 0;
        QDateTime clockZero;
        QString session; // sessão do Aeonis com o vídeo da partida
        QDateTime queued; // quando entrou na fila (o prazo conta daqui)
        int attempts = 0;
        int steamAttempts = 0; // consultas que passaram pela Steam
    };
    /// Espera até a próxima tentativa; < 0 = desistir.
    static int retryDelay(const Job &job, const QDateTime &now);
    static QJsonObject toJson(const Job &job);
    static Job fromJson(const QJsonObject &o);
    struct Result {
        Job job;
        QJsonObject info; // com champion/championId quando o herói é conhecido
        QList<std::pair<QDateTime, DeadlockMatch::Event>> events;
    };

    /// `pendingFile` vazio = sem persistência (testes).
    DeadlockMatchFetcher(EventSource::Options options, const QString &pendingFile, QObject *parent = nullptr);
    void add(const Job &job);
    /// Retoma as partidas que ficaram pendentes na última execução.
    void resume();
    /// Outro endereço da API (testes).
    void setApiBase(const QString &base) { m_base = base; }

signals:
    void ready(const aeonis::DeadlockMatchFetcher::Result &result);

private:
    void schedule(const Job &job, int seconds);
    void fetch(Job job, bool steam = false);
    bool steamAllowed(const Job &job, const QDateTime &now) const;
    void fetchAssists(const Job &job, const DeadlockMatch::Parsed &parsed, const QJsonObject &metadata, int attempt = 1);
    void finish(const Job &job, const DeadlockMatch::Parsed &parsed);
    void setPending(const Job &job, bool pending);
    void savePending() const;

    EventSource::Options m_options;
    QString m_pendingFile;
    QString m_base;
    QDateTime m_nextSteam; // antes disso, nenhuma partida consulta a Steam
    QNetworkAccessManager *m_net;
    QSet<QString> m_seen; // partidas já pedidas, por sessão (uma partida pode ter mais de uma gravação)
    QList<Job> m_pending; // na fila ou aguardando a API
};

} // namespace aeonis
