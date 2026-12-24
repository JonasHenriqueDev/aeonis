# CLAUDE.md

## Fluxo de git e releases

- Textos do app, comentários e mensagens de commit em pt-BR.
- **Tudo automático, sem perguntar** (autorizado pelo usuário): ao terminar, commite e faça push para a `main`
  (em worktree, traga a branch para a `main`); sem PR nem branch parada. Se o app mudou para o usuário, suba a
  versão (patch) e publique a release.
- Versão: `project(Aeonis VERSION x.y.z)` no `CMakeLists.txt`. Outras sessões também lançam versões: antes,
  `git fetch --tags` e use a próxima depois da maior tag.
- Release: `scripts/package.ps1`, push na `main` e `gh release create vx.y.z --title "Aeonis x.y.z"` com os três
  arquivos de `dist\` (`Aeonis-Setup-x.y.z.exe`, `Aeonis-x.y.z-portable.zip`, `Aeonis-Portable-x.y.z.exe`) e notas em
  pt-BR no formato das anteriores (Download, Novidades). O AutoUpdater depende do `Aeonis-Setup-*.exe` da release
  mais recente; o `package.ps1` recusa empacotar se o `Aeonis.exe` não se apresentar com a versão do pacote.
- **Releases precisam do cliente OAuth do YouTube** (`AEONIS_YOUTUBE_CLIENT_ID`/`_SECRET`, variáveis do usuário;
  nunca commitar). Sessão aberta antes delas existirem não as herda: carregue no processo do build com
  `foreach ($v in "AEONIS_YOUTUBE_CLIENT_ID","AEONIS_YOUTUBE_CLIENT_SECRET") { Set-Item "env:$v" ([Environment]::GetEnvironmentVariable($v,"User")) }`.

**GitHub Actions** (`.github/workflows/build.yml`): cada push na `main` ou em `claude/**` compila, testa e guarda o
instalador por 5 dias. Serve para conferir sem o PC; ele sai sem o cliente OAuth do YouTube, então **nunca publique
release com esse instalador**. Qt e commit do vcpkg estão fixados no workflow: mude junto com os do PC.

## Comandos

Windows only. Requer Visual Studio 2022/2026 (C++), Qt 6.8+ MSVC com Qt Multimedia (padrão
`C:\Qt\6.11.3\msvc2022_64`) e vcpkg (padrão `D:\Dev\vcpkg`).

```powershell
.\scripts\build.ps1                  # vcpkg (FFmpeg) + CMake + build Release + ctest
.\scripts\build.ps1 -SkipTests
.\scripts\build.ps1 -Config Debug
.\scripts\package.ps1                # build + instalador/zip/portátil em dist\ (precisa do Inno Setup 6)
```

Testes (Qt Test, um único executável `tst_core`). Para rodar um teste só, passe o nome da função:

```powershell
$env:PATH = "C:\Qt\6.11.3\msvc2022_64\bin;$env:PATH"
.\build\Release\tst_core.exe settingsDefaultsAndModes
```

Teste de ponta a ponta da captura, sem interface (resultado em `%LOCALAPPDATA%\Aeonis\selftest.txt`):

```powershell
.\build\Release\Aeonis.exe --selftest --seconds 10   # também: --encoder CpuX264, --no-audio, --mic, --out pasta
```

O app é de instância única (mutex `Aeonis.SingleInstance`): se o Aeonis instalado estiver aberto, abrir a
build só traz a janela dele para frente. Pode fechá-lo para testar (`Stop-Process -Name Aeonis`) e reabrir no
fim (`%LOCALAPPDATA%\Programs\Aeonis\Aeonis.exe --minimized`). A build precisa do Qt no `PATH` (sem ele sai
com 0xC0000135); `Aeonis.exe --ui-screenshot arquivo.png [--open página]` abre a janela, salva a imagem
após 6 s e encerra.

**Nunca rode o `Aeonis.exe` (nem `--ui-screenshot`) com `AEONIS_DATA` numa pasta vazia/temporária**: sem o
`saved.json` real, o limite de armazenamento apaga de vez (sem Lixeira) vídeos marcados como salvos. Para
testar a UI use os dados reais; `AEONIS_DATA` temporário só serve para o `tst_core`.

## Arquitetura

Um processo só, C++20 + Qt 6 + FFmpeg (libav* linkado estaticamente via vcpkg). O CMake gera a biblioteca
`aeonis_engine` (core/capture/audio/games/Hotkeys/LibraryModel, usada também pelos testes) e o executável
`Aeonis` (app/ui + módulo QML `Aeonis`).

- **Captura** (`src/capture/CaptureEngine`): Desktop Duplication → encoder de hardware recebendo a textura
  D3D11 (NVENC/AMF zero-copy; QSV/x264 como alternativa) → segmentos MPEG-TS de 2 s em disco com o áudio
  (`audio/AudioMixer`, WASAPI → AAC). Replay buffer, clipes e gravação longa saem desses mesmos segmentos
  por concatenação sem re-encode. Os métodos bloqueiam: são chamados de uma thread de trabalho.
- **Controlador** (`src/app/App`): app de bandeja que vive sempre. Detecta jogos (`games/GameWatcher`),
  liga/desliga a captura e salva clipes. Toda operação da captura passa por uma fila serial (`enqueue`,
  `QThreadPool` com 1 thread) para manter a ordem (ex.: destaque pendente salvo antes de encerrar a sessão).
- **Destaques**: `games/EventSources` (APIs locais do LoL e Game State Integration do CS2) emite eventos;
  cada evento vira `Library::event` (marcador na linha do tempo) e, conforme o `CaptureMode`, vai para o
  `Highlighter`, que junta eventos próximos num único clipe.
- **YouTube** (`share/YouTube`): login OAuth no navegador (loopback 127.0.0.1 + PKCE), token no Gerenciador de
  Credenciais do Windows, upload resumable em partes de 8 MB; links enviados em `youtube.json`. Fora da UI desde a 1.5.20
  (`qml/YouTubeDialog` sem uso): o player usa **Copiar link** só em clipes (`share/LinkShare`, qu.ax anônimo e permanente, até 250 MB; acima
  comprime com `Media::compressTo`), links em `links.json`. `AEONIS_NET_TEST=1` faz o `tst_core` enviar de verdade.
- **Histórico** (`core/Library`): `%LOCALAPPDATA%\Aeonis\library.jsonl`, append-only, no formato da antiga
  versão C# (sessões, clipes, eventos) mais `info` (campeão, KDA, fila, resultado e o 0:00 do relógio do LoL;
  o último da sessão vale). `ui/LibraryModel` varre a pasta de vídeos e cruza com esse histórico para montar
  partidas, jogos, marcadores e o tempo de cada clipe na partida.
- **LoL** (`games/EventSources`): a gravação longa começa com o processo e é adiantada para o 0:00 do relógio
  (`CaptureEngine::moveRecordingStart`) quando a Live Client Data API mostra o `gameTime`; a fila vem do
  lockfile do cliente (LCU) e o ícone do campeão do Data Dragon (cache em `icons\lol-*.png`).
- **Deadlock** (`games/DeadlockMatch`): eventos vêm da deadlock-api.com depois da partida. Consultas que caem na Steam têm
  cota de 2/h por IP e **as recusadas também contam**: use `disable_steam=true` nas repetições e respeite o ritmo de `m_nextSteam`.
  As assistências saem de uma consulta SQL ao replay (`/v1/matches/demo/query`). `AEONIS_DEADLOCK_NET=partida;conta` testa de verdade.
- **Configurações**: `core/Settings` lê/grava `settings.json` com chaves PascalCase e enums como texto,
  compatível com a versão C#; chaves desconhecidas são preservadas em `extra`. Para adicionar uma opção:
  campo em `Settings.h`, `KnownKeys`/`fromJson`/`toJson`/`normalize` em `Settings.cpp`, e `fields()`/`apply()`
  em `ui/SettingsSchema.cpp` — a tela de configurações é gerada desse esquema (`qml/SettingsView` +
  `qml/SettingRow`, que escolhe o controle pelo `type`: bool, select, preset, int, number, hotkey, folder, games, customgames…). Listas e Flickables usam `qml/FastWheel` para a roda do mouse.
- **UI**: QML (estilo FluentWinUI3, tema escuro em `qml/Theme.qml`). Tela inicial = `qml/SessionsView` (Sessões › jogo › dia, faixa de sessões e player embutido, no estilo do Outplayed); a seleção fica em `win.selGame/selDay/selSession`. `app/WindowHost` cria a janela só quando
  aberta e a destrói ao fechar para devolver memória; `ui/Backend` é o objeto `App` exposto ao QML. Arquivos
  QML novos precisam entrar em `qt_add_qml_module` no `CMakeLists.txt`.
- **Barra de título própria**: a janela é `FramelessWindowHint` com `qml/TitleBar.qml`; o `TitleBarFilter`
  (`app/WindowHost.cpp`) devolve os estilos nativos e trata `WM_NCCALCSIZE`/`WM_NCHITTEST` para manter arrastar,
  Aero Snap e redimensionar. A área arrastável vem das propriedades `titleBarHeight`/`titleBarButtonsWidth` do `Main.qml`.
- **Ícones**: `assets/icons/*.png` vão no qrc (`app/AppIcon`); `assets/aeonis.ico` vai no exe pelo `.rc`. O
  processo usa o AppUserModelID `Aeonis.Aeonis`, o mesmo dos atalhos criados em `installer/aeonis.iss`.

O instalador usa o mesmo AppId da versão C# para atualizar no lugar. Ele apaga o `install.ini` no início e o
grava depois de todos os arquivos: sem esse marcador da versão atual, o app reinstala a release mais recente
(`AutoUpdater::installIncomplete`), mesmo com a atualização automática desligada. A versão do app vem de
`project(Aeonis VERSION x.y.z)` no `CMakeLists.txt`.

## Revisão e testes

Ao terminar uma funcionalidade completa, chame o subagente testador e depois o revisor (não para mudanças
pequenas: texto, estilo, renomear, configuração). Corrija o que apontarem e rode só o testador de novo. Se o
usuário disser "sem revisão", pule os dois. O revisor não tem Bash: passe o `git diff` (e os arquivos novos).
