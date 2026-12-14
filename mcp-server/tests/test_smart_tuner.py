"""Smart tuner tools against a stubbed bridge."""

from tone3000_mcp import server, smart_tuner

STATUS = {
    "ok": True,
    "listening": True,
    "paused_reason": "",
    "settings": {"threshold_cents": 10, "tuning": ["E2", "A2", "D3", "G3", "B3", "E4"]},
    "drift": {
        "verdict": "out_of_tune",
        "overall_cents": -1.5,
        "notes_analyzed": 18,
        "strings": [
            {"string": 6, "name": "low E", "note": "E2", "cents": 0.4, "samples": 3, "out_of_tune": False},
            {"string": 2, "name": "B", "note": "B3", "cents": -14.2, "samples": 3, "out_of_tune": True},
            {"string": 1, "name": "high E", "note": "E4", "cents": None, "samples": 0, "out_of_tune": False},
        ],
        "note": "estimate",
    },
    "strings": {"status": "good", "reasons": ["30 h played"], "played_hours": 30.2, "history": []},
    "recent_alerts": [{"kind": "drift", "message": "B string 14 cents flat: time to retune"}],
}


async def test_tools_registered():
    names = {t.name for t in await server.mcp.list_tools()}
    assert {"get_tuning_status", "configure_smart_tuner", "log_string_change", "mark_in_tune"} <= names


def test_summarize_lists_out_of_tune_strings():
    out = smart_tuner.summarize(STATUS)
    assert out["tuning"]["out_of_tune"] == [{"string": 2, "name": "B", "cents": -14.2}]
    assert [s["name"] for s in out["tuning"]["per_string"]] == ["low E", "B"]
    assert out["strings"]["status"] == "good"
    assert out["paused_reason"] is None


async def test_configure_sends_only_given_fields(monkeypatch):
    calls = []

    async def fake_call(method, path, body=None, port=None):
        calls.append((method, path, body))
        return {**STATUS, "applied": list(body)}

    monkeypatch.setattr(server.bridge, "call", fake_call)
    tools = {t.name: t for t in await server.mcp.list_tools()}
    assert "configure_smart_tuner" in tools
    out = await server.mcp.call_tool("configure_smart_tuner", {"tuning": "drop-d", "threshold_cents": 8})
    assert calls == [("POST", "/smart-tuner", {"threshold_cents": 8, "tuning": "drop-d"})]
    assert out is not None

    calls.clear()
    await server.mcp.call_tool("configure_smart_tuner", {"tuning": "banjo"})
    assert calls == []
