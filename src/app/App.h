#pragma once
// O aplicativo de bandeja (porta do TrayApp.cs): detecta jogos, liga/desliga a captura, salva clipes
// e destaques, registra o histórico e mostra avisos. Sem a janela aberta, o Aeonis é só isto.
//
// Toda operação da captura (iniciar, parar, clipe, gravação) roda numa fila serial fora da UI, na
// ordem em que foi pedida: um destaque pendente é salvo antes de a sessão ser encerrada.

#include "capture/CaptureEngine.h"
#include "core/Settings.h"
#include "games/EventSources.h"
#include "games/GameCatalog.h"

#include <QDateTime>
#include <QJsonValue>
#include <QObject>
#include <QSystemTrayIcon>
#include <QThreadPool>
#include <QTimer>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

namespace aeonis {

class AutoUpdater;
class UpdateSplash;
class Backend;
class DeadlockMatchFetcher;
class EventSource;
class GameWatcher;
class Highlighter;
class Hotkeys;
class TrayIcon;
class WindowHost;
class LinkShare;

class App : public QObject {
    Q_OBJECT
public:
    explicit App(bool minimized, QObject *parent = nullptr);
    ~App() override;

    const Settings &settings() const { return m_settings; }
    /// Salva, aplica (atalhos, inicialização, limite) e avisa a interface.
    void applySettings(const Settings &updated);
    /// Grava uma chave avulsa em `extra` (preferências da interface) sem reaplicar as configurações.
    void setExtra(const QString &key, const QJsonValue &value);
    QVariantMap status() const;
    AutoUpdater *updater() const { return m_updater; }
    LinkShare *linkShare() const { return m_linkShare; }

    void showWindow(const QString &page);
    /// Encerramento do Windows: para a captura sem gerar a gravação (recuperada na próxima abertura).
    void emergencyStop();

public slots:
    void saveManualClip();
    void toggleRecording();
    void openOutputFolder();
    void openLog();
    void exit();

signals:
    void statusChanged();
    void libraryChanged();
    void toast(const QString &text, const QString &kind);

private:
    /// Recebe se uma gravação longa foi salva.
    using Done = std::function<void(bool savedRecording, const QString &session)>;

    /// Enfileira `work` (na fila da captura) e roda `done` na UI com o resultado.
    template <typename Work, typename Then>
    void enqueue(Work work, Then then);

    void startEngine(const QString &game, HMONITOR monitor, const QString &exe, std::function<void(bool)> then);
    void stopEngineAndReport(Done then);
    void saveClip(int seconds, const QString &label, const QString &kind);
    void onGameStarted(const GameDef &game, HMONITOR monitor, const QString &exe);
    void onGameStopped(const GameDef &game);
    /// Deadlock: cada partida vira uma sessão própria e a gravação longa vai do início ao fim dela.
    void onMatchStarted();
    void onMatchEnded(double ago);
    /// Deadlock: busca os eventos da partida gravada na sessão `session` (dados lidos do log agora).
    void queueDeadlockEvents(const QString &session);
    void startDesktopBufferIfWanted();
    /// Gravação longa passou de CaptureEngine::PartSeconds: salva a parte e segue numa nova.
    void splitLongRecording();
    /// Atualização automática: instala a versão encontrada se nada estiver sendo jogado/gravado.
    void installUpdateIfIdle();
    bool autoUpdates() const;
    void registerHotkeys();
    void enforceQuota();
    void updateUi();
    /// Gravação longa que não virou MP4: diz se ela ficou guardada para a próxima abertura.
    void notifyRecordingFailed(const ClipResult &r);
    void notify(const QString &title, const QString &text, QSystemTrayIcon::MessageIcon icon = QSystemTrayIcon::Information);
    static QString labelOf(const QString &path);

    Settings m_settings;
    CaptureEngine m_engine;
    QThreadPool m_ops; // 1 thread: operações da captura em ordem
    Highlighter *m_highlighter = nullptr;
    std::shared_ptr<DeadlockEvents::Interrupted> m_deadlockMemory = std::make_shared<DeadlockEvents::Interrupted>();
    DeadlockMatchFetcher *m_deadlockFetch = nullptr; // eventos da partida do Deadlock, depois do fim
    GameWatcher *m_watcher = nullptr;
    std::unique_ptr<Hotkeys> m_hotkeys;
    TrayIcon *m_tray = nullptr;
    EventSource *m_events = nullptr;
    AutoUpdater *m_updater = nullptr;
    LinkShare *m_linkShare = nullptr;
    Backend *m_backend = nullptr;
    WindowHost *m_window = nullptr;
    UpdateSplash *m_splash = nullptr;
    bool m_windowBeforeUpdate = false; // reabre a janela se a atualização falhar
    std::optional<GameDef> m_activeGame;
    int m_gameSeq = 0; // muda quando um jogo abre ou fecha: respostas atrasadas da fila não mexem no jogo seguinte
    QString m_lastClipSession; // sessão do último clipe salvo (abre a partida ao terminar)
    QString m_lastMatchSession; // última partida gravada pelo início/fim da fonte de eventos (Deadlock)
    QString m_gameExe;
    // Quem abriu a gravação longa em curso (só lido/escrito na fila da captura): a partida do Deadlock,
    // o modo sessão inteira por falta de -condebug, ou nenhum dos dois (gravação manual/outros jogos).
    enum class Pin { None, Match, WholeSession };
    Pin m_pin = Pin::None;
    bool m_starting = false;
    bool m_exiting = false;
    bool m_splitting = false;
    QDateTime m_splitRetryAt; // depois de uma divisão que falhou
    QTimer m_splitTimer;
    std::atomic<bool> m_cancelRecovery{false}; // saída do app interrompe a recuperação de buffers
};

} // namespace aeonis
