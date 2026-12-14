"""Client for the plugin's local control bridge (plugin/include/McpBridge.h).

Each running plugin instance (Standalone, or VST3/CLAP/AU inside a DAW)
listens on 127.0.0.1 and writes a discovery file
``<app-data>/mcp-bridge/<port>.json`` holding its port and a per-instance
token. This module finds those files, drops the stale ones (instances that
crashed), and talks to the live ones.
"""

from __future__ import annotations

import json
import os
import platform
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import httpx


class BridgeError(RuntimeError):
    pass


class _Unreachable(BridgeError):
    """Connection refused: no instance listens on that port any more."""


def app_data_root() -> Path:
    """The plugin's app-data root (mirrors plugin/src/AppData.cpp)."""
    override = os.environ.get("T3K_APP_DATA")
    if override:
        return Path(override)
    system = platform.system()
    if system == "Windows":
        return Path(os.environ.get("APPDATA", Path.home() / "AppData" / "Roaming")) / "TONE3000"
    if system == "Darwin":
        return Path.home() / "Library" / "Application Support" / "TONE3000"
    return Path(os.environ.get("XDG_CONFIG_HOME", Path.home() / ".config")) / "TONE3000"


def discovery_dir() -> Path:
    return app_data_root() / "mcp-bridge"


@dataclass
class Instance:
    port: int
    token: str
    pid: int | None = None
    wrapper: str = ""
    host: str = ""
    started: str = ""

    @property
    def label(self) -> str:
        where = self.host if self.host and self.host != "Unknown" else self.wrapper
        return f"{where or 'TONE3000'} (port {self.port})"


def read_instances() -> list[Instance]:
    out: list[Instance] = []
    d = discovery_dir()
    if not d.is_dir():
        return out
    for f in sorted(d.glob("*.json")):
        try:
            info = json.loads(f.read_text(encoding="utf-8"))
            out.append(
                Instance(
                    port=int(info["port"]),
                    token=str(info["token"]),
                    pid=info.get("pid"),
                    wrapper=info.get("wrapper", ""),
                    host=info.get("host", ""),
                    started=info.get("started", ""),
                )
            )
        except (OSError, ValueError, KeyError):
            continue
    return out


class BridgeClient:
    def __init__(self, timeout: float = 25.0):
        self.timeout = timeout

    async def _request(self, inst: Instance, method: str, path: str, body: dict | None = None) -> dict:
        try:
            return await self._raw_request(inst, method, path, body)
        except _Unreachable as e:
            raise BridgeError(str(e)) from e

    async def _raw_request(self, inst: Instance, method: str, path: str, body: dict | None = None) -> dict:
        url = f"http://127.0.0.1:{inst.port}{path}"
        headers = {"Authorization": f"Bearer {inst.token}"}
        # Never route loopback traffic through a corporate/system proxy.
        async with httpx.AsyncClient(timeout=self.timeout, trust_env=False) as client:
            try:
                r = await client.request(method, url, headers=headers, json=body)
            except httpx.ConnectError as e:
                # Nothing listens there any more: the instance is gone.
                raise _Unreachable(f"plugin at port {inst.port} is not reachable: {e}") from e
            except httpx.TransportError as e:
                # A timeout or a dropped connection: the plugin may just be
                # busy (starting up, loading a preset). Not proof it is gone.
                raise BridgeError(f"plugin at port {inst.port} did not answer: {e}") from e
        try:
            payload = r.json()
        except ValueError:
            raise BridgeError(f"plugin answered HTTP {r.status_code} with non-JSON body")
        if r.status_code >= 400 or payload.get("ok") is False:
            raise BridgeError(payload.get("error") or f"plugin answered HTTP {r.status_code}")
        return payload

    async def live_instances(self) -> list[tuple[Instance, dict]]:
        """Every reachable instance with its /status payload. Discovery files
        of instances that no longer answer are removed."""
        live: list[tuple[Instance, dict]] = []
        for inst in read_instances():
            try:
                live.append((inst, await self._raw_request(inst, "GET", "/status")))
            except _Unreachable:
                # Only a refused connection proves the instance is gone; a
                # busy or still-starting plugin keeps its file (the plugin
                # also rewrites a missing file on its own).
                stale = discovery_dir() / f"{inst.port}.json"
                try:
                    stale.unlink()
                except OSError:
                    pass
            except BridgeError:
                continue
        return live

    async def resolve(self, port: int | None = None) -> Instance:
        if port is None:
            port = default_port()
        instances = await self.live_instances()
        if not instances:
            raise BridgeError(
                "No running TONE3000 plugin found. Open the TONE3000 Standalone app or load the "
                "plugin in your DAW (a build with the MCP bridge), then retry."
            )
        if port is not None:
            for inst, _ in instances:
                if inst.port == port:
                    return inst
            raise BridgeError(f"No TONE3000 instance on port {port}. Live: {[i.port for i, _ in instances]}")
        if len(instances) > 1:
            # Most recently started wins; callers can pin one with `port`.
            instances.sort(key=lambda pair: pair[0].started, reverse=True)
        return instances[0][0]

    async def call(self, method: str, path: str, body: dict | None = None, port: int | None = None) -> dict:
        inst = await self.resolve(port)
        return await self._request(inst, method, path, body)


def default_port() -> int | None:
    """The instance to drive when a tool names none: ``T3K_BRIDGE_PORT``.

    The plugin's in-app Assistant sets it, so the chat in one plugin window
    changes that instance and not the most recently started one.
    """
    raw = os.environ.get("T3K_BRIDGE_PORT", "").strip()
    return int(raw) if raw.isdigit() and int(raw) > 0 else None


def debug(msg: str) -> None:
    # stdout carries the MCP stdio protocol; logs go to stderr.
    print(f"[tone3000-mcp] {msg}", file=sys.stderr)


def dumps(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False, indent=2)
