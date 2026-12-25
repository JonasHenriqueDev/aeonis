#include "Clips.h"
#include "core/Log.h"
#include "core/Paths.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTimeZone>

#include <algorithm>
#include <mutex>
#include <optional>

#include <windows.h>

namespace aeonis::Clips {

namespace {

std::mutex sync;
std::optional<QSet<QString>> saved; // caminhos completos em minúsculas

// Como o saved.json foi lido: ausente (nunca houve ★ nesta pasta de dados), ok, ou ilegível.
enum class SavedState { Missing, Ok, Unreadable };
SavedState savedState = SavedState::Missing;
QSet<QString> unstarred; // ★ desmarcados ainda não tirados da cópia da pasta de vídeos
QString knownDir;        // última pasta de vídeos vista (para atualizar a cópia ao marcar/desmarcar)

QString norm(const QString &path) { return QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath()).toLower(); }

/// Prefixo normalizado dos arquivos dentro de `outputDir` (sem barra dobrada na raiz de uma unidade).
QString rootOf(const QString &outputDir)
{
    QString r = norm(QDir::cleanPath(outputDir));
    if (!r.endsWith(QLatin1Char('\\')))
        r += QLatin1Char('\\');
    return r;
}

QSet<QString> &savedSet()
{
    if (saved)
        return *saved;
    saved.emplace();
    QFile f(Paths::savedFile());
    if (!f.exists()) {
        savedState = SavedState::Missing;
    } else if (!f.open(QIODevice::ReadOnly)) {
        savedState = SavedState::Unreadable;
    } else {
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
        if (err.error != QJsonParseError::NoError || !doc.isArray()) {
            savedState = SavedState::Unreadable;
        } else {
            savedState = SavedState::Ok;
            for (const QJsonValue &v : doc.array())
                if (QFileInfo::exists(v.toString()))
                    saved->insert(norm(v.toString()));
        }
    }
    return *saved;
}

void persist()
{
    if (savedState == SavedState::Unreadable) {
        // Não some com a lista antiga: guarda o arquivo ilegível ao lado antes de gravar o novo.
        const QString backup = Paths::savedFile() + QStringLiteral(".ilegivel");
        QFile::remove(backup);
        QFile::copy(Paths::savedFile(), backup);
        Log::warn(QStringLiteral("saved.json ilegível guardado em %1").arg(QDir::toNativeSeparators(backup)));
    }
    QStringList list(saved->begin(), saved->end());
    list.sort();
    QSaveFile f(Paths::savedFile());
    if (f.open(QIODevice::WriteOnly)) {
        f.write(QJsonDocument(QJsonArray::fromStringList(list)).toJson(QJsonDocument::Compact));
        if (f.commit())
            savedState = SavedState::Ok;
        else
            Log::error(QStringLiteral("Falha ao gravar a lista de vídeos salvos"));
    } else {
        Log::error(QStringLiteral("Falha ao gravar a lista de vídeos salvos"));
    }
}

// Cópia da lista de salvos dentro da própria pasta de vídeos (caminhos relativos a ela). Outra pasta de
// dados usando a mesma pasta de vídeos (portátil, AEONIS_DATA, saved.json perdido) adota esses ★ e não os
// apaga pelo limite de armazenamento. A cópia e o saved.json se unem; só um ★ desmarcado sai da cópia.
QString folderCopyPath(const QString &outputDir) { return QDir(outputDir).filePath(QStringLiteral(".aeonis-saved.json")); }

/// Lista da pasta (caminhos completos normalizados); nullopt se o arquivo existe mas não dá para ler.
std::optional<QSet<QString>> readFolderCopy(const QString &outputDir)
{
    QFile f(folderCopyPath(outputDir));
    QSet<QString> set;
    if (!f.exists())
        return set;
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray())
        return std::nullopt;
    const QDir dir(outputDir);
    for (const QJsonValue &v : doc.array())
        if (!v.toString().isEmpty())
            set.insert(norm(dir.filePath(v.toString())));
    return set;
}

void writeFolderCopy(const QString &outputDir, const QSet<QString> &set)
{
    const QDir dir(outputDir);
    const QString root = rootOf(outputDir);
    QStringList list;
    for (const QString &p : set)
        if (p.startsWith(root))
            list.append(QDir::fromNativeSeparators(dir.relativeFilePath(p)));
    list.sort();
    const QString path = folderCopyPath(outputDir);
    QFile current(path);
    if (list.isEmpty() && !current.exists())
        return; // nada a proteger: não cria o arquivo
    const QByteArray data = QJsonDocument(QJsonArray::fromStringList(list)).toJson(QJsonDocument::Compact);
    if (current.open(QIODevice::ReadOnly) && current.readAll() == data)
        return;
    current.close();
    // QSaveFile não substitui arquivo oculto no Windows: tira o atributo antes e põe de novo depois.
    const std::wstring native = QDir::toNativeSeparators(path).toStdWString();
    SetFileAttributesW(native.c_str(), FILE_ATTRIBUTE_NORMAL);
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit())
        Log::warn(QStringLiteral("Falha ao gravar a cópia da lista de salvos em %1").arg(QDir::toNativeSeparators(path)));
    SetFileAttributesW(native.c_str(), FILE_ATTRIBUTE_HIDDEN);
}

/// Une o saved.json e a cópia da pasta de vídeos (os dois ficam iguais para essa pasta) e devolve os
/// vídeos protegidos; nullopt (não apagar nada) se alguma das listas estiver ilegível. Com `sync` travado.
std::optional<QSet<QString>> syncFolder(const QString &outputDir)
{
    QSet<QString> &set = savedSet();
    if (savedState == SavedState::Unreadable)
        return std::nullopt;
    std::optional<QSet<QString>> copy = readFolderCopy(outputDir);
    if (!copy)
        return std::nullopt;
    knownDir = outputDir;
    QSet<QString> merged = *copy;
    merged.subtract(unstarred);
    bool adopted = false;
    for (const QString &p : std::as_const(merged))
        if (!set.contains(p) && QFileInfo::exists(p)) {
            set.insert(p);
            adopted = true;
        }
    if (adopted)
        persist();
    merged.unite(set);
    writeFolderCopy(outputDir, merged);
    const QString root = rootOf(outputDir);
    for (auto it = unstarred.begin(); it != unstarred.end();)
        it = it->startsWith(root) ? unstarred.erase(it) : std::next(it);
    return merged;
}

/// Apaga de vez (sem passar pela Lixeira). Registra no log o que aconteceu.
bool discard(const QString &file)
{
    const QString shown = QDir::toNativeSeparators(file);
    if (QFile::remove(file)) {
        Log::info(QStringLiteral("Limite de armazenamento: %1 apagado").arg(shown));
        return true;
    }
    Log::warn(QStringLiteral("Limite de armazenamento: não foi possível remover %1").arg(shown));
    return false;
}

QList<QFileInfo> videos(const QString &outputDir)
{
    QList<QFileInfo> files;
    QDirIterator it(outputDir, {QStringLiteral("*.mp4")}, QDir::Files, QDirIterator::Subdirectories);
    // A pasta escolhida pode ter vídeos pessoais: eles não contam no limite nem podem ser apagados por ele.
    while (it.hasNext())
        if (const QFileInfo f = it.nextFileInfo(); isOurs(f.fileName()))
            files.append(f);
    return files;
}

} // namespace

bool isOurs(const QString &fileName)
{
    static const QRegularExpression re(QStringLiteral(R"(^.+_\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2}_.+\.mp4(\.part)?$)"),
                                       QRegularExpression::CaseInsensitiveOption);
    return re.match(fileName).hasMatch();
}

QString sanitize(const QString &s)
{
    static const QString invalid = QStringLiteral("<>:\"/\\|?*");
    QString r;
    r.reserve(s.size());
    for (QChar c : s)
        r += (c.unicode() < 32 || invalid.contains(c)) ? QLatin1Char('_') : c;
    r = r.trimmed();
    while (r.endsWith(QLatin1Char('.')))
        r.chop(1);
    return r.isEmpty() ? QStringLiteral("Clip") : r;
}

QString newPath(const QString &outputDir, const QString &game, const QString &label)
{
    const QString dir = QDir::toNativeSeparators(outputDir + QLatin1Char('/') + sanitize(game));
    QDir().mkpath(dir);
    const QString base = QStringLiteral("%1_%2_%3").arg(sanitize(game),
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss")), sanitize(label));
    QString path = dir + QLatin1Char('\\') + base + QStringLiteral(".mp4");
    for (int i = 2; QFileInfo::exists(path) || QFileInfo::exists(path + QStringLiteral(".part")); ++i)
        path = dir + QLatin1Char('\\') + QStringLiteral("%1_%2.mp4").arg(base).arg(i);
    return path;
}

bool isSaved(const QString &path)
{
    std::lock_guard lock(sync);
    return savedSet().contains(norm(path));
}

void setSaved(const QStringList &paths, bool value)
{
    std::lock_guard lock(sync);
    QSet<QString> &set = savedSet();
    for (const QString &p : paths) {
        const QString n = norm(p);
        if (value) {
            set.insert(n);
            unstarred.remove(n);
        } else {
            set.remove(n);
            unstarred.insert(n);
        }
    }
    persist();
    if (!knownDir.isEmpty() && QFileInfo(knownDir).isDir())
        syncFolder(knownDir); // a cópia da pasta acompanha na hora
}

int enforceQuota(const QString &outputDir, double maxGb)
{
    if (maxGb <= 0 || !QFileInfo(outputDir).isDir())
        return 0;
    std::lock_guard lock(sync);
    const qint64 limit = qint64(maxGb * 1024.0 * 1024.0 * 1024.0);
    // Lista de salvos em que dá para confiar; na dúvida, não apaga nada.
    const std::optional<QSet<QString>> protect = syncFolder(outputDir);
    if (!protect) {
        Log::warn(QStringLiteral("Limite de armazenamento suspenso: lista de vídeos salvos ilegível (saved.json ou .aeonis-saved.json)."));
        return 0;
    }
    const QSet<QString> &keep = *protect;
    QList<QFileInfo> files;
    for (const QFileInfo &f : videos(outputDir))
        if (!keep.contains(norm(f.absoluteFilePath())))
            files.append(f);
    std::sort(files.begin(), files.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return a.lastModified(QTimeZone::UTC) < b.lastModified(QTimeZone::UTC);
    });
    qint64 total = 0;
    for (const QFileInfo &f : files)
        total += f.size();
    int removed = 0;
    // Nunca apaga o vídeo mais recente (o que acabou de ser gravado), mesmo que sozinho passe do limite.
    for (int i = 0; i + 1 < files.size() && total > limit; ++i) {
        const qint64 size = files[i].size();
        if (discard(files[i].absoluteFilePath())) {
            total -= size;
            ++removed;
        }
    }
    return removed;
}

void reloadSaved()
{
    std::lock_guard lock(sync);
    saved.reset();
    unstarred.clear();
    knownDir.clear();
}

qint64 unsavedBytes(const QString &outputDir)
{
    if (!QFileInfo(outputDir).isDir())
        return 0;
    std::lock_guard lock(sync);
    const QSet<QString> set = syncFolder(outputDir).value_or(savedSet());
    qint64 total = 0;
    for (const QFileInfo &f : videos(outputDir))
        if (!set.contains(norm(f.absoluteFilePath())))
            total += f.size();
    return total;
}

qint64 removePartials(const QString &outputDir)
{
    if (!QFileInfo(outputDir).isDir())
        return 0;
    qint64 freed = 0;
    // Cortes e destaques de vídeos importados levam o nome do vídeo, não o do app.
    static const QRegularExpression cut(QStringLiteral(R"(_(corte\d*|destaque\d+)\.mp4(_2\.mp4)?\.part$)"));
    QDirIterator it(outputDir, {QStringLiteral("*.mp4.part")}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QFileInfo f = it.nextFileInfo();
        if ((isOurs(f.fileName()) || cut.match(f.fileName()).hasMatch()) && QFile::remove(f.absoluteFilePath())) {
            freed += f.size();
            Log::info(QStringLiteral("Removido vídeo incompleto: %1").arg(QDir::toNativeSeparators(f.absoluteFilePath())));
        }
    }
    return freed;
}

} // namespace aeonis::Clips
