#pragma once
// Fontes de eventos que disparam destaques. Usam só APIs oficiais e locais dos próprios jogos:
//  - League of Legends: Live Client Data API (https://127.0.0.1:2999), durante a partida.
//  - Counter-Strike 2: Game State Integration; o Aeonis instala um .cfg e recebe POSTs em 127.0.0.1:3005.
//  - Deadlock: não tem GSI nem API ao vivo (a Web API da Steam só conhece partidas encerradas); o início e o
//    fim da partida saem do console.log do jogo (opção de inicialização -condebug), que registra o mapa e
//    cada mudança de estado (PreGameWait, GameInProgress, PostGame...).

#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;
class QTcpServer;

namespace aeonis {

struct EventOptions {
    bool deaths = false;
    bool assists = false;
};

class EventSource : public QObject {
    Q_OBJECT
public:
    using Options = std::function<EventOptions()>;
    explicit EventSource(Options options, QObject *parent = nullptr) : QObject(parent), m_options(std::move(options)) {}
    virtual void start() = 0;

signals:
    /// Evento que vira clipe (e marcador na linha do tempo). `ago`: há quantos segundos ele aconteceu no jogo.
    void highlight(const QString &reason, double ago);
    /// Evento só para a linha do tempo (objetivo do time, morte sem clipe...).
    void marker(const QString &label, double ago);
    /// O relógio da partida começou (fim da tela de carregamento); `gameTime` em segundos.
    void clockStarted(double gameTime);
    /// Campeão, KDA, modo e resultado da partida (emitido quando muda).
    void matchInfo(const QJsonObject &info);
    /// Só fontes que controlam a gravação (`controlsRecording`): a partida começou/acabou há `ago` segundos.
    void matchStarted(double ago);
    void matchEnded(double ago);
    /// A fonte não consegue ver o início/fim das partidas: grave a sessão inteira, como nos outros jogos.
    void matchDetectionUnavailable();

public:
    /// true: a gravação longa segue `matchStarted`/`matchEnded` em vez de durar a sessão inteira do jogo.
    virtual bool controlsRecording() const { return false; }

protected:
    Options m_options;
};

class LeagueEvents : public EventSource {
    Q_OBJECT
public:
    /// `exePath`: ...\League of Legends\Game\League of Legends.exe (acha o lockfile do cliente).
    LeagueEvents(Options options, const QString &exePath, QObject *parent = nullptr);
    void start() override;

    /// Destaque de um evento da Live Client Data API para o jogador `me` (vazio = nenhum).
    static QString classify(const QJsonObject &event, const QString &me, const EventOptions &options);
    /// Marcador da linha do tempo: tudo que envolve o jogador e os objetivos do time dele
    /// (`team`: ORDER | CHAOS, `allies`: nomes do time). Vazio = nada a marcar.
    static QString timelineLabel(const QJsonObject &event, const QString &me, const QString &team, const QStringList &allies);
    /// Campeão, KDA, CS, nível e modo do jogador a partir do /allgamedata.
    static QJsonObject playerInfo(const QJsonObject &allGameData, const QString &me);
    /// Nome da fila (ranqueada, normal, ARAM...) pelo id do cliente; vazio se desconhecida.
    static QString queueName(int queueId);
    static QString modeName(const QString &gameMode);

private:
    void poll();
    void handleAll(const QByteArray &body);
    void handleEvents(const QJsonArray &events);
    void fetchQueue();
    void fetchChampionIcon(const QString &championId);
    void publish();

    QNetworkAccessManager *m_net = nullptr;
    QTimer m_timer;
    QString m_exe;
    QString m_me;
    QString m_team;
    QStringList m_allies;
    QJsonObject m_info, m_published;
    int m_lastId = INT_MIN;
    int m_tick = 0;
    bool m_busy = false;
    bool m_clock = false;
    QDateTime m_gameStart; // instante do 0:00 do relógio (para o EventTime de cada evento)
    bool m_iconRequested = false;
};

class Cs2Events : public EventSource {
    Q_OBJECT
public:
    static constexpr quint16 Port = 3005;
    static inline const char *Token = "aeonis-gsi";

    /// `exePath`: ...\game\bin\win64\cs2.exe (instala o .cfg em ...\game\csgo\cfg).
    Cs2Events(Options options, const QString &exePath, std::function<void(QString, QString)> notify,
              QObject *parent = nullptr);
    void start() override;

    /// Processa um corpo JSON do GSI (público para os testes).
    void process(const QJsonObject &root);

    static bool ensureConfig(const QString &exePath);

private:
    QTcpServer *m_server = nullptr;
    std::optional<int> m_lastKills, m_lastDeaths, m_lastAssists;
    QString m_lastMap;
};

class DeadlockEvents : public EventSource {
    Q_OBJECT
public:
    /// Sem o log ficar ativo nesse tempo, desiste (sem -condebug o jogo não escreve o console.log).
    static constexpr int LiveTimeoutSeconds = 120;
    /// Conexão caiu no meio da partida: espera esse tempo pela reconexão antes de encerrar a gravação.
    static constexpr int ReconnectGraceSeconds = 180;

    /// `exePath`: ...\Deadlock\game\bin\win64\deadlock.exe (o log fica em ...\game\citadel\console.log).
    DeadlockEvents(Options options, const QString &exePath, QObject *parent = nullptr);
    void start() override;
    bool controlsRecording() const override { return true; }

    static QString logPath(const QString &exePath);
    /// Processa uma linha do console.log (público para os testes). `now`: relógio para calcular o atraso.
    void processLine(const QString &line, const QDateTime &now = QDateTime::currentDateTime());
    /// Lê o trecho final do log sem emitir nada, só para saber o mapa e o estado atuais.
    void replay(const QStringList &lines);
    bool inMatch() const { return m_inMatch; }
    /// Partida interrompida por queda de conexão, aguardando a reconexão.
    bool waitingReconnect() const { return m_droppedAt.isValid(); }
    /// Partida atual (ou a última): id do matchmaking, conta do jogador (account id da Steam) e o instante
    /// do 0:00 do relógio (GameInProgress), para buscar e alinhar os eventos depois (DeadlockMatchFetcher).
    /// Partida interrompida (queda, jogo fechado): vale para reconhecer a volta a ela, mesmo com o jogo reaberto.
    struct Interrupted {
        qint64 id = 0;
        QDateTime clockZero;
        QString map;
        QDateTime seen;      // última vez em que o jogador estava nela
        bool byUser = false; // saiu porque quis: só volta a ser ela com o id no log
    };
    /// Guarda compartilhada entre as instâncias (uma por abertura do jogo).
    void setMemory(std::shared_ptr<Interrupted> memory) { m_memory = std::move(memory); }
    /// Sem o id no log, o prazo para a partida em andamento ainda ser a interrompida.
    static constexpr int ResumeWindowSeconds = 15 * 60;
    qint64 matchId() const { return m_matchId; }
    qint64 accountId() const { return m_accountId; }
    QDateTime clockZero() const { return m_clockZero; }
    /// Sem reconexão até `now`: encerra a partida interrompida (chamado pelo poll; público para os testes).
    void checkReconnect(const QDateTime &now);
    QString map() const { return m_map; }

private:
    void poll();
    bool isMatchMap() const;
    void endMatch(double ago);
    void finishDrop(const QDateTime &now);

    QTimer m_timer;
    QString m_path;
    qint64 m_offset = 0;
    QByteArray m_pending; // linha incompleta no fim da última leitura
    QDateTime m_watchStart;
    bool m_live = false;
    bool m_gaveUp = false;
    bool m_quiet = false; // durante o replay
    QString m_map;
    QString m_state;
    bool m_inMatch = false;
    QDateTime m_droppedAt; // queda de conexão na partida (válido enquanto aguarda reconexão)
    qint64 m_lobbyMatch = 0; // último "Lobby ... for Match N created"
    qint64 m_matchId = 0;
    qint64 m_accountId = 0;
    QDateTime m_clockZero;
    std::shared_ptr<Interrupted> m_memory = std::make_shared<Interrupted>();
};

} // namespace aeonis
