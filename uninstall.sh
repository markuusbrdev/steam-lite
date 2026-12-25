#!/usr/bin/env bash
set -euo pipefail

LOCAL_BIN="$HOME/.local/bin"
LEGACY_DROPIN="$HOME/.config/systemd/user/steam-launcher.service.d/10-steam-lite.conf"
DECKY_PLUGIN_DIR="$HOME/homebrew/plugins/decky-steam-lite"

echo "Removendo Decky Lite..."
rm -f "$LOCAL_BIN/steam-lite-overlay" \
      "$LOCAL_BIN/steam-lite-run" \
      "$LOCAL_BIN/steam-lite-decky.py" \
      "$LOCAL_BIN/steam-lite-screenshot.py" \
      "$LOCAL_BIN/steam-lite-gate" \
      "$LOCAL_BIN/steam-lite-launcher" \
      "$LEGACY_DROPIN"

systemctl --user unmask --runtime steam-launcher.service 2>/dev/null || true
systemctl --user unmask --runtime steamcord-vesktop.service 2>/dev/null || true
systemctl --user daemon-reload 2>/dev/null || true

if [[ -d "$DECKY_PLUGIN_DIR" ]]; then
    sudo rm -rf "$DECKY_PLUGIN_DIR"
fi

echo "Desinstalação concluída."
echo "Dica: se algum jogo ainda tiver 'steam-lite-run' nas Opções de Lançamento da Steam, remova-o antes de abrir o jogo."
