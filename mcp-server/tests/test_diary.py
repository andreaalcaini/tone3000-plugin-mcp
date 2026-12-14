"""Practice diary: log parsing, stats, notes and the tone of the day."""

import json
from datetime import date, datetime, timedelta, timezone

import pytest

from tone3000_mcp import diary as practice, server

TZ = timezone(timedelta(hours=1))
AMP = {"tone_id": 11, "title": "Plexi", "gear": "amp", "format": "nam", "model": "Crunch"}
CAB = {"tone_id": 22, "title": "4x12 V30", "gear": "cab", "format": "ir"}
RIG = {"tone_id": 33, "title": "Twin full rig", "gear": "amp-cab", "format": "nam", "model": "Clean"}


def line(end: datetime, played: float, rig: list, pid: int = 1) -> str:
    return json.dumps({
        "v": 1, "start": (end - timedelta(minutes=1)).isoformat(), "end": end.isoformat(),
        "played_s": played, "pid": pid, "wrapper": "Standalone", "host": "Unknown", "rig": rig,
    })


def write_log(folder, lines):
    folder.mkdir(parents=True, exist_ok=True)
    by_month = {}
    for ln in lines:
        month = json.loads(ln)["end"][:7]
        by_month.setdefault(month, []).append(ln)
    for month, ls in by_month.items():
        (folder / f"{month}.jsonl").write_text("\n".join(ls) + "\n", encoding="utf-8")


def minutes(day: date, hour: int, count: int, rig: list, pid: int = 1, played: float = 60.0):
    start = datetime(day.year, day.month, day.day, hour, 0, tzinfo=TZ)
    return [line(start + timedelta(minutes=i + 1), played, rig, pid) for i in range(count)]


@pytest.fixture
def diary(tmp_path, monkeypatch):
    monkeypatch.setenv("T3K_APP_DATA", str(tmp_path))
    return tmp_path / "practice"


def test_parse_skips_garbage():
    assert practice.parse_line("not json") is None
    assert practice.parse_line('{"end": "2026-12-13T10:00:00+01:00", "played_s": 0}') is None
    r = practice.parse_line(line(datetime(2026, 12, 13, 23, 30, tzinfo=TZ), 42, [AMP]))
    assert r.played_s == 42 and r.day == date(2026, 12, 13) and r.rig[0]["title"] == "Plexi"


def test_summary_week(diary):
    today = date(2026, 12, 13)
    write_log(diary, [
        *minutes(today, 21, 20, [AMP, CAB]),                     # 20 min today
        *minutes(today - timedelta(days=1), 20, 10, [RIG]),      # 10 min yesterday
        *minutes(today - timedelta(days=2), 20, 3, [RIG]),       # 3 min: not a streak day
        *minutes(today - timedelta(days=20), 20, 30, [RIG]),     # outside the week
    ])
    with (diary / "2026-12.jsonl").open("a") as f:
        f.write("garbage line\n{\"truncated\": \n")
    s = practice.summarize("week", today=today)
    assert s["total_minutes"] == 33
    assert s["days_played"] == 3
    assert s["sessions"] == 3
    assert s["longest_session_minutes"] == 20
    assert s["streak"] == {"current_days": 2, "best_days": 2, "played_today": True}
    assert s["by_gear_minutes"] == {"amp": 20, "cab": 20, "amp-cab": 13}
    assert [t["title"] for t in s["top_tones"]] == ["Plexi", "4x12 V30", "Twin full rig"]
    assert s["top_tones"][0]["models"] == ["Crunch"]
    assert len(s["by_day"]) == 7 and s["by_day"][-1] == {"date": "2026-12-13", "minutes": 20}

    assert practice.summarize("all", today=today)["total_minutes"] == 63


def test_two_instances_count_once(diary):
    today = date(2026, 12, 13)
    write_log(diary, [*minutes(today, 21, 5, [AMP], pid=1), *minutes(today, 21, 5, [RIG], pid=2, played=50)])
    s = practice.summarize("today", today=today)
    assert s["total_minutes"] == 5
    assert [t["title"] for t in s["top_tones"]] == ["Plexi"]


def test_session_split_on_silence(diary):
    today = date(2026, 12, 13)
    write_log(diary, [*minutes(today, 18, 5, [AMP]), *minutes(today, 21, 5, [AMP])])
    s = practice.summarize("today", today=today)
    assert s["sessions"] == 2 and len(s["recent_sessions"]) == 2


def test_empty_diary_hints(diary):
    s = practice.summarize("week", today=date(2026, 12, 13))
    assert s["total_minutes"] == 0 and "hint" in s


def test_notes(diary):
    practice.add_note("  sweep picking a 90 bpm  ", tone_id=11)
    notes = practice.load_notes()
    assert notes[0]["text"] == "sweep picking a 90 bpm" and notes[0]["tone_id"] == 11
    assert practice.summarize("today")["notes"] == notes


def test_pick_gear_steps_past_favourite():
    day = date(2026, 12, 13)
    # Whatever the rotation lands on, it is never the gear played most.
    for i in range(14):
        d = day + timedelta(days=i)
        recs = [practice.parse_line(ln) for ln in minutes(d, 20, 5, [RIG])]
        gear, why = practice.pick_gear(recs, d)
        assert gear != "amp-cab" and "amp-cab" in why
    assert practice.pick_gear([], day)[0] in practice.SUGGESTION_GEARS


class FakeApi:
    token = None

    def __init__(self, tones):
        self.tones = tones
        self.calls = []

    async def search_tones(self, query="", **kw):
        self.calls.append(kw)
        return {"data": [t for t in self.tones if t["gear"] in kw["gears"]]}

    async def trending(self, gear=None):
        return {"data": self.tones}


async def test_tone_of_the_day_is_new_and_stable(diary, monkeypatch):
    tones = [{"id": i, "title": f"Pedal {i}", "gear": "pedal", "format": "nam"} for i in range(1, 6)]
    tones += [{"id": 33, "title": "Twin full rig", "gear": "amp-cab", "format": "nam"}]
    fake = FakeApi(tones)
    monkeypatch.setattr(server, "api", fake)
    write_log(diary, minutes(date.today(), 0, 2, [{**RIG}]) + minutes(date.today(), 1, 1, [{"tone_id": 1, "title": "Pedal 1", "gear": "pedal"}]))

    first = await server.tone_of_the_day(gear="pedal")
    assert first["ok"] and first["tone"]["gear"] == "pedal"
    assert first["tone"]["tone_id"] != 1  # already played

    again = await server.tone_of_the_day(gear="pedal")
    assert again["tone"] == first["tone"] and len(fake.calls) == 1  # same all day, no new search

    other = await server.tone_of_the_day(gear="pedal", new_pick=True)
    assert other["tone"]["tone_id"] not in (1, first["tone"]["tone_id"])


async def test_tone_of_the_day_rejects_unknown_gear():
    out = await server.tone_of_the_day(gear="banjo")
    assert out["ok"] is False


async def test_practice_tools_registered():
    names = {t.name for t in await server.mcp.list_tools()}
    assert {"practice_stats", "add_practice_note", "tone_of_the_day"} <= names
