import asyncio
import grp
import json
import os
import pwd
import re
import shutil
import ssl
import struct
import subprocess
import tarfile
import tempfile
import urllib.request
from pathlib import Path
from typing import Any, Dict, List

import decky

PLUGIN_VERSION = "0.4.2"
GITHUB_REPO = "markuusbrdev/steam-lite"
RUNTIME_ASSET_NAME = "steam-lite-runtime-x86_64.tar.gz"
RUNTIME_URLS = (
    f"https://github.com/{GITHUB_REPO}/releases/latest/download/{RUNTIME_ASSET_NAME}",
    f"https://github.com/{GITHUB_REPO}/releases/download/v{PLUGIN_VERSION}/{RUNTIME_ASSET_NAME}",
)

DECKY_USER = getattr(decky, "DECKY_USER", "deck") or "deck"
USER_INFO = pwd.getpwnam(DECKY_USER)
USER_HOME = Path(USER_INFO.pw_dir)
USER_UID = USER_INFO.pw_uid
USER_GID = USER_INFO.pw_gid

LOCAL_BIN = USER_HOME / ".local/bin"
WRAPPER_BIN = LOCAL_BIN / "steam-lite-run"
OVERLAY_BIN = LOCAL_BIN / "steam-lite-overlay"
DECKY_HELPER = LOCAL_BIN / "steam-lite-decky.py"
SCREENSHOT_HELPER = LOCAL_BIN / "steam-lite-screenshot.py"

CONFIG_DIR = USER_HOME / ".config/steam-lite"
SETTINGS_FILE = CONFIG_DIR / "settings.json"
SHARE_DIR = USER_HOME / ".local/share/steam-lite"
RUNTIME_VERSION_FILE = SHARE_DIR / "runtime-version"
DISABLED_PLUGINS_FILE = SHARE_DIR / "plugins-disabled.json"
NOTICE_FILE = SHARE_DIR / "last_notice.json"
SYSTEMD_DROPIN_DIR = USER_HOME / ".config/systemd/user/steam-launcher.service.d"
LEGACY_DROPIN = SYSTEMD_DROPIN_DIR / "10-steam-lite.conf"
GREENVAPOR_DROPIN = SYSTEMD_DROPIN_DIR / "greenvapor-gamemode.conf"
RUNTIME_DIR = Path(f"/run/user/{USER_UID}")

EMULATOR_HINTS = (
    "rpcs3", "dolphin", "pcsx2", "yuzu", "ryujinx", "eden", "suyu", "citra",
    "azahar", "duckstation", "ppsspp", "retroarch", "cemu", "xemu", "shadps4",
    "flycast", "melonds", "mgba", "vita3k", "xenia", "es-de", "pegasus",
)

STEAM_TOOL_NAME_HINTS = (
    "proton ", "proton-", "steam linux runtime", "steamworks common redistributables",
    "steamvr", "steam controller", "dedicated server", "sdk",
)


def _fix_owner(path: Path) -> None:
    if os.geteuid() == 0:
        try:
            os.chown(path, USER_UID, USER_GID)
        except OSError:
            pass


# ---------- Settings ----------

def _default_settings() -> Dict[str, Any]:
    return {
        "disable_decky_plugins": True,
        "close_discord": True,
        "close_browsers": False,
        "keep_mangoapp": True,
        "keep_plugins": [],
        "managed_games": {},
    }


def _default_mode_for_game(is_shortcut: bool) -> str:
    return "full" if is_shortcut else "hybrid"


def load_settings() -> Dict[str, Any]:
    base = _default_settings()
    if SETTINGS_FILE.is_file():
        try:
            data = json.loads(SETTINGS_FILE.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                base.update(data)
        except Exception as exc:
            decky.logger.warning(f"Falha ao ler settings.json: {exc}")
    if not isinstance(base.get("managed_games"), dict):
        base["managed_games"] = {}
    if not isinstance(base.get("keep_plugins"), list):
        base["keep_plugins"] = []
    # Garante campo "mode" em jogos salvos anteriormente (migração automática)
    for g in base["managed_games"].values():
        if isinstance(g, dict) and g.get("mode") not in ("hybrid", "full"):
            g["mode"] = _default_mode_for_game(bool(g.get("is_shortcut", False)))
    return base


def save_settings(data: Dict[str, Any]) -> None:
    CONFIG_DIR.mkdir(parents=True, exist_ok=True)
    _fix_owner(CONFIG_DIR)
    tmp = SETTINGS_FILE.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False), encoding="utf-8")
    _fix_owner(tmp)
    tmp.replace(SETTINGS_FILE)
    _fix_owner(SETTINGS_FILE)


# ---------- Binary Steam shortcuts.vdf parser ----------

def _read_cstring(data: bytes, pos: int):
    end = data.index(b"\x00", pos)
    return data[pos:end].decode("utf-8", errors="replace"), end + 1


def _parse_vdf_map(data: bytes, pos: int):
    result: Dict[str, Any] = {}
    length = len(data)
    while pos < length:
        tag = data[pos]
        pos += 1
        if tag == 0x08:
            break
        key, pos = _read_cstring(data, pos)
        if tag == 0x00:
            val, pos = _parse_vdf_map(data, pos)
            result[key] = val
        elif tag == 0x01:
            val, pos = _read_cstring(data, pos)
            result[key] = val
        elif tag == 0x02:
            val = struct.unpack_from("<I", data, pos)[0]
            pos += 4
            result[key] = val
        else:
            break
    return result, pos


def _classify_shortcut(exe: str, opts: str) -> tuple:
    low = f"{exe} {opts}".lower()
    if "kytyps5-run" in low or "kytyps5-native" in low:
        return "KytyPS5-Native", True
    if "heroic" in low or "legendary" in low or "gogdl" in low or "nile" in low:
        return "Heroic", False
    if "lutris" in low:
        return "Lutris", False
    if any(h in low for h in EMULATOR_HINTS):
        return "Emulador", False
    return "Não-Steam", False


def _load_shortcuts() -> List[Dict[str, Any]]:
    steam_userdata = USER_HOME / ".local/share/Steam/userdata"
    if not steam_userdata.is_dir():
        return []
    seen = set()
    items: List[Dict[str, Any]] = []
    for vdf_path in sorted(steam_userdata.glob("*/config/shortcuts.vdf")):
        try:
            raw = vdf_path.read_bytes()
            if not raw:
                continue
            root, _ = _parse_vdf_map(raw, 0)
            shortcuts_map = root.get("shortcuts") or root.get("Shortcuts") or {}
            for _, entry in shortcuts_map.items():
                if not isinstance(entry, dict):
                    continue
                lower = {k.lower(): v for k, v in entry.items()}
                name = str(lower.get("appname") or "").strip()
                exe_raw = str(lower.get("exe") or "").strip().strip('"')
                opts_raw = str(lower.get("launchoptions") or "").strip()
                appid = int(lower.get("appid") or 0)
                if not name or not exe_raw or appid <= 0:
                    continue
                key = str(appid)
                if key in seen:
                    continue
                seen.add(key)
                source, is_kyty = _classify_shortcut(exe_raw, opts_raw)
                items.append({
                    "appid": key,
                    "name": name,
                    "source": source,
                    "is_shortcut": True,
                    "is_kyty": is_kyty,
                    "has_wrapper": "steam-lite-run" in opts_raw,
                })
        except Exception as exc:
            decky.logger.warning(f"Falha ao ler {vdf_path}: {exc}")
    return items


# ---------- Steam library (appmanifest_*.acf) ----------

def _get_steam_library_paths() -> List[Path]:
    default_apps = USER_HOME / ".local/share/Steam/steamapps"
    paths: List[Path] = []
    if default_apps.is_dir():
        paths.append(default_apps)
    lib_vdf = default_apps / "libraryfolders.vdf"
    if lib_vdf.is_file():
        try:
            text = lib_vdf.read_text(encoding="utf-8", errors="replace")
            for match in re.finditer(r'"path"\s+"([^"]+)"', text):
                p = Path(match.group(1).replace("\\\\", "\\")) / "steamapps"
                if p.is_dir() and p not in paths:
                    paths.append(p)
        except Exception:
            pass
    return paths


def _load_steam_games() -> List[Dict[str, Any]]:
    items: List[Dict[str, Any]] = []
    seen = set()
    for lib_dir in _get_steam_library_paths():
        for acf in sorted(lib_dir.glob("appmanifest_*.acf")):
            try:
                text = acf.read_text(encoding="utf-8", errors="replace")
                m_id = re.search(r'"appid"\s+"(\d+)"', text)
                m_name = re.search(r'"name"\s+"([^"]+)"', text)
                if not m_id or not m_name:
                    continue
                appid = m_id.group(1)
                name = m_name.group(1).strip()
                if appid in seen or not name:
                    continue
                low_name = name.lower()
                if any(hint in low_name for hint in STEAM_TOOL_NAME_HINTS):
                    continue
                seen.add(appid)
                items.append({
                    "appid": appid,
                    "name": name,
                    "source": "Steam",
                    "is_shortcut": False,
                    "is_kyty": False,
                    "has_wrapper": False,
                })
            except Exception:
                continue
    return items


def _detect_runtime_version() -> str:
    if RUNTIME_VERSION_FILE.is_file():
        try:
            ver = RUNTIME_VERSION_FILE.read_text(encoding="utf-8").strip()
            if ver:
                return ver
        except OSError:
            pass
    if OVERLAY_BIN.is_file() and os.access(OVERLAY_BIN, os.X_OK):
        try:
            out = subprocess.check_output(
                [str(OVERLAY_BIN), "--version"],
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=2,
            ).strip()
            parts = out.split()
            if len(parts) >= 2:
                return parts[-1]
        except Exception:
            pass
    return ""


def _version_tuple(v: str) -> tuple:
    nums = re.findall(r"\d+", v or "")
    return tuple(int(x) for x in nums[:3]) if nums else (0, 0, 0)


def _download_file(url: str, dest: Path) -> None:
    curl_bin = shutil.which("curl")
    if curl_bin:
        env = dict(os.environ)
        env.pop("LD_LIBRARY_PATH", None)
        proc = subprocess.run(
            [
                curl_bin, "-fsSL",
                "--connect-timeout", "12",
                "--max-time", "90",
                "-H", "User-Agent: DeckyLite/" + PLUGIN_VERSION,
                "-o", str(dest),
                url,
            ],
            env=env,
            capture_output=True,
            text=True,
            timeout=95,
        )
        if proc.returncode == 0 and dest.is_file() and dest.stat().st_size > 1024:
            return
        raise RuntimeError(proc.stderr.strip() or f"curl falhou (código {proc.returncode})")

    ctx = None
    for ca in ("/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt"):
        if os.path.isfile(ca):
            ctx = ssl.create_default_context(cafile=ca)
            break
    req = urllib.request.Request(url, headers={"User-Agent": "DeckyLite/" + PLUGIN_VERSION})
    with urllib.request.urlopen(req, timeout=60, context=ctx) as resp, open(dest, "wb") as out:
        shutil.copyfileobj(resp, out)
    if not dest.is_file() or dest.stat().st_size <= 1024:
        raise RuntimeError("Download vazio ou incompleto.")


def _overlay_binary_works(bin_path: Path) -> bool:
    if not bin_path.is_file():
        return False
    try:
        os.chmod(bin_path, 0o755)
        env = dict(os.environ)
        env.pop("LD_LIBRARY_PATH", None)
        res = subprocess.run(
            [str(bin_path), "--version"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=3,
        )
        return res.returncode == 0
    except Exception:
        return False


def _install_service_from_github_sync() -> Dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="decky_lite_install_") as tmpdir:
        tmp = Path(tmpdir)
        archive = tmp / RUNTIME_ASSET_NAME

        last_err = None
        for url in RUNTIME_URLS:
            try:
                decky.logger.info(f"Baixando serviço Decky Lite de {url}...")
                _download_file(url, archive)
                last_err = None
                break
            except Exception as exc:
                last_err = exc
                decky.logger.warning(f"Falha ao baixar {url}: {exc}")

        if last_err is not None:
            return {
                "ok": False,
                "error": f"Não foi possível baixar o serviço do GitHub: {last_err}",
            }

        extract_dir = tmp / "extracted"
        extract_dir.mkdir(parents=True, exist_ok=True)
        try:
            with tarfile.open(archive, "r:gz") as tf:
                for member in tf.getmembers():
                    mpath = Path(member.name)
                    if mpath.is_absolute() or ".." in mpath.parts:
                        raise RuntimeError(f"Caminho inválido no pacote: {member.name}")
                tf.extractall(extract_dir)
        except Exception as exc:
            return {"ok": False, "error": f"Erro ao extrair pacote: {exc}"}

        # Localiza pasta raiz (pode vir na raiz ou dentro de 1 subpasta)
        src_root = extract_dir
        if not (src_root / "steam-lite-run").is_file():
            subdirs = [p for p in extract_dir.iterdir() if p.is_dir()]
            for sd in subdirs:
                if (sd / "steam-lite-run").is_file():
                    src_root = sd
                    break

        required = ("steam-lite-run", "steam-lite-decky.py", "steam-lite-screenshot.py")
        missing = [f for f in required if not (src_root / f).is_file()]
        if missing:
            return {"ok": False, "error": f"Pacote incompleto (faltando: {', '.join(missing)})"}

        overlay_src = src_root / "steam-lite-overlay"
        compiled_locally = False
        overlay_ok = _overlay_binary_works(overlay_src)
        if not overlay_ok and (src_root / "steam-lite-overlay.c").is_file() and shutil.which("gcc") and shutil.which("make"):
            decky.logger.info("Binário pré-compilado incompatível nesta distro; compilando localmente...")
            env = dict(os.environ)
            env.pop("LD_LIBRARY_PATH", None)
            build = subprocess.run(
                ["make", "-C", str(src_root), "clean", "all"],
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
            )
            if build.returncode == 0 and _overlay_binary_works(overlay_src):
                compiled_locally = True
                overlay_ok = True
            else:
                decky.logger.warning(f"Compilação local falhou: {build.stderr.strip()}")

        if not overlay_src.is_file():
            return {"ok": False, "error": "Binário steam-lite-overlay ausente no pacote."}

        LOCAL_BIN.mkdir(parents=True, exist_ok=True)
        _fix_owner(LOCAL_BIN)
        SHARE_DIR.mkdir(parents=True, exist_ok=True)
        _fix_owner(SHARE_DIR)

        for fname in ("steam-lite-run", "steam-lite-decky.py", "steam-lite-screenshot.py", "steam-lite-overlay"):
            dst = LOCAL_BIN / fname
            tmp_dst = LOCAL_BIN / f".{fname}.tmp"
            shutil.copy2(src_root / fname, tmp_dst)
            os.chmod(tmp_dst, 0o755)
            _fix_owner(tmp_dst)
            tmp_dst.replace(dst)
            _fix_owner(dst)

        version_str = PLUGIN_VERSION
        ver_file = src_root / "VERSION"
        if ver_file.is_file():
            v = ver_file.read_text(encoding="utf-8", errors="ignore").strip()
            if v:
                version_str = v
        RUNTIME_VERSION_FILE.write_text(version_str + "\n", encoding="utf-8")
        _fix_owner(RUNTIME_VERSION_FILE)

        # Limpa resquícios da v0.1 incompatíveis com GreenVapor
        for old in (LOCAL_BIN / "steam-lite-gate", LOCAL_BIN / "steam-lite-launcher", LEGACY_DROPIN):
            try:
                if old.exists():
                    old.unlink()
            except OSError:
                pass

        decky.logger.info(f"Serviço Decky Lite v{version_str} instalado em {LOCAL_BIN} (compiled_locally={compiled_locally}).")
        return {
            "ok": True,
            "version": version_str,
            "compiled_locally": compiled_locally,
            "overlay_works": overlay_ok,
        }


# ---------- System & Memory Status ----------

def _user_in_input_group() -> bool:
    try:
        g = grp.getgrnam("input")
        return DECKY_USER in g.gr_mem or USER_GID == g.gr_gid
    except KeyError:
        return False


def _is_session_active() -> bool:
    try:
        env = {
            "XDG_RUNTIME_DIR": str(RUNTIME_DIR),
            "DBUS_SESSION_BUS_ADDRESS": f"unix:path={RUNTIME_DIR}/bus",
            "PATH": "/usr/bin:/bin",
        }
        base = ["systemctl", "--user", "is-active", "--quiet", "steam-lite-session.service"]
        cmd = (["runuser", "-u", DECKY_USER, "--"] + base) if os.geteuid() == 0 else base
        return subprocess.run(cmd, env=env, timeout=3).returncode == 0
    except Exception:
        return False


def _get_memory_and_status() -> Dict[str, Any]:
    mem_total_kb = 0
    mem_avail_kb = 0
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem_total_kb = int(line.split()[1])
                elif line.startswith("MemAvailable:"):
                    mem_avail_kb = int(line.split()[1])
    except Exception:
        pass

    steam_rss_kb = 0
    decky_rss_kb = 0
    discord_rss_kb = 0
    try:
        for proc in Path("/proc").iterdir():
            if not proc.name.isdigit():
                continue
            try:
                comm = (proc / "comm").read_text(encoding="utf-8", errors="ignore").strip()
                cmdline = ""
                is_steam = comm in ("steam", "steamwebhelper")
                is_decky = False
                is_discord = False
                if not is_steam:
                    cmdline = (proc / "cmdline").read_text(encoding="utf-8", errors="ignore")
                    low_cmd = cmdline.lower()
                    if "homebrew/plugins/" in cmdline or "homebrew/services/PluginLoader" in cmdline:
                        is_decky = True
                    elif "/vesktop" in low_cmd or "/discord" in low_cmd or comm.lower() in ("vesktop", "discord"):
                        is_discord = True
                if not is_steam and not is_decky and not is_discord:
                    continue
                for line in (proc / "status").read_text(encoding="utf-8", errors="ignore").splitlines():
                    if line.startswith("VmRSS:"):
                        rss = int(line.split()[1])
                        if is_steam:
                            steam_rss_kb += rss
                        elif is_decky:
                            decky_rss_kb += rss
                        else:
                            discord_rss_kb += rss
                        break
            except Exception:
                continue
    except Exception:
        pass

    settings = load_settings()
    wrapper_ok = WRAPPER_BIN.is_file() and os.access(WRAPPER_BIN, os.X_OK)
    overlay_ok = OVERLAY_BIN.is_file() and os.access(OVERLAY_BIN, os.X_OK)
    decky_helper_ok = DECKY_HELPER.is_file() and os.access(DECKY_HELPER, os.X_OK)
    screenshot_helper_ok = SCREENSHOT_HELPER.is_file() and os.access(SCREENSHOT_HELPER, os.X_OK)
    input_group_ok = _user_in_input_group()
    legacy_dropin = LEGACY_DROPIN.exists()
    greenvapor_detected = GREENVAPOR_DROPIN.exists()

    steam_mb = round(steam_rss_kb / 1024)
    decky_mb = round(decky_rss_kb / 1024)
    discord_mb = round(discord_rss_kb / 1024)
    disable_decky = bool(settings.get("disable_decky_plugins", True))
    close_discord = bool(settings.get("close_discord", True))
    # O processo core do Decky Loader (~80 MB) fica de pé; os backends dos plugins são liberados
    decky_reclaimable_mb = max(0, decky_mb - 90) if disable_decky else 0
    discord_reclaimable_mb = discord_mb if close_discord else 0

    last_notice = None
    if NOTICE_FILE.is_file():
        try:
            last_notice = json.loads(NOTICE_FILE.read_text(encoding="utf-8"))
        except Exception:
            last_notice = None

    runtime_version = _detect_runtime_version()
    service_ready = wrapper_ok and overlay_ok and decky_helper_ok and screenshot_helper_ok and not legacy_dropin
    service_outdated = bool(
        service_ready
        and runtime_version
        and _version_tuple(runtime_version) < _version_tuple(PLUGIN_VERSION)
    )

    # Self-healing: se não há sessão ativa do Decky Lite e o Steamcord ficou em estado T (SIGSTOP), retoma
    session_active = _is_session_active() or (RUNTIME_DIR / "steam-lite/active.json").is_file()
    if not session_active:
        try:
            for proc in Path("/proc").iterdir():
                if not proc.name.isdigit():
                    continue
                cmdline = (proc / "cmdline").read_text(encoding="utf-8", errors="ignore")
                if "homebrew/plugins/Steamcord/main.py" in cmdline:
                    status_txt = (proc / "status").read_text(encoding="utf-8", errors="ignore")
                    if "State:\tT" in status_txt:
                        os.kill(int(proc.name), 18)  # SIGCONT
                        decky.logger.info("Self-healing: Steamcord retomado após parada inesperada.")
        except Exception:
            pass

    return {
        "plugin_version": PLUGIN_VERSION,
        "runtime_version": runtime_version,
        "service_outdated": service_outdated,
        "total_mb": round(mem_total_kb / 1024),
        "used_mb": round((mem_total_kb - mem_avail_kb) / 1024),
        "steam_mb": steam_mb,
        "decky_mb": decky_mb,
        "discord_mb": discord_mb,
        "reclaimable_mb": steam_mb + decky_reclaimable_mb + discord_reclaimable_mb,
        "wrapper_ok": wrapper_ok,
        "overlay_ok": overlay_ok,
        "decky_helper_ok": decky_helper_ok,
        "screenshot_helper_ok": screenshot_helper_ok,
        "input_group_ok": input_group_ok,
        "legacy_dropin": legacy_dropin,
        "greenvapor_detected": greenvapor_detected,
        "service_ready": service_ready,
        "session_active": session_active,
        "wrapper_path": str(WRAPPER_BIN),
        "settings": {
            "disable_decky_plugins": disable_decky,
            "close_discord": close_discord,
            "close_browsers": bool(settings.get("close_browsers", False)),
            "keep_mangoapp": bool(settings.get("keep_mangoapp", True)),
        },
        "managed_count": len(settings.get("managed_games", {})),
        "pending_plugin_restore": DISABLED_PLUGINS_FILE.is_file(),
        "last_notice": last_notice,
    }


# ---------- Decky Plugin Class ----------

class Plugin:
    async def _main(self):
        decky.logger.info(f"Decky Lite v{PLUGIN_VERSION} carregado.")

    async def _unload(self):
        decky.logger.info("Decky Lite descarregado.")

    async def get_status(self) -> Dict[str, Any]:
        return _get_memory_and_status()

    async def install_service(self) -> Dict[str, Any]:
        loop = asyncio.get_event_loop()
        return await loop.run_in_executor(None, _install_service_from_github_sync)

    async def update_settings(
        self,
        disable_decky_plugins: bool,
        keep_mangoapp: bool,
        close_discord: bool = True,
        close_browsers: bool = False,
    ) -> Dict[str, Any]:
        settings = load_settings()
        settings["disable_decky_plugins"] = bool(disable_decky_plugins)
        settings["keep_mangoapp"] = bool(keep_mangoapp)
        settings["close_discord"] = bool(close_discord)
        settings["close_browsers"] = bool(close_browsers)
        save_settings(settings)
        return {"ok": True}

    async def get_managed_games(self) -> Dict[str, Any]:
        settings = load_settings()
        return {
            "wrapper_path": str(WRAPPER_BIN),
            "games": settings.get("managed_games", {}),
        }

    async def save_managed_game(
        self,
        appid: str,
        name: str,
        is_shortcut: bool,
        source: str = "",
        orig_opts: str = "",
        mode: str = "",
    ) -> Dict[str, Any]:
        key = str(appid)
        settings = load_settings()
        managed = settings.setdefault("managed_games", {})
        resolved_mode = mode if mode in ("hybrid", "full") else _default_mode_for_game(bool(is_shortcut))
        managed[key] = {
            "appid": key,
            "name": str(name or f"App {key}"),
            "is_shortcut": bool(is_shortcut),
            "source": str(source or ("Não-Steam" if is_shortcut else "Steam")),
            "orig_opts": str(orig_opts or ""),
            "mode": resolved_mode,
        }
        save_settings(settings)
        decky.logger.info(f"Jogo adicionado ao Decky Lite ({resolved_mode}): {name} ({key})")
        return {"ok": True, "game": managed[key]}

    async def set_game_mode(self, appid: str, mode: str) -> Dict[str, Any]:
        key = str(appid)
        if mode not in ("hybrid", "full"):
            return {"ok": False, "error": "Modo inválido"}
        settings = load_settings()
        managed = settings.setdefault("managed_games", {})
        if key not in managed:
            return {"ok": False, "error": "Jogo não encontrado no Decky Lite"}
        managed[key]["mode"] = mode
        save_settings(settings)
        if NOTICE_FILE.is_file():
            try:
                NOTICE_FILE.unlink()
            except OSError:
                pass
        decky.logger.info(f"Modo alterado para {mode}: {managed[key].get('name')} ({key})")
        return {"ok": True, "game": managed[key]}

    async def dismiss_notice(self) -> Dict[str, Any]:
        try:
            NOTICE_FILE.unlink()
        except OSError:
            pass
        return {"ok": True}

    async def remove_managed_game(self, appid: str) -> Dict[str, Any]:
        key = str(appid)
        settings = load_settings()
        managed = settings.setdefault("managed_games", {})
        removed = managed.pop(key, None)
        save_settings(settings)
        if removed:
            decky.logger.info(f"Jogo removido do Decky Lite: {removed.get('name')} ({key})")
        return {"ok": True, "removed": removed}

    async def list_installed_games(self) -> List[Dict[str, Any]]:
        settings = load_settings()
        managed = settings.get("managed_games", {})
        all_games = _load_shortcuts() + _load_steam_games()
        for g in all_games:
            g["enabled"] = (g["appid"] in managed) or bool(g.get("has_wrapper"))
        all_games.sort(key=lambda x: (not x["enabled"], x["is_kyty"], x["name"].lower()))
        return all_games
