#include "CaptureEngine.h"
#include "Clips.h"
#include "DesktopDuplication.h"
#include "Encoders.h"
#include "SegmentWriter.h"
#include "audio/AudioCapture.h"
#include "audio/AudioMixer.h"
#include "core/Log.h"
#include "core/Media.h"
#include "core/Paths.h"

#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStorageInfo>
#include <QUuid>

#include <algorithm>
#include <cmath>

#include <avrt.h>
#include <timeapi.h>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace aeonis {

namespace {

const QString PinFile = QStringLiteral("recording.json");

qint64 qpcNow()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

qint64 qpcFrequency()
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

int keepSecondsFor(const Settings &s)
{
    return std::max(s.replaySeconds, s.clipPreSeconds + s.clipPostSeconds + CaptureEngine::MaxExtendSeconds) + 10;
}

/// Clipes curtos ganham faststart (índice no começo); em gravações longas isso regravaria o arquivo inteiro.
constexpr int FaststartMaxSeconds = 10 * 60;
/// Recuperação que já falhou (ou foi interrompida) tantas vezes desiste: não fica regravando a cada abertura.
constexpr int MaxRecoverAttempts = 2;

/// Mesmo formato do PinInfo da versão C# (Game, Start, OutputDir): recupera buffers das duas versões.
/// `Attempts` conta as tentativas de recuperação já começadas.
bool writePin(const QString &dir, const QString &game, int start, const QString &outputDir, int attempts = 0)
{
    QJsonObject o;
    o.insert(QStringLiteral("Game"), game);
    o.insert(QStringLiteral("Start"), start);
    o.insert(QStringLiteral("OutputDir"), outputDir);
    if (attempts > 0)
        o.insert(QStringLiteral("Attempts"), attempts);
    QSaveFile f(dir + QLatin1Char('/') + PinFile);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
    return f.commit();
}

/// Folga além do tamanho dos segmentos para o MP4 caber (o faststart também regrava o índice).
constexpr qint64 SpareBytes = 64 * 1024 * 1024;

} // namespace

CaptureEngine::CaptureEngine(QObject *parent) : QObject(parent) {}

CaptureEngine::~CaptureEngine() { stopForShutdown(); }

std::vector<CaptureEngine::Segment> CaptureEngine::listSegments(const QString &dir)
{
    std::vector<Segment> result;
    QDirIterator it(dir, {QStringLiteral("seg_*.ts")}, QDir::Files);
    while (it.hasNext()) {
        const QFileInfo fi = it.nextFileInfo();
        bool ok = false;
        const int idx = fi.completeBaseName().mid(4).toInt(&ok);
        if (ok)
            result.push_back({idx, QDir::toNativeSeparators(fi.absoluteFilePath())});
    }
    std::sort(result.begin(), result.end(), [](const Segment &a, const Segment &b) { return a.index < b.index; });
    return result;
}

ClipResult CaptureEngine::concat(const std::vector<Segment> &segments, const QString &output, const std::atomic<bool> *cancel)
{
    QStringList files;
    for (const Segment &s : segments)
        files << s.path;
    const QElapsedTimer timer = [] { QElapsedTimer t; t.start(); return t; }();
    const bool faststart = int(segments.size()) * SegmentSeconds <= FaststartMaxSeconds;
    const Media::RemuxResult r = Media::concat(files, output, faststart, cancel);
    if (!r.ok) {
        Log::error(QStringLiteral("Falha ao gerar %1: %2").arg(output, r.error));
        return {};
    }
    Log::info(QStringLiteral("Salvo: %1 (%2 segmentos, %3 s, clip saved in %4 ms)")
                  .arg(output).arg(segments.size()).arg(r.duration, 0, 'f', 1).arg(timer.elapsed()));
    return {output, r.duration};
}

bool CaptureEngine::start(const QString &game, HMONITOR monitor, const Settings &settings, QString *error)
{
    std::lock_guard lock(m_mutex);
    if (m_running)
        return true;
    m_settings = settings;
    m_monitor = monitor;
    m_dir = QDir::toNativeSeparators(Paths::buffer() + QLatin1Char('/')
                                     + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz")));
    QDir().mkpath(m_dir);

    m_dup = std::make_unique<DesktopDuplication>();
    if (!m_dup->open(monitor, error)) {
        m_dup.reset();
        QDir(m_dir).removeRecursively();
        return false;
    }
    const QSize size = m_dup->size();
    m_encoder = VideoEncoder::open(settings.encoder, m_dup->device(), m_dup->adapterLuid(), size.width(), size.height(),
                                   settings.fps, settings.bitrateMbps, error);
    if (!m_encoder) {
        m_dup.reset();
        QDir(m_dir).removeRecursively();
        return false;
    }
    m_encoderLabel = m_encoder->info().label;

    std::vector<AudioCapture *> sources;
    m_audio.clear();
    if (settings.systemAudio)
        m_audio.push_back(std::make_unique<AudioCapture>(AudioCapture::Kind::Loopback, QString()));
    if (settings.microphone)
        m_audio.push_back(std::make_unique<AudioCapture>(AudioCapture::Kind::Microphone, settings.micDevice));
    for (auto it = m_audio.begin(); it != m_audio.end();) {
        QString err;
        if ((*it)->start(&err)) {
            sources.push_back(it->get());
            ++it;
        } else {
            Log::error(QStringLiteral("Áudio indisponível: %1").arg(err));
            it = m_audio.erase(it);
        }
    }
    m_mixer.reset();
    if (!sources.empty()) {
        m_mixer = std::make_unique<AudioMixer>();
        QString err;
        if (!m_mixer->open(&err)) {
            Log::error(err);
            m_mixer.reset();
        }
    }

    m_writer = std::make_unique<SegmentWriter>();
    if (!m_writer->open(m_dir, 0, m_encoder->context(), m_mixer ? m_mixer->context() : nullptr, error)) {
        for (auto &a : m_audio) a->stop();
        m_audio.clear();
        m_mixer.reset();
        m_encoder.reset();
        m_dup.reset();
        m_writer.reset();
        QDir(m_dir).removeRecursively();
        return false;
    }

    m_game = game;
    m_sessionId = QUuid::createUuid().toString(QUuid::Id128).left(12);
    m_pinStart.reset();
    m_recordingSince = {};
    m_clockStart = qpcNow();
    if (m_mixer) {
        SegmentWriter *writer = m_writer.get();
        m_mixer->start(sources, m_clockStart, [writer](AVPacket *pkt) { writer->writeAudio(pkt); });
    }
    m_videoRunning = true;
    m_videoThread = std::thread(&CaptureEngine::videoLoop, this);
    {
        std::lock_guard j(m_janitorMutex);
        m_janitorStop = false;
    }
    m_janitorThread = std::thread(&CaptureEngine::janitorLoop, this);
    m_running = true;
    Log::info(QStringLiteral("Captura iniciada: %1 (%2x%3, %4, %5 fps, %6 Mbps, áudio: %7)")
                  .arg(game).arg(size.width()).arg(size.height()).arg(m_encoderLabel).arg(settings.fps)
                  .arg(settings.bitrateMbps).arg(sources.size()));
    return true;
}

void CaptureEngine::videoLoop()
{
    timeBeginPeriod(1);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex);
    if (!mmcss)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    const qint64 freq = qpcFrequency();
    const int fps = m_settings.fps;
    const bool drawMouse = m_settings.drawMouse;
    const int64_t keyInterval = int64_t(fps) * SegmentSeconds;
    int64_t lastPts = -1;
    int64_t nextKey = 0;
    int failures = 0;
    int restarts = 0;
    SegmentWriter *writer = m_writer.get();
    const VideoEncoder::Output out = [writer](AVPacket *pkt) { writer->writeVideo(pkt); };
    QString lastError;

    while (m_videoRunning) {
        // Espera o instante do próximo quadro, absorvendo os quadros novos da tela no caminho:
        // o encoder sempre recebe a imagem mais recente, num ritmo constante de `fps`.
        const qint64 due = m_clockStart + (lastPts + 1) * freq / fps;
        for (;;) {
            const qint64 remainingMs = (due - qpcNow()) * 1000 / freq;
            if (remainingMs <= 0 || !m_videoRunning)
                break;
            const auto r = m_dup->acquire(int(std::min<qint64>(remainingMs, 50)));
            if (r == DesktopDuplication::Result::Lost)
                Sleep(DWORD(std::min<qint64>(remainingMs, 50)));
        }
        if (!m_videoRunning)
            break;
        const int64_t pts = std::max(lastPts + 1, (qpcNow() - m_clockStart) * fps / freq);
        lastPts = pts;
        const bool key = pts >= nextKey;
        if (key)
            nextKey = (pts / keyInterval + 1) * keyInterval;
        if (m_encoder->encode(m_dup->compose(drawMouse), pts, key, out)) {
            failures = 0;
            // 3 s sem conseguir gravar nada (disco cheio, unidade removida): avisa em vez de fingir que grava.
            if (writer->failures() < fps * 3)
                continue;
            m_videoRunning = false;
            const QString message = QStringLiteral("A captura parou: não foi possível gravar em disco. Confira o espaço livre.");
            Log::error(message);
            QMetaObject::invokeMethod(this, [this, message] { emit failed(message); }, Qt::QueuedConnection);
            break;
        }
        if (++failures < 3)
            continue;
        // O encoder parou (driver, GPU reiniciada): reabre até 3 vezes, como a versão C# fazia com o ffmpeg.
        failures = 0;
        if (restarts++ < 3 && reopenEncoder(&lastError)) {
            writer = m_writer.get();
            nextKey = 0;
            continue;
        }
        m_videoRunning = false;
        const QString message = QStringLiteral("A captura parou: %1").arg(lastError.isEmpty() ? QStringLiteral("o encoder de vídeo falhou") : lastError);
        Log::error(message);
        QMetaObject::invokeMethod(this, [this, message] { emit failed(message); }, Qt::QueuedConnection);
        break;
    }
    if (m_encoder)
        m_encoder->flush(out);
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
    timeEndPeriod(1);
}

bool CaptureEngine::reopenEncoder(QString *error)
{
    // Chamado na thread de vídeo. O áudio continua escrevendo no gravador (protegido por mutex).
    const int next = m_writer->currentIndex() + 1;
    m_writer->close();
    const bool hevc = m_encoder->info().hevc(); // os segmentos desta sessão já são desse codec
    m_encoder.reset();
    // Driver reiniciado: o dispositivo D3D11 antigo não volta, precisa de outro (a GPU leva alguns segundos).
    if (m_dup->device()->GetDeviceRemovedReason() != S_OK) {
        bool ok = false;
        for (int i = 0; i < 10 && !ok && m_videoRunning; ++i) {
            Sleep(1000);
            m_dup = std::make_unique<DesktopDuplication>();
            ok = m_dup->open(m_monitor, error);
        }
        if (!ok)
            return false;
    }
    const QSize size = m_dup->size();
    for (int i = 0; i < 4 && !m_encoder && (i == 0 || m_videoRunning); ++i) {
        if (i > 0)
            Sleep(1000); // a placa pode ainda estar voltando
        m_encoder = VideoEncoder::open(m_settings.encoder, m_dup->device(), m_dup->adapterLuid(), size.width(),
                                       size.height(), m_settings.fps, m_settings.bitrateMbps, error, hevc);
    }
    if (!m_encoder)
        return false;
    if (!m_writer->open(m_dir, next, m_encoder->context(), m_mixer ? m_mixer->context() : nullptr, error))
        return false;
    Log::warn(QStringLiteral("Encoder reaberto (%1).").arg(m_encoder->info().label));
    return true;
}

void CaptureEngine::janitorLoop()
{
    std::unique_lock lock(m_janitorMutex);
    while (!m_janitorStop) {
        m_janitorCv.wait_for(lock, std::chrono::seconds(2));
        if (m_janitorStop)
            break;
        if (m_busy.load() > 0)
            continue;
        QString dir;
        int keepFrom = 0;
        {
            std::lock_guard state(m_mutex);
            dir = m_dir;
            const auto segments = listSegments(dir);
            if (segments.empty())
                continue;
            keepFrom = segments.back().index - keepSecondsFor(m_settings) / SegmentSeconds;
            if (m_pinStart)
                keepFrom = std::min(keepFrom, *m_pinStart);
            for (const Segment &seg : segments) {
                if (seg.index >= keepFrom)
                    break;
                QFile::remove(seg.path);
            }
        }
    }
}

void CaptureEngine::stopThreads()
{
    m_videoRunning = false;
    if (m_videoThread.joinable())
        m_videoThread.join();
    if (m_mixer)
        m_mixer->stop(); // esvazia o AAC no gravador
    for (auto &a : m_audio)
        a->stop();
    if (m_writer)
        m_writer->close();
    {
        std::lock_guard j(m_janitorMutex);
        m_janitorStop = true;
    }
    m_janitorCv.notify_all();
    if (m_janitorThread.joinable())
        m_janitorThread.join();
    m_audio.clear();
    m_mixer.reset();
    m_encoder.reset();
    m_writer.reset();
    m_dup.reset();
}

ClipResult CaptureEngine::stop()
{
    QString dir;
    {
        std::lock_guard lock(m_mutex);
        if (!m_running)
            return {};
        dir = m_dir;
    }
    stopThreads();
    ClipResult recording;
    if (this->recording())
        recording = finishRecording(dir);
    {
        std::lock_guard lock(m_mutex);
        m_running = false;
        m_dir.clear();
    }
    // Se a gravação foi guardada, os segmentos dela já saíram desta pasta (keepForRecovery).
    // Se nem isso deu, o recording.json continua aqui: a pasta fica para a próxima abertura recuperar.
    if (QFile::exists(dir + QLatin1Char('/') + PinFile))
        Log::warn(QStringLiteral("Buffer %1 mantido: a gravação dele não pôde ser salva.").arg(dir));
    else if (!QDir(dir).removeRecursively())
        Log::warn(QStringLiteral("Não foi possível limpar %1").arg(dir));
    Log::info(QStringLiteral("Captura encerrada."));
    return recording;
}

void CaptureEngine::stopForShutdown()
{
    {
        std::lock_guard lock(m_mutex);
        if (!m_running)
            return;
    }
    stopThreads();
    std::lock_guard lock(m_mutex);
    const QString dir = m_dir;
    m_running = false;
    m_dir.clear();
    if (!m_pinStart)
        QDir(dir).removeRecursively();
    m_pinStart.reset();
    Log::info(QStringLiteral("Captura encerrada (sistema desligando)."));
}

ClipResult CaptureEngine::saveClip(int seconds, const QString &label)
{
    std::vector<Segment> pick;
    QString game, outputDir;
    {
        std::lock_guard lock(m_mutex);
        if (!m_running)
            return {};
        ++m_busy;
        const auto segments = listSegments(m_dir);
        const size_t need = size_t(std::ceil(seconds / double(SegmentSeconds))) + 1;
        const size_t from = segments.size() > need ? segments.size() - need : 0;
        pick.assign(segments.begin() + from, segments.end());
        game = m_game;
        outputDir = m_settings.outputDir;
    }
    ClipResult r;
    if (!pick.empty())
        r = concat(pick, Clips::newPath(outputDir, game, label));
    --m_busy;
    return r;
}

void CaptureEngine::beginRecording()
{
    std::lock_guard lock(m_mutex);
    if (!m_running || m_pinStart)
        return;
    const auto segments = listSegments(m_dir);
    m_pinStart = segments.empty() ? 0 : segments.back().index;
    m_pinOutputDir = m_settings.outputDir;
    m_recordingSince = QDateTime::currentDateTime();
    writePin(m_dir, m_game, *m_pinStart, m_pinOutputDir);
    Log::info(QStringLiteral("Gravação longa iniciada a partir do segmento %1.").arg(*m_pinStart));
}

void CaptureEngine::moveRecordingStart(double secondsAgo)
{
    std::lock_guard lock(m_mutex);
    if (!m_running || !m_pinStart)
        return;
    // O segmento que contém o instante pedido é o primeiro que terminou (última escrita) depois dele.
    const QDateTime target = QDateTime::currentDateTime().addMSecs(-qint64(secondsAgo * 1000));
    const auto segments = listSegments(m_dir);
    for (size_t i = 0; i < segments.size(); ++i) {
        const QDateTime end = QFileInfo(segments[i].path).lastModified();
        if (end < target && i + 1 < segments.size())
            continue;
        if (segments[i].index <= *m_pinStart)
            return;
        m_pinStart = segments[i].index;
        m_recordingSince = i > 0 ? QFileInfo(segments[i - 1].path).lastModified() : target;
        writePin(m_dir, m_game, *m_pinStart, m_pinOutputDir);
        Log::info(QStringLiteral("Gravação longa adiantada para o segmento %1 (%2 s atrás).").arg(*m_pinStart).arg(secondsAgo, 0, 'f', 1));
        return;
    }
}

ClipResult CaptureEngine::splitRecording(QDateTime *partStart)
{
    std::vector<Segment> pick;
    QString dir, game, outputDir;
    int oldStart = 0;
    QDateTime oldSince;
    {
        std::lock_guard lock(m_mutex);
        if (!m_running || !m_pinStart)
            return {};
        const auto segments = listSegments(m_dir);
        if (segments.size() < 2)
            return {};
        // O último segmento ainda está sendo escrito: ele abre a próxima parte.
        const Segment next = segments.back();
        for (const Segment &s : segments)
            if (s.index >= *m_pinStart && s.index < next.index)
                pick.push_back(s);
        if (pick.empty())
            return {};
        ++m_busy;
        if (partStart)
            *partStart = m_recordingSince;
        dir = m_dir;
        game = m_game;
        outputDir = m_pinOutputDir.isEmpty() ? m_settings.outputDir : m_pinOutputDir;
        oldStart = *m_pinStart;
        oldSince = m_recordingSince;
        m_pinStart = next.index;
        m_recordingSince = QFileInfo(pick.back().path).lastModified();
    }
    Log::info(QStringLiteral("Gravação longa dividida: nova parte a partir do segmento %1.").arg(pick.back().index + 1));
    const QString label = game == QLatin1String("Desktop") ? QStringLiteral("Gravação") : QStringLiteral("Partida");
    const ClipResult r = concat(pick, Clips::newPath(outputDir, game, label));
    // Só agora o recording.json avança: se o app cair no meio, a recuperação ainda inclui esta parte.
    {
        std::lock_guard lock(m_mutex);
        if (r && m_dir == dir && m_pinStart) {
            writePin(dir, game, *m_pinStart, m_pinOutputDir);
            for (const Segment &s : pick)
                QFile::remove(s.path);
        } else if (!r && m_dir == dir && m_pinStart) {
            m_pinStart = oldStart; // falhou: a parte continua na gravação e sai inteira no fim
            m_recordingSince = oldSince;
        }
    }
    --m_busy;
    return r;
}

QString CaptureEngine::newSession()
{
    std::lock_guard lock(m_mutex);
    if (!m_running)
        return {};
    m_sessionId = QUuid::createUuid().toString(QUuid::Id128).left(12);
    return m_sessionId;
}

ClipResult CaptureEngine::endRecording(const QDateTime &until)
{
    QString dir;
    {
        std::lock_guard lock(m_mutex);
        if (!m_running || !m_pinStart)
            return {};
        dir = m_dir;
    }
    return finishRecording(dir, until);
}

ClipResult CaptureEngine::finishRecording(const QString &dir, const QDateTime &until)
{
    std::vector<Segment> pick;
    QString game, outputDir;
    {
        std::lock_guard lock(m_mutex);
        if (!m_pinStart)
            return {};
        ++m_busy;
        const auto segments = listSegments(dir);
        for (size_t i = 0; i < segments.size(); ++i) {
            if (segments[i].index < *m_pinStart)
                continue;
            // Um segmento começa quando o anterior termina (última escrita dele).
            if (until.isValid() && !pick.empty() && QFileInfo(segments[i - 1].path).lastModified() >= until)
                break;
            pick.push_back(segments[i]);
        }
        game = m_game;
        outputDir = m_pinOutputDir.isEmpty() ? m_settings.outputDir : m_pinOutputDir;
    }
    const QString label = game == QLatin1String("Desktop") ? QStringLiteral("Gravação") : QStringLiteral("Partida");
    ClipResult r;
    if (!pick.empty()) {
        r = concat(pick, Clips::newPath(outputDir, game, label));
        // Disco cheio, pasta indisponível...: os segmentos são a única cópia da gravação.
        if (!r)
            r.kept = keepForRecovery(dir, pick.front().index, pick.back().index, game, outputDir);
    }
    {
        std::lock_guard lock(m_mutex);
        m_pinStart.reset();
        m_recordingSince = {};
        // Não deu para salvar nem para guardar de lado: o recording.json fica, e stop() mantém a pasta.
        if (pick.empty() || r || r.kept)
            QFile::remove(dir + QLatin1Char('/') + PinFile);
    }
    --m_busy;
    return r;
}

bool CaptureEngine::keepForRecovery(const QString &dir, int first, int last, const QString &game, const QString &outputDir)
{
    const QString kept = dir + QStringLiteral("-pendente-%1").arg(first);
    if (!QDir().mkpath(kept)) {
        Log::error(QStringLiteral("Não foi possível guardar a gravação em %1").arg(kept));
        return false;
    }
    // Sem o recording.json a próxima abertura descartaria a pasta. Disco cheio: aproveita o que já existe.
    if (!writePin(kept, game, first, outputDir)
        && !QFile::rename(dir + QLatin1Char('/') + PinFile, kept + QLatin1Char('/') + PinFile)) {
        Log::error(QStringLiteral("Não foi possível guardar a gravação em %1").arg(kept));
        QDir().rmdir(kept);
        return false;
    }
    int moved = 0, lost = 0;
    for (const Segment &s : listSegments(dir)) {
        if (s.index < first || s.index > last)
            continue;
        const QString target = kept + QLatin1Char('/') + QFileInfo(s.path).fileName();
        // Renomear não gasta disco. O segmento ainda aberto pelo gravador não pode ser movido: copia.
        if (QFile::rename(s.path, target) || QFile::copy(s.path, target))
            ++moved;
        else
            ++lost;
    }
    Log::warn(QStringLiteral("Gravação guardada em %1 para recuperar na próxima abertura (%2 segmentos, %3 perdidos).")
                  .arg(kept).arg(moved).arg(lost));
    return moved > 0;
}

void CaptureEngine::updateSettings(const Settings &settings)
{
    std::lock_guard lock(m_mutex);
    // Encoder, FPS, monitor e áudio só mudam na próxima sessão; o resto vale já.
    const Settings old = m_settings;
    m_settings = settings;
    m_settings.encoder = old.encoder;
    m_settings.fps = old.fps;
    m_settings.bitrateMbps = old.bitrateMbps;
    m_settings.drawMouse = old.drawMouse;
}

bool CaptureEngine::recording() const
{
    std::lock_guard lock(m_mutex);
    return m_pinStart.has_value();
}

QString CaptureEngine::game() const
{
    std::lock_guard lock(m_mutex);
    return m_game;
}

QString CaptureEngine::sessionId() const
{
    std::lock_guard lock(m_mutex);
    return m_sessionId;
}

QString CaptureEngine::encoderLabel() const
{
    std::lock_guard lock(m_mutex);
    return m_encoderLabel;
}

QDateTime CaptureEngine::recordingSince() const
{
    std::lock_guard lock(m_mutex);
    return m_recordingSince;
}

void CaptureEngine::recoverLeftovers(const std::function<void(const ClipResult &, const QString &)> &recovered,
                                     const std::atomic<bool> *cancel, const std::function<void(const QString &)> &postponed)
{
    const QFileInfoList dirs = QDir(Paths::buffer()).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &d : dirs) {
        const QString dir = d.absoluteFilePath();
        QFile pinFile(dir + QLatin1Char('/') + PinFile);
        if (pinFile.open(QIODevice::ReadOnly)) {
            QByteArray data = pinFile.readAll();
            pinFile.close();
            if (data.startsWith("\xEF\xBB\xBF"))
                data.remove(0, 3);
            const QJsonObject pin = QJsonDocument::fromJson(data).object();
            const QString game = pin.value(QLatin1String("Game")).toString(QStringLiteral("Desktop"));
            const int start = pin.value(QLatin1String("Start")).toInt();
            int attempts = pin.value(QLatin1String("Attempts")).toInt();
            QString outputDir = pin.value(QLatin1String("OutputDir")).toString();
            if (outputDir.isEmpty())
                outputDir = Settings::load().outputDir;
            std::vector<Segment> segs;
            for (const Segment &s : listSegments(dir))
                if (s.index >= start)
                    segs.push_back(s);
            // Em partes de no máximo PartSeconds, como na gravação: cada parte concluída avança o
            // recording.json, então uma interrupção retoma de onde parou em vez de recomeçar tudo.
            const size_t partSegments = PartSeconds / SegmentSeconds;
            bool retry = false;
            for (size_t from = 0; from < segs.size();) {
                if (attempts >= MaxRecoverAttempts) {
                    Log::error(QStringLiteral("Recuperação de %1 desistida depois de %2 tentativas; buffer descartado.").arg(dir).arg(attempts));
                    break;
                }
                const size_t to = std::min(segs.size(), from + partSegments);
                const std::vector<Segment> part(segs.begin() + from, segs.begin() + to);
                // Sem espaço ou sem a pasta de destino (HD externo desligado): espera a próxima abertura sem
                // gastar tentativa, porque o buffer é a única cópia da gravação.
                qint64 bytes = SpareBytes;
                for (const Segment &s : part)
                    bytes += QFileInfo(s.path).size();
                if (!QDir().mkpath(outputDir) || QStorageInfo(outputDir).bytesAvailable() < bytes) {
                    Log::warn(QStringLiteral("Recuperação de %1 adiada: sem espaço ou sem acesso a %2.").arg(dir, outputDir));
                    retry = true;
                    if (postponed)
                        postponed(game);
                    break;
                }
                // Conta a tentativa antes de começar: se o app for fechado à força no meio, a próxima
                // abertura sabe disso e não fica regravando o mesmo trecho a cada início.
                writePin(dir, game, part.front().index, outputDir, attempts + 1);
                const ClipResult r = concat(part, Clips::newPath(outputDir, game, QStringLiteral("Recuperado")), cancel);
                if (!r) {
                    if (cancel && cancel->load()) {
                        writePin(dir, game, part.front().index, outputDir, attempts); // saída do app: não conta
                        return;
                    }
                    retry = true; // mantém os segmentos para nova tentativa
                    break;
                }
                if (recovered)
                    recovered(r, game);
                attempts = 0;
                from = to;
                if (from < segs.size())
                    writePin(dir, game, segs[from].index, outputDir);
            }
            if (retry)
                continue;
        }
        if (!QDir(dir).removeRecursively())
            Log::warn(QStringLiteral("Limpeza de %1 incompleta").arg(dir));
    }
}

} // namespace aeonis
