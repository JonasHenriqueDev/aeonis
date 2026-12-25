#pragma once
// Uma sessão de captura por jogo: Desktop Duplication -> encoder de hardware -> segmentos MPEG-TS de
// 2 s em disco, com o áudio misturado no mesmo arquivo. A partir desses segmentos, sem re-encode:
//  - replay buffer: o zelador apaga os segmentos mais antigos que a janela necessária;
//  - clipes: concatena os últimos N segmentos em um MP4;
//  - partida completa: "fixa" um segmento inicial e concatena tudo dali até o fim.
// Um só encoder serve para buffer, clipes e gravação longa ao mesmo tempo (como na versão C#).
//
// Os métodos bloqueiam (abrir encoder, remux): chame de uma thread de trabalho. São thread-safe.

#include "core/Settings.h"

#include <QDateTime>
#include <QMutex>
#include <QObject>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <windows.h>

namespace aeonis {

class AudioCapture;
class AudioMixer;
class DesktopDuplication;
class SegmentWriter;
class VideoEncoder;

struct ClipResult {
    QString path;
    double duration = 0;
    bool kept = false; // a gravação longa falhou, mas os segmentos ficaram guardados para recuperar depois
    explicit operator bool() const { return !path.isEmpty(); }
};

class CaptureEngine : public QObject {
    Q_OBJECT
public:
    static constexpr int SegmentSeconds = 2;
    static constexpr int MaxExtendSeconds = 60; // Highlighter
    static constexpr int PartSeconds = 60 * 60; // gravações longas saem em arquivos de até 1 h

    explicit CaptureEngine(QObject *parent = nullptr);
    ~CaptureEngine() override;

    bool start(const QString &game, HMONITOR monitor, const Settings &settings, QString *error);
    /// Para a captura; se havia gravação longa, gera o MP4 e devolve o caminho.
    ClipResult stop();
    /// Para sem gerar a gravação longa (encerramento do Windows): ela é recuperada na próxima abertura.
    void stopForShutdown();

    ClipResult saveClip(int seconds, const QString &label);
    void beginRecording();
    /// Adianta o início da gravação longa para `secondsAgo` atrás (ex.: o 0:00 do relógio do LoL,
    /// descartando a tela de carregamento). Nunca recua.
    void moveRecordingStart(double secondsAgo);
    /// `until`: corta o fim (segmentos começados depois desse instante ficam fora). Inválido = até agora.
    ClipResult endRecording(const QDateTime &until = {});
    /// Troca o id da sessão sem parar a captura (cada partida do Deadlock vira uma sessão no histórico).
    QString newSession();
    /// Fecha a parte atual da gravação longa num MP4 e segue gravando numa parte nova, sem perder quadros
    /// (sessões de horas viram vários arquivos). `partStart` recebe o início da parte salva.
    ClipResult splitRecording(QDateTime *partStart = nullptr);
    /// Atualiza a janela do buffer (configurações mudaram durante a sessão).
    void updateSettings(const Settings &settings);

    bool running() const { return m_running.load(); }
    bool recording() const;
    QString game() const;
    QString sessionId() const;
    QString encoderLabel() const;
    QDateTime recordingSince() const;

    /// Recupera gravações longas interrompidas (queda de energia, crash) e limpa buffers órfãos.
    /// Cada buffer tem poucas tentativas; `cancel` interrompe (saída do app) sem gastar uma. `postponed`: ficou
    /// para a próxima abertura por falta de espaço ou de acesso à pasta de vídeos.
    static void recoverLeftovers(const std::function<void(const ClipResult &, const QString &game)> &recovered,
                                 const std::atomic<bool> *cancel = nullptr,
                                 const std::function<void(const QString &game)> &postponed = {});
    /// Tira do buffer os segmentos `first`..`last` de uma gravação que não virou MP4 e os deixa numa pasta
    /// própria, com recording.json, para o recoverLeftovers da próxima abertura.
    static bool keepForRecovery(const QString &dir, int first, int last, const QString &game, const QString &outputDir);

signals:
    void failed(const QString &message);

private:
    struct Segment {
        int index;
        QString path;
    };
    static std::vector<Segment> listSegments(const QString &dir);
    static ClipResult concat(const std::vector<Segment> &segments, const QString &output,
                             const std::atomic<bool> *cancel = nullptr);

    void videoLoop();
    void janitorLoop();
    void stopThreads();
    ClipResult finishRecording(const QString &dir, const QDateTime &until = {});
    bool reopenEncoder(QString *error);

    mutable std::mutex m_mutex; // estado da sessão
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_videoRunning{false};
    std::atomic<int> m_busy{0};
    Settings m_settings;
    QString m_dir;
    QString m_game = QStringLiteral("Desktop");
    QString m_sessionId;
    QString m_encoderLabel = QStringLiteral("-");
    std::optional<int> m_pinStart;
    QString m_pinOutputDir;
    QDateTime m_recordingSince;
    HMONITOR m_monitor = nullptr;
    qint64 m_clockStart = 0;

    std::unique_ptr<DesktopDuplication> m_dup;
    std::unique_ptr<VideoEncoder> m_encoder;
    std::unique_ptr<SegmentWriter> m_writer;
    std::vector<std::unique_ptr<AudioCapture>> m_audio;
    std::unique_ptr<AudioMixer> m_mixer;
    std::thread m_videoThread;
    std::thread m_janitorThread;
    std::mutex m_janitorMutex;
    std::condition_variable m_janitorCv;
    bool m_janitorStop = false;
};

} // namespace aeonis
