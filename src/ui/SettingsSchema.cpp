#include "SettingsSchema.h"
#include "app/Hotkeys.h"
#include "audio/AudioCapture.h"
#include "capture/Monitors.h"
#include "games/GameCatalog.h"

namespace aeonis::SettingsSchema {

namespace {

QVariantMap option(const QVariant &value, const QString &label)
{
    return {{QStringLiteral("value"), value}, {QStringLiteral("label"), label}};
}

QVariantMap field(const char *key, const char *category, const char *label, const char *description, const char *type,
                  const QVariant &value, const QVariantList &options = {})
{
    QVariantMap f;
    f.insert(QStringLiteral("key"), QLatin1String(key));
    f.insert(QStringLiteral("category"), QString::fromUtf8(category));
    f.insert(QStringLiteral("label"), QString::fromUtf8(label));
    f.insert(QStringLiteral("description"), QString::fromUtf8(description));
    f.insert(QStringLiteral("type"), QLatin1String(type));
    f.insert(QStringLiteral("value"), value);
    f.insert(QStringLiteral("options"), options);
    return f;
}

} // namespace

QVariantList fields(const Settings &s)
{
    QVariantList monitors{option(-1, QStringLiteral("Onde o jogo está (automático)"))};
    const auto list = Monitors::list();
    for (int i = 0; i < list.size(); ++i)
        monitors.append(option(i, QStringLiteral("%1 — %2x%3").arg(i == 0 ? QStringLiteral("Principal") : QStringLiteral("Monitor %1").arg(i + 1))
                                      .arg(list[i].width).arg(list[i].height)));
    if (s.monitorIndex >= list.size())
        monitors.append(option(s.monitorIndex, QStringLiteral("Monitor %1 (desconectado)").arg(s.monitorIndex + 1)));

    QVariantList mics{option(QString(), QStringLiteral("Padrão do Windows"))};
    for (const QString &m : AudioCapture::microphones())
        mics.append(option(m, m));
    if (!s.micDevice.isEmpty() && !AudioCapture::microphones().contains(s.micDevice))
        mics.append(option(s.micDevice, s.micDevice + QStringLiteral(" (não encontrado)")));

    const QVariantList modes{option(QStringLiteral("Destaques"), QStringLiteral("Somente destaques")),
                             option(QStringLiteral("PartidaCompleta"), QStringLiteral("Partida completa + destaques")),
                             option(QStringLiteral("SomentePartida"), QStringLiteral("Somente partida completa"))};
    const QVariantList encoders{
        option(QStringLiteral("Auto"), QStringLiteral("Automático (recomendado)")),
        option(QStringLiteral("NvidiaH264"), QStringLiteral("NVIDIA NVENC H.264")),
        option(QStringLiteral("NvidiaHevc"), QStringLiteral("NVIDIA NVENC HEVC (H.265)")),
        option(QStringLiteral("AmdH264"), QStringLiteral("AMD AMF H.264")),
        option(QStringLiteral("IntelH264"), QStringLiteral("Intel Quick Sync H.264")),
        option(QStringLiteral("CpuX264"), QStringLiteral("CPU x264 (pesado)")),
    };
    QVariantList fpsOptions;
    for (int f : {30, 60, 120, 144})
        fpsOptions.append(option(f, QStringLiteral("%1 fps").arg(f)));
    if (s.fps != 30 && s.fps != 60 && s.fps != 120 && s.fps != 144)
        fpsOptions.append(option(s.fps, QStringLiteral("%1 fps").arg(s.fps)));

    const QVariantList quality{option(6, QStringLiteral("Baixa — 6 Mbps")),
                               option(8, QStringLiteral("Média — 8 Mbps")),
                               option(10, QStringLiteral("Alta — 10 Mbps (padrão)")),
                               option(15, QStringLiteral("Muito alta — 15 Mbps")),
                               option(20, QStringLiteral("Ultra — 20 Mbps")),
                               option(35, QStringLiteral("Máxima — 35 Mbps"))};

    const QVariantList gameFilters{option(QStringLiteral("Todos"), QStringLiteral("Todos os jogos reconhecidos")),
                                   option(QStringLiteral("Excluir"), QStringLiteral("Todos, exceto os escolhidos")),
                                   option(QStringLiteral("Somente"), QStringLiteral("Só os jogos escolhidos"))};
    QVariantList gameNames;
    for (const GameDef &g : GameCatalog::all(s.customGames))
        gameNames.append(option(g.name, g.name));

    QVariantList out;
    out << field("OutputDir", "Gravação", "Pasta dos vídeos", "Onde os clipes e partidas são salvos (uma subpasta por jogo).", "folder", s.outputDir)
        << field("Mode", "Gravação", "Modo", "Somente destaques: mantém só um buffer curto e salva clipes. Partida completa + destaques: grava a partida inteira e também gera os clipes de destaque. Somente partida completa: grava a partida inteira e marca os destaques na linha do tempo, sem criar vídeos separados.", "select", toString(s.mode), modes)
        << field("Encoder", "Gravação", "Encoder de vídeo", "Automático escolhe o encoder de hardware disponível (NVIDIA > AMD > Intel). CPU x264 é o único que pesa no processador.", "select", toString(s.encoder), encoders)
        << field("Fps", "Gravação", "FPS", "Quadros por segundo da gravação (30 ou 60 recomendados).", "select", s.fps, fpsOptions)
        << field("BitrateMbps", "Gravação", "Qualidade do vídeo", "Taxa de bits: mais alta = imagem melhor e arquivos maiores. Alta (10 Mbps) já fica ótima em 1080p60; para 1440p ou mais de 60 fps use Ultra ou Máxima. Personalizada aceita de 2 a 150 Mbps.", "preset", s.bitrateMbps, quality)
        << field("MonitorIndex", "Gravação", "Monitor", "Qual tela gravar.", "select", s.monitorIndex, monitors)
        << field("DrawMouse", "Gravação", "Mostrar cursor", "Desenha o ponteiro do mouse no vídeo.", "bool", s.drawMouse)
        << field("AlwaysOnBuffer", "Gravação", "Buffer sempre ativo", "Mantém o replay buffer rodando mesmo sem jogo detectado (grava a área de trabalho).", "bool", s.alwaysOnBuffer)
        << field("ReplaySeconds", "Clipes", "Duração do clipe manual (s)", "Quantos segundos para trás o atalho de salvar clipe captura.", "int", s.replaySeconds)
        << field("ClipPreSeconds", "Clipes", "Segundos antes do destaque", "", "int", s.clipPreSeconds)
        << field("ClipPostSeconds", "Clipes", "Segundos depois do destaque", "", "int", s.clipPostSeconds)
        << field("AutoHighlights", "Clipes", "Destaques automáticos", "Detecta abates/multikills (League of Legends e CS2, via APIs oficiais locais) e salva clipes ou, no modo Somente partida completa, marca na linha do tempo.", "bool", s.autoHighlights)
        << field("ClipDeaths", "Clipes", "Clipar mortes", "", "bool", s.clipDeaths)
        << field("ClipAssists", "Clipes", "Clipar assistências", "", "bool", s.clipAssists)
        << field("MaxStorageGb", "Clipes", "Limite de armazenamento (GB)", "Quando os vídeos não salvos passarem deste tamanho, os mais antigos vão para a Lixeira automaticamente (o Windows limita o tamanho da Lixeira e descarta o que for mais antigo nela). Vídeos marcados como salvos na biblioteca (★) nunca são apagados e não contam para o limite. 0 = sem limite.", "number", s.maxStorageGb)
        << field("SystemAudio", "Áudio", "Áudio do sistema", "Grava o som do jogo/PC (WASAPI loopback).", "bool", s.systemAudio)
        << field("Microphone", "Áudio", "Microfone", "", "bool", s.microphone)
        << field("MicDevice", "Áudio", "Dispositivo do microfone", "", "select", s.micDevice, mics)
        << field("HotkeySaveClip", "Atalhos", "Salvar clipe", "Clique e pressione a combinação (ex.: Alt+F10).", "hotkey", s.hotkeySaveClip)
        << field("HotkeyToggleRecording", "Atalhos", "Iniciar/parar gravação", "", "hotkey", s.hotkeyToggleRecording)
        << field("StartWithWindows", "Geral", "Iniciar com o Windows", "Abre só o ícone na bandeja ao entrar no Windows.", "bool", s.startWithWindows)
        << field("Notifications", "Geral", "Notificações", "Avisos do Windows ao detectar jogo, salvar clipe ou gravação. Falhas são sempre avisadas.", "bool", s.notifications)
        << field("OpenMatchOnEnd", "Geral", "Abrir a partida ao terminar", "Quando o jogo fecha, abre o Aeonis direto na partida que acabou de ser gravada, para analisar.", "bool", s.openMatchOnEnd)
        << field("AutoUpdate", "Geral", "Atualizar automaticamente", "Ao abrir o Aeonis (e uma vez por dia), baixa e instala sozinho a versão nova do GitHub. Durante um jogo ou gravação, espera terminar. Desligado, só verifica quando você pedir em Sobre.", "bool", s.autoUpdate)
        << field("GameFilter", "Jogos", "Quais jogos gravar", "Todos: grava qualquer jogo reconhecido. Exceto os escolhidos: ignora os jogos escolhidos abaixo. Só os escolhidos: grava apenas eles.", "select", s.gameFilter, gameFilters)
        << field("GameList", "Jogos", "Jogos escolhidos", "Os jogos ignorados (ou os únicos gravados), conforme a opção acima.", "games", s.gameList, gameNames)
        << field("CustomGames", "Jogos", "Jogos personalizados", "Jogos que o Aeonis não reconhece sozinho: escolha o executável (.exe) do jogo.", "customgames", s.customGames);
    return out;
}

bool apply(Settings &s, const QVariantMap &values, QString *error)
{
    Settings u = s;
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        const QString &k = it.key();
        const QVariant &v = it.value();
        if (k == QLatin1String("OutputDir")) u.outputDir = v.toString();
        else if (k == QLatin1String("Mode")) u.mode = captureModeFrom(v.toString());
        else if (k == QLatin1String("Encoder")) u.encoder = encoderChoiceFrom(v.toString());
        else if (k == QLatin1String("Fps")) u.fps = v.toInt();
        else if (k == QLatin1String("BitrateMbps")) u.bitrateMbps = v.toInt();
        else if (k == QLatin1String("MonitorIndex")) u.monitorIndex = v.toInt();
        else if (k == QLatin1String("DrawMouse")) u.drawMouse = v.toBool();
        else if (k == QLatin1String("AlwaysOnBuffer")) u.alwaysOnBuffer = v.toBool();
        else if (k == QLatin1String("ReplaySeconds")) u.replaySeconds = v.toInt();
        else if (k == QLatin1String("ClipPreSeconds")) u.clipPreSeconds = v.toInt();
        else if (k == QLatin1String("ClipPostSeconds")) u.clipPostSeconds = v.toInt();
        else if (k == QLatin1String("AutoHighlights")) u.autoHighlights = v.toBool();
        else if (k == QLatin1String("ClipDeaths")) u.clipDeaths = v.toBool();
        else if (k == QLatin1String("ClipAssists")) u.clipAssists = v.toBool();
        else if (k == QLatin1String("MaxStorageGb")) u.maxStorageGb = v.toDouble();
        else if (k == QLatin1String("SystemAudio")) u.systemAudio = v.toBool();
        else if (k == QLatin1String("Microphone")) u.microphone = v.toBool();
        else if (k == QLatin1String("MicDevice")) u.micDevice = v.toString();
        else if (k == QLatin1String("HotkeySaveClip") || k == QLatin1String("HotkeyToggleRecording")) {
            UINT mods = 0, vk = 0;
            if (!Hotkeys::parse(v.toString(), &mods, &vk)) {
                *error = QStringLiteral("Atalho inválido: %1").arg(v.toString());
                return false;
            }
            (k == QLatin1String("HotkeySaveClip") ? u.hotkeySaveClip : u.hotkeyToggleRecording) = v.toString();
        }
        else if (k == QLatin1String("StartWithWindows")) u.startWithWindows = v.toBool();
        else if (k == QLatin1String("Notifications")) u.notifications = v.toBool();
        else if (k == QLatin1String("AutoUpdate")) u.autoUpdate = v.toBool();
        else if (k == QLatin1String("OpenMatchOnEnd")) u.openMatchOnEnd = v.toBool();
        else if (k == QLatin1String("CustomGames")) u.customGames = v.toString();
        else if (k == QLatin1String("GameFilter")) u.gameFilter = v.toString();
        else if (k == QLatin1String("GameList")) u.gameList = v.toStringList();
    }
    if (u.hotkeySaveClip.compare(u.hotkeyToggleRecording, Qt::CaseInsensitive) == 0) {
        *error = QStringLiteral("Os dois atalhos não podem ser iguais.");
        return false;
    }
    s = u.normalize();
    return true;
}

} // namespace aeonis::SettingsSchema
