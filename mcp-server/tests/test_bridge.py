"""BridgeClient against a fake plugin bridge speaking the same protocol."""

import json
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer

import pytest

from tone3000_mcp import bridge as bridge_mod
from tone3000_mcp.bridge import BridgeClient, BridgeError

TOKEN = "secret-token"


class FakePlugin(BaseHTTPRequestHandler):
    calls: list = []

    def log_message(self, *args):
        pass

    def _reply(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _auth(self):
        if self.headers.get("Origin"):
            self._reply(403, {"ok": False, "error": "browser"})
            return False
        if self.headers.get("Authorization") != f"Bearer {TOKEN}":
            self._reply(401, {"ok": False, "error": "bad or missing token"})
            return False
        return True

    def do_GET(self):
        if not self._auth():
            return
        if self.path == "/status":
            self._reply(200, {"ok": True, "instance": {"port": self.server.server_port}, "chain": {"chain": []}, "params": []})
        else:
            self._reply(404, {"ok": False, "error": "unknown"})

    def do_POST(self):
        if not self._auth():
            return
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        FakePlugin.calls.append((self.path, body))
        if self.path == "/load-tone":
            self._reply(200, {"ok": True, "block_id": "new-block"})
        elif self.path == "/night-mode":
            self._reply(200, {"ok": True, "night": {"enabled": body.get("enabled"), "ceiling_db": body.get("ceiling_db", -18.0)}})
        else:
            self._reply(400, {"ok": False, "error": "nope"})


@pytest.fixture
def plugin(tmp_path, monkeypatch):
    monkeypatch.setenv("T3K_APP_DATA", str(tmp_path))
    server = HTTPServer(("127.0.0.1", 0), FakePlugin)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    d = tmp_path / "mcp-bridge"
    d.mkdir()
    port = server.server_port
    (d / f"{port}.json").write_text(json.dumps({"port": port, "token": TOKEN, "started": "2026-01-01T00:00:00Z"}))
    # A stale instance that no longer answers.
    (d / "1.json").write_text(json.dumps({"port": 1, "token": "x", "started": "2025-01-01T00:00:00Z"}))
    yield port, d
    server.shutdown()


async def test_discovery_drops_stale_and_calls(plugin):
    port, d = plugin
    client = BridgeClient(timeout=2)
    live = await client.live_instances()
    assert [i.port for i, _ in live] == [port]
    assert not (d / "1.json").exists()

    out = await client.call("POST", "/load-tone", {"tone": {"id": 1, "models": [{}]}})
    assert out["block_id"] == "new-block"
    assert FakePlugin.calls[-1][0] == "/load-tone"


async def test_errors_surface(plugin):
    client = BridgeClient(timeout=2)
    with pytest.raises(BridgeError, match="nope"):
        await client.call("POST", "/undo", {})
    with pytest.raises(BridgeError, match="No TONE3000 instance on port"):
        await client.call("GET", "/status", port=2)


async def test_no_instances(tmp_path, monkeypatch):
    monkeypatch.setenv("T3K_APP_DATA", str(tmp_path))
    with pytest.raises(BridgeError, match="No running TONE3000 plugin"):
        await BridgeClient().call("GET", "/status")


async def test_busy_instance_keeps_its_file(plugin, monkeypatch):
    port, d = plugin
    client = BridgeClient(timeout=2)

    async def busy(*args, **kwargs):
        raise BridgeError("did not answer")

    monkeypatch.setattr(client, "_raw_request", busy)
    assert await client.live_instances() == []
    assert (d / f"{port}.json").exists()


async def test_night_mode_tool(plugin, monkeypatch):
    from tone3000_mcp import server

    monkeypatch.setattr(server, "bridge", BridgeClient(timeout=2))
    out = await server.night_mode(enabled=True, ceiling_db=-24)
    assert out["ok"] is True
    assert FakePlugin.calls[-1] == ("/night-mode", {"enabled": True, "ceiling_db": -24})
    assert out["night_mode"]["ceiling_db"] == -24
    # The fake rig is empty: nothing to put a cab behind.
    assert out["has_cab"] is True and "advice" not in out


def test_default_port_from_environment(monkeypatch):
    monkeypatch.setenv("T3K_BRIDGE_PORT", "43002")
    assert bridge_mod.default_port() == 43002
    for bad in ("", "abc", "0", "-1"):
        monkeypatch.setenv("T3K_BRIDGE_PORT", bad)
        assert bridge_mod.default_port() is None
    monkeypatch.delenv("T3K_BRIDGE_PORT")
    assert bridge_mod.default_port() is None
