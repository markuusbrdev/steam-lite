#!/usr/bin/env python3
"""Captura screenshot no Gamescope, salva em ~/Imagens/<Jogo> e registra na Galeria da Steam.

Uso:
    steam-lite-screenshot.py --game-name "Nome do Jogo" [--steam-gameid 12345] \
        [--ui-display :0] [--game-display :1]

Estratégias de captura (em ordem):
  1. Átomo nativo do Gamescope (GAMESCOPECTRL_REQUEST_SCREENSHOT) -> suporta Vulkan WSI / HDR.
  2. Fallback via ffmpeg x11grab no display do jogo (:1) e depois no display UI (:0).

Saída JSON em stdout:
  {"ok": true, "path": "...", "folder": "Imagens/Nome do Jogo", "steam_added": true}
"""

import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

try:
    from PIL import Image
except Exception:
    Image = None


def get_pictures_dir() -> Path:
    try:
        out = subprocess.check_output(["xdg-user-dir", "PICTURES"], text=True, timeout=2).strip()
        if out and Path(out).is_dir():
            return Path(out)
    except Exception:
        pass
    for candidate in (Path.home() / "Imagens", Path.home() / "Pictures"):
        if candidate.is_dir():
            return candidate
    p = Path.home() / "Imagens"
    p.mkdir(parents=True, exist_ok=True)
    return p


def sanitize_folder_name(name: str) -> str:
    cleaned = re.sub(r'[\\/:*?"<>|\x00-\x1f]+', " ", (name or "").strip())
    cleaned = re.sub(r"\s+", " ", cleaned).strip(" .")
    return cleaned[:80] or "Decky Lite"


def _find_recent_gamescope_file(since_ts: float, target_path: Path) -> Path | None:
    if target_path.is_file() and target_path.stat().st_size > 1024:
        return target_path
    candidates = [Path("/tmp/gamescope.png")]
    candidates.extend(Path(p) for p in sorted(glob.glob("/tmp/gamescope_*.png")))
    candidates.extend(Path(p) for p in sorted(glob.glob("/tmp/gamescope_*.avif")))
    newest = None
    newest_m = 0.0
    for c in candidates:
        try:
            st = c.stat()
            if st.st_size > 1024 and st.st_mtime >= since_ts - 0.5 and st.st_mtime > newest_m:
                newest = c
                newest_m = st.st_mtime
        except OSError:
            continue
    return newest


def capture_via_gamescope(ui_display: str, tmp_target: Path) -> Path | None:
    if not shutil.which("xprop"):
        return None
    env = dict(os.environ)
    env["DISPLAY"] = ui_display or ":0"

    try:
        Path("/tmp/gamescope.png").unlink()
    except OSError:
        pass

    since = time.time()
    # Tenta primeiro o modo cardinal padrão do Gamescope (2 = tela composta, 1 = base)
    for mode in ("2", "1"):
        try:
            subprocess.run(
                [
                    "xprop", "-root",
                    "-f", "GAMESCOPECTRL_REQUEST_SCREENSHOT", "32c",
                    "-set", "GAMESCOPECTRL_REQUEST_SCREENSHOT", mode,
                ],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=2,
            )
        except Exception:
            continue

        deadline = time.time() + 1.0
        while time.time() < deadline:
            found = _find_recent_gamescope_file(since, tmp_target)
            if found:
                # Aguarda flush completo do arquivo
                time.sleep(0.08)
                return found
            time.sleep(0.06)

    return None


def capture_via_ffmpeg(display: str, out_png: Path) -> Path | None:
    if not shutil.which("ffmpeg") or not display:
        return None
    try:
        res = subprocess.run(
            [
                "ffmpeg", "-y", "-loglevel", "error",
                "-f", "x11grab",
                "-i", display,
                "-frames:v", "1",
                str(out_png),
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=5,
        )
        if res.returncode == 0 and out_png.is_file() and out_png.stat().st_size > 1024:
            return out_png
    except Exception:
        pass
    return None


# ---------- Parser / Writer de VDF texto (screenshots.vdf) ----------

def _unescape_vdf(s: str) -> str:
    return s.replace("\\\\", "\\").replace('\\"', '"')


def _escape_vdf(s: str) -> str:
    return str(s).replace("\\", "\\\\").replace('"', '\\"')


def _tokenize_vdf(text: str) -> list:
    tokens = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c in " \t\r\n":
            i += 1
        elif c == "/" and i + 1 < n and text[i + 1] == "/":
            nl = text.find("\n", i)
            i = n if nl == -1 else nl + 1
        elif c in "{}":
            tokens.append(c)
            i += 1
        elif c == '"':
            i += 1
            buf = []
            while i < n:
                ch = text[i]
                if ch == "\\" and i + 1 < n:
                    buf.append(text[i + 1])
                    i += 2
                elif ch == '"':
                    i += 1
                    break
                else:
                    buf.append(ch)
                    i += 1
            tokens.append(("STR", "".join(buf)))
        else:
            start = i
            while i < n and text[i] not in ' \t\r\n{}"':
                i += 1
            tokens.append(("STR", text[start:i]))
    return tokens


def parse_vdf_text(text: str) -> dict:
    tokens = _tokenize_vdf(text)
    pos = 0

    def parse_map():
        nonlocal pos
        out = {}
        while pos < len(tokens):
            tok = tokens[pos]
            if tok == "}":
                pos += 1
                break
            if isinstance(tok, tuple) and tok[0] == "STR":
                key = tok[1]
                pos += 1
                if pos >= len(tokens):
                    break
                nxt = tokens[pos]
                if nxt == "{":
                    pos += 1
                    out[key] = parse_map()
                elif isinstance(nxt, tuple) and nxt[0] == "STR":
                    pos += 1
                    out[key] = nxt[1]
                else:
                    pos += 1
            else:
                pos += 1
        return out

    return parse_map()


def dump_vdf_text(obj: dict, indent: int = 0) -> str:
    lines = []
    tabs = "\t" * indent
    for k, v in obj.items():
        ek = _escape_vdf(k)
        if isinstance(v, dict):
            lines.append(f'{tabs}"{ek}"')
            lines.append(f"{tabs}{{")
            lines.append(dump_vdf_text(v, indent + 1))
            lines.append(f"{tabs}}}")
        else:
            ev = _escape_vdf(v)
            lines.append(f'{tabs}"{ek}"\t\t"{ev}"')
    return "\n".join(lines)


def find_steam_userdata_dir() -> Path | None:
    base = Path.home() / ".local/share/Steam/userdata"
    if not base.is_dir():
        return None
    dirs = [d for d in base.iterdir() if d.is_dir() and d.name.isdigit() and d.name != "0"]
    if not dirs:
        return None
    # Prefere a conta modificada mais recentemente (ou que já tem 760/screenshots.vdf)
    dirs.sort(
        key=lambda d: (
            (d / "760/screenshots.vdf").is_file(),
            d.stat().st_mtime,
        ),
        reverse=True,
    )
    return dirs[0]


def register_in_steam_gallery(src_img: Path, game_name: str, steam_gameid: str) -> bool:
    if not steam_gameid or not steam_gameid.isdigit() or int(steam_gameid) <= 0:
        return False
    user_dir = find_steam_userdata_dir()
    if not user_dir:
        return False

    app_remote_dir = user_dir / "760" / "remote" / steam_gameid / "screenshots"
    thumb_dir = app_remote_dir / "thumbnails"
    thumb_dir.mkdir(parents=True, exist_ok=True)

    now_ts = int(time.time())
    ts_prefix = time.strftime("%Y%m%d%H%M%S", time.localtime(now_ts))
    seq = 1
    while (app_remote_dir / f"{ts_prefix}_{seq}.jpg").exists():
        seq += 1
    jpg_name = f"{ts_prefix}_{seq}.jpg"
    jpg_path = app_remote_dir / jpg_name
    thumb_path = thumb_dir / jpg_name

    width, height = 1920, 1080
    if Image is not None:
        try:
            with Image.open(src_img) as im:
                rgb = im.convert("RGB")
                width, height = rgb.size
                rgb.save(jpg_path, "JPEG", quality=94)
                tw = 200
                th = max(1, round(height * (tw / max(1, width))))
                thumb = rgb.resize((tw, th), Image.Resampling.LANCZOS)
                thumb.save(thumb_path, "JPEG", quality=85)
        except Exception:
            return False
    elif shutil.which("ffmpeg"):
        try:
            subprocess.run(
                ["ffmpeg", "-y", "-loglevel", "error", "-i", str(src_img), "-q:v", "2", str(jpg_path)],
                check=True,
                timeout=5,
            )
            subprocess.run(
                [
                    "ffmpeg", "-y", "-loglevel", "error",
                    "-i", str(src_img), "-vf", "scale=200:-1", "-q:v", "4", str(thumb_path),
                ],
                check=True,
                timeout=5,
            )
        except Exception:
            return False
    else:
        return False

    vdf_path = user_dir / "760" / "screenshots.vdf"
    vdf_path.parent.mkdir(parents=True, exist_ok=True)
    root = {}
    if vdf_path.is_file():
        try:
            root = parse_vdf_text(vdf_path.read_text(encoding="utf-8", errors="replace"))
        except Exception:
            root = {}

    shots = root.setdefault("screenshots", {})
    if not isinstance(shots, dict):
        shots = {}
        root["screenshots"] = shots

    # Para jogos não-Steam (gameid 64-bit > 2^32), garante o nome em shortcutnames
    if int(steam_gameid) > 0xFFFFFFFF:
        snames = shots.setdefault("shortcutnames", {})
        if isinstance(snames, dict) and game_name:
            snames[steam_gameid] = game_name

    game_entries = shots.setdefault(steam_gameid, {})
    if not isinstance(game_entries, dict):
        game_entries = {}
        shots[steam_gameid] = game_entries

    # Próximo índice numérico e hscreenshot único
    max_idx = -1
    max_h = 0
    for k, val in game_entries.items():
        if str(k).isdigit():
            max_idx = max(max_idx, int(k))
        if isinstance(val, dict) and str(val.get("hscreenshot", "")).isdigit():
            max_h = max(max_h, int(val["hscreenshot"]))

    next_idx = str(max_idx + 1)
    next_h = str(max_h + 1)

    game_entries[next_idx] = {
        "type": "1",
        "filename": f"{steam_gameid}/screenshots/{jpg_name}",
        "thumbnail": f"{steam_gameid}/screenshots/thumbnails/{jpg_name}",
        "vrfilename": "",
        "imported": "0",
        "width": str(width),
        "height": str(height),
        "gameid": steam_gameid,
        "creation": str(now_ts),
        "caption": "",
        "Permissions": "2",
        "hscreenshot": next_h,
    }

    tmp_vdf = vdf_path.with_suffix(".vdf.tmp")
    tmp_vdf.write_text(dump_vdf_text(root) + "\n", encoding="utf-8")
    tmp_vdf.replace(vdf_path)
    return True


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--game-name", default="Decky Lite")
    ap.add_argument("--steam-gameid", default="0")
    ap.add_argument("--ui-display", default=":0")
    ap.add_argument("--game-display", default=":1")
    args = ap.parse_args()

    pics_root = get_pictures_dir()
    folder_name = sanitize_folder_name(args.game_name)
    out_dir = pics_root / folder_name
    out_dir.mkdir(parents=True, exist_ok=True)

    ts_label = time.strftime("%Y%m%d_%H%M%S")
    final_png = out_dir / f"screenshot_{ts_label}.png"
    seq = 1
    while final_png.exists():
        final_png = out_dir / f"screenshot_{ts_label}_{seq}.png"
        seq += 1

    tmp_capture = Path(f"/tmp/decky_lite_cap_{os.getpid()}.png")
    captured = capture_via_gamescope(args.ui_display, tmp_capture)
    if captured is None:
        captured = capture_via_ffmpeg(args.game_display, tmp_capture)
    if captured is None and args.ui_display != args.game_display:
        captured = capture_via_ffmpeg(args.ui_display, tmp_capture)

    if captured is None:
        print(json.dumps({"ok": False, "error": "Falha ao capturar tela"}, ensure_ascii=False))
        return 1

    try:
        if captured.suffix.lower() == ".png":
            shutil.copy2(captured, final_png)
        elif Image is not None:
            with Image.open(captured) as im:
                im.save(final_png, "PNG")
        elif shutil.which("ffmpeg"):
            subprocess.run(
                ["ffmpeg", "-y", "-loglevel", "error", "-i", str(captured), str(final_png)],
                check=True,
                timeout=5,
            )
        else:
            final_png = out_dir / f"screenshot_{ts_label}{captured.suffix}"
            shutil.copy2(captured, final_png)
    finally:
        for p in (tmp_capture, Path("/tmp/gamescope.png")):
            try:
                if p.exists():
                    p.unlink()
            except OSError:
                pass

    steam_added = register_in_steam_gallery(final_png, args.game_name, args.steam_gameid)
    rel_folder = f"{pics_root.name}/{folder_name}"
    print(json.dumps({
        "ok": True,
        "path": str(final_png),
        "filename": final_png.name,
        "folder": rel_folder,
        "steam_added": steam_added,
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
