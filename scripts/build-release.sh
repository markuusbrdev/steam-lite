#!/usr/bin/env bash
# Empacota a Release do Decky Lite (plugin .zip p/ Decky Loader + runtime .tar.gz p/ instalação 1-clique).
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$ROOT_DIR/plugin/package.json")"
OUT_DIR="$ROOT_DIR/release-dist"

echo "=== Empacotando Decky Lite v${VERSION} ==="

echo "[1/4] Compilando steam-lite-overlay..."
make -C "$ROOT_DIR/overlay" clean all
"$ROOT_DIR/overlay/steam-lite-overlay" --version

rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR"

echo "[2/4] Gerando ZIP instalável do Decky Loader (DeckyLite-v${VERSION}.zip)..."
STAGE_PLUGIN="$OUT_DIR/_stage_plugin/decky-steam-lite"
mkdir -p "$STAGE_PLUGIN/dist"
install -m 644 "$ROOT_DIR/plugin/plugin.json" "$STAGE_PLUGIN/plugin.json"
install -m 644 "$ROOT_DIR/plugin/package.json" "$STAGE_PLUGIN/package.json"
install -m 644 "$ROOT_DIR/plugin/main.py" "$STAGE_PLUGIN/main.py"
install -m 644 "$ROOT_DIR/plugin/dist/index.js" "$STAGE_PLUGIN/dist/index.js"
install -m 644 "$ROOT_DIR/README.md" "$STAGE_PLUGIN/README.md"

python3 - "$OUT_DIR/_stage_plugin" "$OUT_DIR/DeckyLite-v${VERSION}.zip" <<'PYEOF'
import os, sys, zipfile
src_root, out_zip = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED) as zf:
    for root, dirs, files in os.walk(src_root):
        dirs.sort()
        for f in sorted(files):
            full = os.path.join(root, f)
            arc = os.path.relpath(full, src_root)
            zf.write(full, arc)
PYEOF
rm -rf "$OUT_DIR/_stage_plugin"

echo "[3/4] Gerando pacote runtime para instalação 1-clique (steam-lite-runtime-x86_64.tar.gz)..."
STAGE_RT="$OUT_DIR/_stage_rt/steam-lite-runtime"
mkdir -p "$STAGE_RT"
printf '%s\n' "$VERSION" > "$STAGE_RT/VERSION"
install -m 755 "$ROOT_DIR/daemon/steam-lite-run" "$STAGE_RT/steam-lite-run"
install -m 755 "$ROOT_DIR/daemon/steam-lite-decky.py" "$STAGE_RT/steam-lite-decky.py"
install -m 755 "$ROOT_DIR/daemon/steam-lite-screenshot.py" "$STAGE_RT/steam-lite-screenshot.py"
install -m 755 "$ROOT_DIR/overlay/steam-lite-overlay" "$STAGE_RT/steam-lite-overlay"
install -m 644 "$ROOT_DIR/overlay/steam-lite-overlay.c" "$STAGE_RT/steam-lite-overlay.c"
install -m 644 "$ROOT_DIR/overlay/Makefile" "$STAGE_RT/Makefile"

tar -C "$OUT_DIR/_stage_rt" -czf "$OUT_DIR/steam-lite-runtime-x86_64.tar.gz" steam-lite-runtime
rm -rf "$OUT_DIR/_stage_rt"

echo "[4/4] Gerando SHA256SUMS.txt..."
(cd "$OUT_DIR" && sha256sum "DeckyLite-v${VERSION}.zip" "steam-lite-runtime-x86_64.tar.gz" > SHA256SUMS.txt)

echo ""
echo "Pacotes gerados em $OUT_DIR:"
ls -lh "$OUT_DIR"
cat "$OUT_DIR/SHA256SUMS.txt"
