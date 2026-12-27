# Decky Lite (Decky Plugin + Supervisor Leve para BC-250 / CachyOS Handheld)

Extensão criada para a sessão Steam Gamescope do **CachyOS Handheld** na **AMD BC-250** (16 GB unificados), 100% compatível com **GreenVapor** e inspirada na arquitetura do **KytyPS5-Native**.

## Como funciona

1. **Plugin Decky (`Decky Lite`)**:
   - **Menu do jogo (botão Start / Options na biblioteca):** adiciona a opção **"Adicionar ao Decky Lite"** (que vira **"Remover do Decky Lite"** após adicionada) em qualquer jogo — Steam, Não-Steam, Emuladores e jogos do Heroic/Lutris adicionados à Steam.
   - **Painel QAM (`Home + A`):** mostra status do serviço em segundo plano, RAM atual da Steam + Decky liberável, compatibilidade com GreenVapor, lista dos jogos adicionados e seletor para adicionar jogos direto pelo painel.
   - Usa as APIs em tempo real do cliente Steam (`SetAppLaunchOptions` / `SetShortcutLaunchOptions`) — não precisa reiniciar a Steam e preserva `WINEDLLOVERRIDES`, `--steamless` e argumentos originais.

2. **`steam-lite-run` (Wrapper universal via `%command%` — 2 modos)**:
   - **Modo Híbrido (padrão para jogos Steam e GreenVapor — 100% estável):**
     - Mantém a Steam, GreenVapor (`GreenTools.so` / `CloudRedirect`), Steam Input e Decky Loader intactos (sem `memory.high`/zswap e sem disputar o WebSocket do Decky).
     - Fecha aplicativos pesados em segundo plano como **Discord / Vesktop** (mascarando `steamcord-vesktop.service` em `--runtime` durante o jogo, liberando **~1,1 GB reais**, e desmascarando ao sair para o Steamcord reabrir) e opcionalmente navegadores (Firefox / Chrome / Brave).
     - Mantém o botão **Home/PS** 100% livre para a Steam (o menu leve fica exclusivo do Modo Completo; no Modo Híbrido o monitor roda silenciosamente apenas para **PrintScreen** e alerta de RAM baixa `< 300 MB`).
   - **Modo Completo (padrão para Emuladores, Heroic e Não-Steam DRM-free):**
     - Desacopla o jogo via `systemd-run --user`, fecha a Steam via `systemctl --user mask --runtime steam-launcher.service` + `stop` (**sem tocar no `greenvapor-gamemode.conf`**) e desativa todos os plugins do Decky (**~2–2,5 GB livres**).
     - Ajusta a resolução nativa no Gamescope (`GAMESCOPE_XWAYLAND_MODE_CONTROL`), usa **Home/PS** ou **F12** para o menu leve e restaura Decky + Steam (com GreenVapor) ao sair.

3. **`steam-lite-overlay` (C puro + X11 + Cairo + libevdev)**:
   - Único processo leve (~6–10 MB) rodando em segundo plano junto ao jogo.
   - Captura globalmente **F12** ou botão **Home / Guide / PS** (`BTN_MODE`) para o menu e **PrintScreen** para screenshot instantânea.
   - Aplica `EVIOCGRAB` apenas enquanto o menu estiver aberto (nada vaza para o jogo atrás).
   - Mantém o foco do Gamescope (`STEAM_GAME` em `:1` + `GAMESCOPECTRL_BASELAYER_APPID` em `:0`).
   - Painel lateral em tempo real com os **8 maiores consumidores de RAM** agrupados por processo + legenda de cores + Livre/Swap.
   - **Alerta automático de RAM baixa** no canto da tela quando restarem `< 300 MB` livres (avisando sobre uso de zswap/swap acima de 16 GB).
   - Menu centralizado:
     - **Continuar Jogo**
     - **Volume** (`◀ / ▶` ajusta ±5%, `A` silencia)
     - **Saída de Áudio** (`◀ / ▶` ou `A` alterna entre fone, HDMI, Bluetooth e move o áudio do jogo na hora)
     - **MangoHud: ATIVADO / DESATIVADO**
     - **Tirar Screenshot** (piscada na tela + notificação no canto, salva em `~/Imagens/<Nome do Jogo>` e registra na galeria da Steam)
     - **Fechar Jogo e Voltar para a Steam**

## Instalação (Recomendada — 100% pelo Gaming Mode)

1. Baixe **`DeckyLite-v0.4.2.zip`** na aba [**Releases**](https://github.com/markuusbrdev/steam-lite/releases/latest) (ou copie o link direto do `.zip`).
2. No Gaming Mode, abra **Decky Loader → Configurações → Desenvolvedor → Instalar Plugin a partir de ZIP** (ou **Instalar a partir de URL**) e selecione o `DeckyLite-v0.4.2.zip`.
3. Abra o plugin **Decky Lite** no menu **Home + A** e clique em **"Instalar Serviço (1 clique)"** — o plugin baixa automaticamente o serviço da Release oficial no GitHub e instala em `~/.local/bin/` (sem precisar de `sudo` ou terminal).

## Instalação manual (a partir do código-fonte)

```bash
chmod +x install.sh uninstall.sh
./install.sh
sudo systemctl restart plugin_loader
```

## Desinstalação

```bash
./uninstall.sh
```
