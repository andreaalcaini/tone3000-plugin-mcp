"""Practice diary: how long you play, with which tones, your notes, and a
tone of the day.

The plugin (plugin/include/PracticeLog.h) appends one JSON line per minute of
playing to ``<app-data>/practice/<YYYY-MM>.jsonl``:

    {"v": 1, "start": "...+01:00", "end": "...+01:00", "played_s": 41.5,
     "pid": 1234, "wrapper": "Standalone", "host": "...",
     "rig": [{"tone_id": 123, "title": "...", "gear": "amp", "format": "nam", "model": "Crunch"}]}

This module only reads those files. It writes two files of its own next to
them: ``notes.jsonl`` (diary notes) and ``suggestions.json`` (the tone of the
day, so the same tone comes back all day long).
"""

from __future__ import annotations

import json
from collections import defaultdict
from dataclasses import dataclass, field
from datetime import date, datetime, timedelta
from pathlib import Path
from typing import Any, Iterable

from .bridge import app_data_root

# A new session starts after this much silence.
SESSION_GAP = timedelta(minutes=15)
# A day counts toward the streak from this much playing.
STREAK_MIN_MINUTES = 5.0

PERIODS = {"today": 1, "week": 7, "month": 30, "year": 365}

# The gear types worth suggesting, in the order the daily rotation walks them.
SUGGESTION_GEARS = ("amp-cab", "pedal", "amp", "cab", "amp-cab", "pedal", "space")


def practice_dir() -> Path:
    return app_data_root() / "practice"


def _now() -> datetime:
    return datetime.now().astimezone()


def _parse_time(s: str) -> datetime | None:
    try:
        t = datetime.fromisoformat(s.replace("Z", "+00:00"))
    except (TypeError, ValueError):
        return None
    return t if t.tzinfo else t.astimezone()


@dataclass
class Record:
    start: datetime
    end: datetime
    played_s: float
    pid: Any = None
    rig: list[dict] = field(default_factory=list)

    @property
    def day(self) -> date:
        # The plugin writes local time with its offset: the day is the one
        # the player lived, wherever this server runs.
        return self.end.date()


def parse_line(line: str) -> Record | None:
    try:
        d = json.loads(line)
    except ValueError:
        return None
    if not isinstance(d, dict):
        return None
    start, end = _parse_time(d.get("start", "")), _parse_time(d.get("end", ""))
    try:
        played = float(d.get("played_s", 0))
    except (TypeError, ValueError):
        return None
    if end is None or played <= 0:
        return None
    rig = [r for r in d.get("rig") or [] if isinstance(r, dict)]
    return Record(start=start or end - timedelta(seconds=played), end=end, played_s=played, pid=d.get("pid"), rig=rig)


def load_records(since: date | None = None, folder: Path | None = None) -> list[Record]:
    """All records ending on or after `since`, oldest first, with instances
    that ran side by side (the same guitar into two DAW tracks) counted once."""
    folder = folder or practice_dir()
    if not folder.is_dir():
        return []
    out: list[Record] = []
    for f in sorted(folder.glob("*.jsonl")):
        if f.name == "notes.jsonl":
            continue
        # <YYYY-MM>.jsonl: skip months that end before `since`.
        if since is not None and len(f.stem) == 7 and f.stem < since.strftime("%Y-%m"):
            continue
        try:
            text = f.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for line in text.splitlines():
            r = parse_line(line) if line.strip() else None
            if r is not None and (since is None or r.day >= since):
                out.append(r)
    out.sort(key=lambda r: r.end)
    return dedupe_instances(out)


def dedupe_instances(records: list[Record]) -> list[Record]:
    """Within one minute, keep only the instance that heard the most playing."""
    buckets: dict[datetime, dict[Any, list[Record]]] = defaultdict(lambda: defaultdict(list))
    for r in records:
        buckets[r.end.replace(second=0, microsecond=0)][r.pid].append(r)
    out: list[Record] = []
    for by_pid in buckets.values():
        best = max(by_pid.values(), key=lambda rs: sum(r.played_s for r in rs))
        out.extend(best)
    out.sort(key=lambda r: r.end)
    return out


def _tone_key(t: dict) -> str:
    if t.get("tone_id") is not None:
        return f"id:{t['tone_id']}"
    return f"local:{t.get('title')}"


def sessions(records: list[Record]) -> list[dict]:
    out: list[dict] = []
    for r in records:
        if out and r.start - out[-1]["_end"] <= SESSION_GAP:
            s = out[-1]
            s["_end"] = max(s["_end"], r.end)
            s["played_s"] += r.played_s
        else:
            out.append({"_start": r.end - timedelta(seconds=r.played_s), "_end": r.end, "played_s": r.played_s})
    return [
        {
            "start": s["_start"].isoformat(timespec="minutes"),
            "end": s["_end"].isoformat(timespec="minutes"),
            "minutes": round(s["played_s"] / 60, 1),
        }
        for s in out
    ]


def minutes_by_day(records: Iterable[Record]) -> dict[date, float]:
    days: dict[date, float] = defaultdict(float)
    for r in records:
        days[r.day] += r.played_s / 60
    return days


def streaks(days: dict[date, float], today: date) -> dict:
    played = {d for d, m in days.items() if m >= STREAK_MIN_MINUTES}
    # The current streak survives a today without practice yet.
    cursor = today if today in played else today - timedelta(days=1)
    current = 0
    while cursor in played:
        current += 1
        cursor -= timedelta(days=1)
    best = run = 0
    prev: date | None = None
    for d in sorted(played):
        run = run + 1 if prev is not None and d - prev == timedelta(days=1) else 1
        best = max(best, run)
        prev = d
    return {"current_days": current, "best_days": best, "played_today": today in played}


def top_tones(records: Iterable[Record], limit: int = 10) -> list[dict]:
    """Time per tone. A rig of amp + cab credits both."""
    seconds: dict[str, float] = defaultdict(float)
    info: dict[str, dict] = {}
    models: dict[str, dict[str, float]] = defaultdict(lambda: defaultdict(float))
    for r in records:
        for t in r.rig:
            k = _tone_key(t)
            seconds[k] += r.played_s
            info[k] = t
            if t.get("model"):
                models[k][t["model"]] += r.played_s
    out = []
    for k in sorted(seconds, key=seconds.get, reverse=True)[:limit]:
        t = info[k]
        entry = {
            "tone_id": t.get("tone_id"),
            "title": t.get("title"),
            "gear": t.get("gear"),
            "format": t.get("format"),
            "local_file": t.get("local") or None,
            "minutes": round(seconds[k] / 60, 1),
            "models": [m for m, _ in sorted(models[k].items(), key=lambda kv: kv[1], reverse=True)] or None,
        }
        out.append({key: v for key, v in entry.items() if v is not None})
    return out


def minutes_by_gear(records: Iterable[Record]) -> dict[str, float]:
    gear: dict[str, float] = defaultdict(float)
    for r in records:
        for g in {t.get("gear") or ("local" if t.get("local") else "unknown") for t in r.rig} or {"empty rig"}:
            gear[g] += r.played_s / 60
    return {g: round(m, 1) for g, m in sorted(gear.items(), key=lambda kv: kv[1], reverse=True)}


def played_tone_ids(records: Iterable[Record]) -> set[int]:
    return {int(t["tone_id"]) for r in records for t in r.rig if isinstance(t.get("tone_id"), (int, float))}


# ---------------------------------------------------------------------------
# Notes
# ---------------------------------------------------------------------------


def add_note(text: str, tone_id: int | None = None, folder: Path | None = None, now: datetime | None = None) -> dict:
    folder = folder or practice_dir()
    folder.mkdir(parents=True, exist_ok=True)
    note: dict[str, Any] = {"time": (now or _now()).isoformat(timespec="seconds"), "text": text.strip()}
    if tone_id is not None:
        note["tone_id"] = tone_id
    with (folder / "notes.jsonl").open("a", encoding="utf-8") as f:
        f.write(json.dumps(note, ensure_ascii=False) + "\n")
    return note


def load_notes(since: date | None = None, folder: Path | None = None) -> list[dict]:
    f = (folder or practice_dir()) / "notes.jsonl"
    if not f.is_file():
        return []
    out = []
    for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
        try:
            n = json.loads(line)
        except ValueError:
            continue
        t = _parse_time(n.get("time", "")) if isinstance(n, dict) else None
        if t is not None and (since is None or t.date() >= since):
            out.append(n)
    return out


# ---------------------------------------------------------------------------
# Stats
# ---------------------------------------------------------------------------


def summarize(period: str = "week", folder: Path | None = None, today: date | None = None) -> dict:
    today = today or _now().date()
    first = None if period == "all" else today - timedelta(days=PERIODS[period] - 1)
    every = load_records(None, folder)
    records = [r for r in every if first is None or r.day >= first]
    days = minutes_by_day(records)
    sess = sessions(records)
    total = sum(days.values())
    active = sum(1 for m in days.values() if m >= 1)
    out: dict[str, Any] = {
        "period": period,
        "from": (first or (records[0].day if records else today)).isoformat(),
        "to": today.isoformat(),
        "total_minutes": round(total, 1),
        "days_played": active,
        "average_minutes_per_played_day": round(total / active, 1) if active else 0,
        "sessions": len(sess),
        "longest_session_minutes": max((s["minutes"] for s in sess), default=0),
        "streak": streaks(minutes_by_day(every), today),
        "by_gear_minutes": minutes_by_gear(records),
        "top_tones": top_tones(records),
        "notes": load_notes(first, folder),
    }
    if period != "today" and period != "all" and PERIODS[period] <= 31:
        out["by_day"] = [
            {"date": (first + timedelta(days=i)).isoformat(), "minutes": round(days.get(first + timedelta(days=i), 0), 1)}
            for i in range(PERIODS[period])
        ]
    else:
        out["recent_sessions"] = sess[-10:]
    if not every:
        out["hint"] = (
            "No playing logged yet. The plugin logs time while it hears the guitar "
            "(a build with the practice diary, T3K_PRACTICE_LOG not set to 0)."
        )
    return out


# ---------------------------------------------------------------------------
# Tone of the day
# ---------------------------------------------------------------------------


def _suggestions_file(folder: Path | None) -> Path:
    return (folder or practice_dir()) / "suggestions.json"


def load_suggestions(folder: Path | None = None) -> dict[str, dict]:
    try:
        data = json.loads(_suggestions_file(folder).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def save_suggestion(day: date, suggestion: dict, folder: Path | None = None) -> None:
    f = _suggestions_file(folder)
    f.parent.mkdir(parents=True, exist_ok=True)
    data = load_suggestions(folder)
    data[day.isoformat()] = suggestion
    # Keep a year: enough to never suggest the same tone twice in a while.
    for k in sorted(data)[:-366]:
        del data[k]
    tmp = f.with_suffix(".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False, indent=1), encoding="utf-8")
    tmp.replace(f)


def pick_gear(recent: list[Record], today: date) -> tuple[str, str]:
    """Today's gear to explore, and why. Walks a daily rotation, stepping past
    the gear you already play the most."""
    by_gear = minutes_by_gear(recent)
    favourite = next(iter(by_gear), None)
    n = len(SUGGESTION_GEARS)
    start = today.toordinal() % n
    for i in range(n):
        gear = SUGGESTION_GEARS[(start + i) % n]
        if gear != favourite or not recent:
            break
    if favourite and by_gear.get(favourite):
        why = f"In the last 30 days you played mostly {favourite} tones ({by_gear[favourite]:.0f} min); today, a {gear} you have never played."
    else:
        why = f"Today's pick: a {gear} you have never played."
    return gear, why


def choose(candidates: list[dict], exclude: set[int], today: date) -> dict | None:
    fresh = [c for c in candidates if c.get("id") is not None and int(c["id"]) not in exclude]
    if not fresh:
        return None
    # Stable for the day, different from one day to the next.
    return fresh[(today.toordinal() * 7919) % min(len(fresh), 10)]
