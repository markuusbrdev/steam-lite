#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LOCAL_BIN="$HOME/.local/bin"
LEGACY_DROPIN="$HOME/.config/systemd/user/steam-launcher.service.d/10-steam-lite.conf"
DECKY_PLUGIN_DIR="$HOME/homebrew/plugins/decky-steam-lite"

echo "=== [1/5] Compilando steam-lite-overlay (C + X11 + Cairo + libevdev) ==="
make -C "$ROOT_DIR/overlay"

echo "=== [2/5] Instalando binários em $LOCAL_BIN ==="
mkdir -p "$LOCAL_BIN"
install -m 755 "$ROOT_DIR/overlay/steam-lite-overlay" "$LOCAL_BIN/steam-lite-overlay"
install -m 755 "$ROOT_DIR/daemon/steam-lite-run" "$LOCAL_BIN/steam-lite-run"
install -m 755 "$ROOT_DIR/daemon/steam-lite-decky.py" "$LOCAL_BIN/steam-lite-decky.py"
install -m 755 "$ROOT_DIR/daemon/steam-lite-screenshot.py" "$LOCAL_BIN/steam-lite-screenshot.py"
mkdir -p "$HOME/.local/share/steam-lite"
python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$ROOT_DIR/plugin/package.json" > "$HOME/.local/share/steam-lite/runtime-version"

echo "=== [3/5] Limpando resquícios da v0.1 (compatibilidade com GreenVapor) ==="
rm -f "$LOCAL_BIN/steam-lite-gate" "$LOCAL_BIN/steam-lite-launcher"
if [[ -f "$LEGACY_DROPIN" ]]; then
    rm -f "$LEGACY_DROPIN"
    systemctl --user daemon-reload || true
    echo "Removido drop-in antigo 10-steam-lite.conf (greenvapor-gamemode.conf preservado)."
fi

echo "=== [4/5] Instalando plugin Decky em $DECKY_PLUGIN_DIR ==="
sudo mkdir -p "$DECKY_PLUGIN_DIR/dist"
sudo install -m 644 "$ROOT_DIR/plugin/package.json" "$DECKY_PLUGIN_DIR/package.json"
sudo install -m 644 "$ROOT_DIR/plugin/plugin.json" "$DECKY_PLUGIN_DIR/plugin.json"
sudo install -m 644 "$ROOT_DIR/plugin/main.py" "$DECKY_PLUGIN_DIR/main.py"
sudo install -m 644 "$ROOT_DIR/plugin/dist/index.js" "$DECKY_PLUGIN_DIR/dist/index.js"

echo "=== [5/5] Verificando permissão do grupo 'input' (Home / F12 via evdev) ==="
if ! id -nG "$USER" | grep -qw input; then
    echo "Adicionando usuário '$USER' ao grupo 'input'..."
    sudo usermod -aG input "$USER"
    echo "[AVISO] Grupo 'input' adicionado. Reinicie a sessão/sistema uma vez para ativar o menu Home/F12."
else
    echo "Usuário '$USER' já pertence ao grupo 'input'."
fi

echo ""
echo "Instalação do Decky Lite concluída com sucesso!"
echo "- Reinicie o Decky Loader (sudo systemctl restart plugin_loader) ou reabra o Gaming Mode."
echo "- Aperte Start em qualquer jogo na biblioteca -> 'Adicionar ao Decky Lite' (ou adicione via Home + A -> Decky Lite)."
echo "- Durante o jogo, pressione Home (Xbox/PS/Nintendo) ou F12 para abrir o menu leve."
