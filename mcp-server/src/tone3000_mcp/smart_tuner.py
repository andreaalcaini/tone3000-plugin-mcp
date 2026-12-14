"""Smart tuner tools: tuning drift while playing, and string-change advice.

The plugin listens in the background (plugin/include/SmartTuner.h): it flags
strings or the whole guitar drifting out of tune, shows a toast in the
plugin window, and counts played hours since the last string change. These
tools read and configure it through the bridge's /smart-tuner endpoints.
"""

from __future__ import annotations

from typing import Any

from .bridge import BridgeClient, BridgeError

TUNINGS = ("standard", "eb", "d", "drop-d", "drop-c", "open-g", "open-d", "dadgad", "7-standard")


def _fail(e: Exception) -> dict:
    return {"ok": False, "error": str(e)}


def summarize(status: dict) -> dict:
    """Trim the plugin's payload to what answers "am I in tune / should I
    change strings"."""
    drift = status.get("drift", {})
    strings = status.get("strings", {})
    out_of_tune = [
        {"string": s.get("string"), "name": s.get("name"), "cents": s.get("cents")}
        for s in drift.get("strings", [])
        if s.get("out_of_tune")
    ]
    measured = [
        {"string": s.get("string"), "name": s.get("name"), "cents": s.get("cents"), "notes": s.get("samples")}
        for s in drift.get("strings", [])
        if s.get("samples")
    ]
    return {
        "ok": True,
        "listening": status.get("listening"),
        "paused_reason": status.get("paused_reason") or None,
        "tuning": {
            "verdict": drift.get("verdict"),
            "overall_cents": drift.get("overall_cents"),
            "notes_analyzed": drift.get("notes_analyzed"),
            "out_of_tune": out_of_tune,
            "per_string": measured,
            "caveat": drift.get("note"),
        },
        "strings": {
            "status": strings.get("status"),
            "reasons": strings.get("reasons"),
            "played_hours": strings.get("played_hours"),
            "days_since_change": strings.get("days_since_change"),
            "hours_left": strings.get("hours_left"),
            "changed_at": strings.get("changed_at") or None,
            "drift_alerts": strings.get("drift_alerts"),
            "past_sets": strings.get("history"),
        },
        "recent_alerts": status.get("recent_alerts", []),
        "settings": status.get("settings"),
    }


def register(mcp: Any, bridge: BridgeClient) -> None:
    @mcp.tool()
    async def get_tuning_status(port: int | None = None, raw: bool = False) -> dict:
        """Smart tuner: is the guitar drifting out of tune while playing, and
        is it time to change strings?

        tuning.verdict: in_tune, out_of_tune or not_enough_notes (it needs a
        few clean sustained notes; bends, vibrato and short notes are ignored).
        overall_cents: median deviation of recent notes (negative = flat).
        out_of_tune / per_string: estimates from notes on each open string's
        pitch (string 1 = thinnest). strings.status: unknown (no change logged),
        new (still stretching), good, change_soon, change_now, with reasons.
        Opening the plugin's tuner screen and closing it resets the drift data.
        """
        try:
            status = await bridge.call("GET", "/smart-tuner", port=port)
        except BridgeError as e:
            return _fail(e)
        return status if raw else summarize(status)

    @mcp.tool()
    async def configure_smart_tuner(
        enabled: bool | None = None,
        threshold_cents: float | None = None,
        reference_hz: float | None = None,
        tuning: str | list[str] | None = None,
        change_after_hours: float | None = None,
        change_after_days: float | None = None,
        guitar: str | None = None,
        port: int | None = None,
    ) -> dict:
        """Configure the smart tuner (settings are shared by every plugin instance).

        threshold_cents: alert when off by at least this much (3..50, default 10).
        reference_hz: A4 reference (400..480, default 440).
        tuning: a preset (standard, eb, d, drop-d, drop-c, open-g, open-d,
        dadgad, 7-standard) or open-string notes lowest first, e.g.
        ["D2","A2","D3","G3","B3","E4"].
        change_after_hours / change_after_days: when strings count as worn
        (defaults 100 h of playing / 90 days).
        guitar: a name for the guitar these stats belong to.
        """
        body: dict[str, Any] = {}
        for key, value in (
            ("enabled", enabled),
            ("threshold_cents", threshold_cents),
            ("reference_hz", reference_hz),
            ("tuning", tuning),
            ("change_after_hours", change_after_hours),
            ("change_after_days", change_after_days),
            ("guitar", guitar),
        ):
            if value is not None:
                body[key] = value
        if isinstance(tuning, str) and tuning.strip().lower() not in TUNINGS:
            return _fail(ValueError(f"unknown tuning {tuning!r}; use one of {list(TUNINGS)} or a list of notes"))
        if not body:
            return _fail(ValueError("nothing to change"))
        try:
            status = await bridge.call("POST", "/smart-tuner", body, port=port)
        except BridgeError as e:
            return _fail(e)
        return {**summarize(status), "applied": status.get("applied", [])}

    @mcp.tool()
    async def log_string_change(date: str | None = None, note: str | None = None, port: int | None = None) -> dict:
        """Record that new strings went on (today, or `date` as YYYY-MM-DD).
        Resets played hours and drift stats; the old set goes to the history.
        `note`: e.g. the string brand and gauge."""
        body: dict[str, Any] = {}
        if date:
            body["date"] = date
        if note:
            body["note"] = note
        try:
            status = await bridge.call("POST", "/smart-tuner/strings-changed", body, port=port)
        except BridgeError as e:
            return _fail(e)
        return summarize(status)

    @mcp.tool()
    async def mark_in_tune(port: int | None = None) -> dict:
        """Tell the smart tuner the guitar was just tuned (e.g. with a pedal
        tuner): it forgets the earlier drift readings and starts over."""
        try:
            status = await bridge.call("POST", "/smart-tuner/reset", {}, port=port)
        except BridgeError as e:
            return _fail(e)
        return summarize(status)
