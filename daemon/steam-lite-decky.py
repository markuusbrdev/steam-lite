#!/usr/bin/env python3
"""Desativa os plugins do Decky Loader enquanto um jogo roda em Decky Lite e reativa depois.

Uso:
    steam-lite-decky.py disable
    steam-lite-decky.py enable
    steam-lite-decky.py status

Usa a própria API WebSocket local do Decky Loader (http://127.0.0.1:1337), exatamente
como o menu de plugins do Decky faz: nenhum processo é morto à força e o Decky não
precisa ser reiniciado. Salva em disco os plugins desligados para restaurar mesmo
após crash ou queda de energia.
"""

import asyncio
import base64
import fcntl
import json
import os
import struct
import sys
import time
import urllib.parse
from pathlib import Path

DECKY_URL = os.environ.get("STEAM_LITE_DECKY_URL", "http://127.0.0.1:1337")
XDG_DATA = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
XDG_CONFIG = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
SHARE_DIR = XDG_DATA / "steam-lite"
CONFIG_DIR = XDG_CONFIG / "steam-lite"
STATE_FILE = SHARE_DIR / "plugins-disabled.json"
SETTINGS_FILE = CONFIG_DIR / "settings.json"
LOCK_FILE = SHARE_DIR / "decky.lock"

# Tipos de mensagem do WebSocket do Decky Loader (wsrouter.py)
CALL, REPLY, DISCARD, RECEIVED, ERROR = 0, 1, 2, 3, -1
EVENT = 5


def log(msg: str) -> None:
    print(f"[steam-lite-decky] {msg}", flush=True)


def load_keep_plugins() -> set:
    keep = set()
    try:
        if SETTINGS_FILE.is_file():
            data = json.loads(SETTINGS_FILE.read_text(encoding="utf-8"))
            for name in data.get("keep_plugins", []):
                if isinstance(name, str) and name.strip():
                    keep.add(name.strip())
    except Exception:
        pass
    return keep


def read_disabled_state() -> list:
    try:
        data = json.loads(STATE_FILE.read_text(encoding="utf-8"))
        return [n for n in data if isinstance(n, str)]
    except Exception:
        return []


def write_disabled_state(names: list) -> None:
    if not names:
        try:
            STATE_FILE.unlink()
        except OSError:
            pass
        return
    SHARE_DIR.mkdir(parents=True, exist_ok=True)
    tmp = STATE_FILE.with_suffix(".tmp")
    tmp.write_text(json.dumps(names, ensure_ascii=False), encoding="utf-8")
    tmp.replace(STATE_FILE)


def first_line(head: bytes) -> str:
    return head.split(b"\r\n", 1)[0].decode(errors="replace")


class WebSocket:
    """Cliente WebSocket RFC 6455 mínimo usando apenas stdlib asyncio."""

    def __init__(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
        self.reader = reader
        self.writer = writer

    @classmethod
    async def connect(cls, host: str, port: int, path: str) -> "WebSocket":
        reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), 3)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        writer.write(req.encode())
        await writer.drain()
        head = await asyncio.wait_for(reader.readuntil(b"\r\n\r\n"), 5)
        if not head.startswith(b"HTTP/1.1 101"):
            writer.close()
            raise ConnectionError("WebSocket recusado: " + first_line(head))
        return cls(reader, writer)

    async def _send(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        n = len(payload)
        head = bytes([0x80 | opcode])
        if n < 126:
            head += bytes([0x80 | n])
        elif n < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", n)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.writer.write(head + mask + masked)
        await self.writer.drain()

    async def send_json(self, data: dict) -> None:
        await self._send(0x1, json.dumps(data).encode("utf-8"))

    async def receive_json(self):
        message = b""
        while True:
            b0, b1 = await self.reader.readexactly(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", await self.reader.readexactly(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", await self.reader.readexactly(8))[0]
            mask = await self.reader.readexactly(4) if (b1 & 0x80) else None
            payload = await self.reader.readexactly(n)
            if mask:
                payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
            opcode = b0 & 0x0F
            if opcode == 0x8:
                raise ConnectionError("Decky encerrou a conexão")
            if opcode == 0x9:
                await self._send(0xA, payload)
                continue
            if opcode in (0x0, 0x1, 0x2):
                message += payload
                if b0 & 0x80:
                    if opcode == 0x2:
                        message = b""
                        continue
                    return json.loads(message)

    async def close(self) -> None:
        try:
            await self._send(0x8, b"")
        except OSError:
            pass
        self.writer.close()


async def http_get(host: str, port: int, path: str) -> str:
    reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), 3)
    try:
        req = f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nConnection: close\r\n\r\n"
        writer.write(req.encode())
        await writer.drain()
        data = await asyncio.wait_for(reader.read(), 5)
    finally:
        writer.close()
    head, _, body = data.partition(b"\r\n\r\n")
    if not (head.startswith(b"HTTP/1.1 200") or head.startswith(b"HTTP/1.0 200")):
        raise ConnectionError(f"{path}: {first_line(head)}")
    if b"transfer-encoding: chunked" in head.lower():
        size_line, _, rest = body.partition(b"\r\n")
        body = rest[: int(size_line, 16)]
    return body.decode("utf-8", errors="replace")


class DeckyClient:
    async def __aenter__(self):
        parsed = urllib.parse.urlsplit(DECKY_URL)
        host, port = parsed.hostname or "127.0.0.1", parsed.port or 1337
        last_err = None
        for _ in range(8):
            try:
                token = (await http_get(host, port, "/auth/token")).strip()
                qs = urllib.parse.urlencode({"auth": token})
                self.ws = await WebSocket.connect(host, port, f"/ws?{qs}")
                self.next_id = time.time_ns() // 1000
                return self
            except (OSError, asyncio.TimeoutError, asyncio.IncompleteReadError, ConnectionError) as exc:
                last_err = exc
                await asyncio.sleep(0.75)
        raise ConnectionError(f"Decky inacessível ({last_err})")

    async def __aexit__(self, *exc):
        await self.ws.close()

    async def call(self, route: str, *args, timeout: float = 25.0):
        res = (await self.call_each(route, [args], timeout=timeout))[0]
        if isinstance(res, Exception):
            raise res
        return res

    async def call_each(self, route: str, calls: list, timeout: float = 25.0, done=None) -> list:
        waiting = {}
        results = [None] * len(calls)

        def finish(idx, val):
            results[idx] = val
            if done is not None:
                done(idx, val)

        for idx, args in enumerate(calls):
            self.next_id += 1
            waiting[self.next_id] = idx
            await self.ws.send_json({"type": CALL, "id": self.next_id, "route": route, "args": list(args)})

        async def pump():
            while waiting:
                data = await self.ws.receive_json()
                if not isinstance(data, dict) or data.get("type") == EVENT:
                    continue
                msg_id = data.get("id")
                if msg_id not in waiting or data.get("type") not in (REPLY, DISCARD, ERROR):
                    continue
                idx = waiting.pop(msg_id)
                if data["type"] == ERROR:
                    err = data.get("error")
                    msg = err.get("message") if isinstance(err, dict) else str(err)
                    finish(idx, RuntimeError(msg or "Decky error"))
                else:
                    finish(idx, data.get("result"))
                await self.ws.send_json({"type": RECEIVED, "id": msg_id})

        try:
            await asyncio.wait_for(pump(), timeout)
        except (asyncio.TimeoutError, asyncio.IncompleteReadError, OSError) as exc:
            for idx in waiting.values():
                finish(idx, ConnectionError(str(exc) or "Timeout aguardando Decky"))
        return results


async def get_off_plugins(decky: DeckyClient, plugins: list) -> set:
    off = {p["name"] for p in plugins if p.get("disabled")}
    saved_off = await decky.call("utilities/settings/get", "disabled_plugins", [])
    if isinstance(saved_off, list):
        off.update(saved_off)
    return off


async def sync_disabled_flags(decky: DeckyClient) -> None:
    """Garante que plugins originalmente desligados continuem aparecendo desligados na UI da Steam."""
    off = await decky.call("utilities/settings/get", "disabled_plugins", [])
    if not isinstance(off, list):
        return
    off_set = set(off)
    plugins = await decky.call("loader/get_plugins")
    for p in plugins:
        if p["name"] in off_set and not p.get("disabled"):
            try:
                await decky.call("loader/reload_plugin", p["name"])
            except Exception:
                pass


def fallback_restore_loader_json(names: list) -> bool:
    """Se o Decky Loader estiver parado/inacessível, remove os plugins desligados por nós
    diretamente do ~/homebrew/settings/loader.json para que voltem ativos no próximo start."""
    loader_path = Path.home() / "homebrew/settings/loader.json"
    if not loader_path.is_file():
        return False
    try:
        data = json.loads(loader_path.read_text(encoding="utf-8"))
        cur = data.get("disabled_plugins", [])
        if not isinstance(cur, list):
            return False
        drop = set(names)
        updated = [p for p in cur if p not in drop]
        if updated != cur:
            data["disabled_plugins"] = updated
            tmp = loader_path.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(data, indent=4, ensure_ascii=False) + "\n", encoding="utf-8")
            tmp.replace(loader_path)
        write_disabled_state([])
        log("Decky offline: disabled_plugins restaurado diretamente em loader.json")
        return True
    except Exception as exc:
        log(f"falha no fallback loader.json: {exc}")
        return False


async def cmd_enable() -> None:
    state = read_disabled_state()
    if not state:
        return
    try:
        async with DeckyClient() as decky:
            targets = list(state)

            def on_done(idx, res):
                name = targets[idx]
                if isinstance(res, Exception):
                    log(f"{name}: não pôde ser reativado ({res})")
                else:
                    log(f"{name}: reativado")

            results = await decky.call_each("utilities/enable_plugin", [(n,) for n in targets], done=on_done)
            remaining = [
                targets[i]
                for i, res in enumerate(results)
                if isinstance(res, ConnectionError)
            ]
            if remaining:
                fallback_restore_loader_json(remaining)
            else:
                write_disabled_state([])
            await sync_disabled_flags(decky)
    except Exception as exc:
        log(f"erro ao conectar no Decky para enable ({exc}); tentando fallback em loader.json...")
        fallback_restore_loader_json(state)


async def cmd_disable(extra_keep: list | None = None) -> None:
    keep = load_keep_plugins()
    if extra_keep:
        for name in extra_keep:
            if name and name.strip():
                keep.add(name.strip())
    if "*" in keep:
        log("keep_plugins contém '*': mantendo todos os plugins ligados")
        return
    # Restaura qualquer estado residual de uma sessão interrompida antes de tirar novo snapshot
    await cmd_enable()
    async with DeckyClient() as decky:
        plugins = await decky.call("loader/get_plugins")
        off = await get_off_plugins(decky, plugins)
        targets = [p["name"] for p in plugins if p["name"] not in off and p["name"] not in keep]
        if not targets:
            log("nenhum plugin ativo para desativar")
            return
        write_disabled_state(targets)

        def on_done(idx, res):
            if isinstance(res, Exception):
                log(f"{targets[idx]}: falha ao desativar ({res})")
            else:
                log(f"{targets[idx]}: desativado")

        await decky.call_each("utilities/disable_plugin", [(n,) for n in targets], done=on_done)


async def cmd_status() -> None:
    async with DeckyClient() as decky:
        plugins = await decky.call("loader/get_plugins")
        off = await get_off_plugins(decky, plugins)
        active = [p["name"] for p in plugins if p["name"] not in off]
        print(json.dumps({
            "ok": True,
            "active_plugins": active,
            "disabled_by_us": read_disabled_state(),
        }, ensure_ascii=False))


def main() -> int:
    cmd = sys.argv[1] if len(sys.argv) > 1 else ""
    extra_keep = []
    i = 2
    while i < len(sys.argv):
        if sys.argv[i] == "--keep" and i + 1 < len(sys.argv):
            extra_keep.append(sys.argv[i + 1])
            i += 2
        else:
            i += 1

    if cmd == "disable":
        coro_fn = lambda: cmd_disable(extra_keep)
    elif cmd == "enable":
        coro_fn = cmd_enable
    elif cmd == "status":
        coro_fn = cmd_status
    else:
        print("Uso: steam-lite-decky.py disable [--keep <nome>] | enable | status", file=sys.stderr)
        return 1

    SHARE_DIR.mkdir(parents=True, exist_ok=True)
    with open(LOCK_FILE, "w", encoding="utf-8") as lf:
        fcntl.flock(lf, fcntl.LOCK_EX)
        try:
            asyncio.run(coro_fn())
            return 0
        except Exception as exc:
            log(f"erro em '{cmd}': {exc}")
            # Nunca falhar o lançamento de um jogo por causa do controle de plugins
            return 0 if cmd != "status" else 1


if __name__ == "__main__":
    sys.exit(main())
