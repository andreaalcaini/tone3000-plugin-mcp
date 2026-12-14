"""Daily practice routines: planning logic and tools, with a fake catalog and plugin."""

import datetime as dt

import pytest

from tone3000_mcp import practice
from tone3000_mcp import practice_plan as plan
from tone3000_mcp import server

DAY = dt.date(2026, 12, 14)


# -- pure planning ------------------------------------------------------------


@pytest.mark.parametrize("total", [5, 10, 15, 20, 30, 45, 60])
@pytest.mark.parametrize("focus", [None, "rhythm", "lead"])
def test_split_minutes_sums_to_total(total, focus):
    split = plan.split_minutes(total, focus)
    assert sum(split.values()) == total
    assert all(v >= 1 for v in split.values())


def test_fifteen_minutes_default_split():
    assert plan.split_minutes(15) == {"warmup": 2, "technique": 4, "rhythm": 4, "lead": 3, "improv": 2}


def test_focus_gets_more_time():
    assert plan.split_minutes(15, "rhythm")["rhythm"] > plan.split_minutes(15)["rhythm"]


def test_every_exercise_uses_a_known_sound_and_category():
    for e in plan.EXERCISES:
        assert e.sound in plan.SOUNDS and e.category in plan.CATEGORIES
    for c in plan.CATEGORIES:
        assert sum(e.category == c for e in plan.EXERCISES) >= 3


def test_routine_rotates_day_by_day():
    a = plan.build_routine(plan.PlanInput(day=DAY))
    b = plan.build_routine(plan.PlanInput(day=DAY + dt.timedelta(days=1)))
    assert [s["section"] for s in a["steps"]] == [plan.CATEGORY_LABELS[c] for c in plan.CATEGORIES]
    assert all(x["exercise_id"] != y["exercise_id"] for x, y in zip(a["steps"], b["steps"]))
    assert a["total_minutes"] == 15


def test_exclude_gives_other_exercises():
    a = plan.build_routine(plan.PlanInput(day=DAY))
    b = plan.build_routine(plan.PlanInput(day=DAY, exclude={s["exercise_id"] for s in a["steps"]}))
    assert all(x["exercise_id"] != y["exercise_id"] for x, y in zip(a["steps"], b["steps"]))


def test_bpm_follows_level_and_progress():
    ex = plan.EXERCISES_BY_ID["warmup-chromatic"]
    assert plan.next_bpm(ex, "principiante", None) == 60
    assert plan.next_bpm(ex, "avanzato", None) == 100
    assert plan.next_bpm(ex, "intermedio", {"bpm": 90, "feel": "easy"}) == 96
    assert plan.next_bpm(ex, "intermedio", {"bpm": 90, "feel": "hard"}) == 86
    assert plan.next_bpm(ex, "intermedio", {"bpm": 218, "feel": "easy"}) == plan.MAX_BPM


def test_model_by_hints_prefers_hint_order():
    models = [{"id": 1, "name": "Lead 2"}, {"id": 2, "name": "Crunch"}, {"id": 3, "name": "Clean"}]
    assert plan.model_by_hints(models, ("clean",))["id"] == 3
    assert plan.model_by_hints(models, ("crunch", "drive"))["id"] == 2
    assert plan.model_by_hints(models, ("nothing",))["id"] == 1
    assert plan.model_by_hints([], ("clean",)) is None


# -- tools --------------------------------------------------------------------


class FakeMCP:
    def __init__(self):
        self.tools, self.prompts = {}, {}

    def tool(self):
        def deco(fn):
            self.tools[fn.__name__] = fn
            return fn
        return deco

    def prompt(self, **_):
        def deco(fn):
            self.prompts[fn.__name__] = fn
            return fn
        return deco


class FakeApi:
    token = "t3k_cs_test"

    def __init__(self):
        self.searches = []

    async def search_tones(self, query, **kw):
        self.searches.append(query)
        tid = 100 + len(self.searches)
        return {"data": [{"id": tid, "title": f"Tone for {query}", "a2_models_count": 3}]}

    async def list_models(self, tone_id, nam):
        return [{"id": tone_id * 10 + 1, "name": "Lead"}, {"id": tone_id * 10 + 2, "name": "Clean"},
                {"id": tone_id * 10 + 3, "name": "Crunch"}]

    async def get_tone(self, tone_id):
        return {"id": tone_id, "title": "Pinned amp", "format": "nam"}


class FakeBridge:
    def __init__(self, chain):
        self.chain = chain
        self.posts = []

    async def call(self, method, path, body=None, port=None):
        if method == "GET":
            return {"chain": {"chain": self.chain}, "params": []}
        self.posts.append((path, body))
        return {"ok": True, "applied": 1, "failed": []}


def nam_block(bid, tone_id, model_id, enabled=True, fmt="nam"):
    return {"kind": "tone", "blockId": bid, "tone": {"id": tone_id, "title": f"T{tone_id}", "format": fmt},
            "activeModelId": model_id, "loaded": True, "params": {"enabled": enabled}}


@pytest.fixture
def env(tmp_path, monkeypatch):
    monkeypatch.setenv("T3K_APP_DATA", str(tmp_path))
    loads = []

    async def fake_load_tone(tone_id, model_id=None, replace_block_id=None, port=None, **_):
        loads.append({"tone_id": tone_id, "model_id": model_id, "replace_block_id": replace_block_id})
        return {"ok": True, "block_id": replace_block_id or "new", "tone": "T", "model": "M"}

    api = FakeApi()
    bridge = FakeBridge([nam_block("amp", 1, 11), nam_block("cab", 2, 21, fmt="ir"),
                         {"kind": "insert", "blockId": "slot"}])
    m = FakeMCP()
    practice.register(m, api, bridge, fake_load_tone)
    return m, api, bridge, loads, tmp_path


async def test_plan_saves_routine_and_resolves_each_sound_once(env):
    m, api, _, _, tmp = env
    out = await m.tools["plan_practice_routine"](date=DAY.isoformat())
    assert out["ok"] and len(out["steps"]) == 5
    keys = {s["sound"]["key"] for s in out["steps"]}
    assert len(api.searches) == len(keys)
    assert all(s["sound"]["tone_id"] for s in out["steps"])
    clean = [s["sound"] for s in out["steps"] if s["sound"]["key"] == "clean"]
    if clean:
        assert clean[0]["model_name"] == "Clean"
    assert (tmp / "practice" / "routines" / f"{DAY.isoformat()}.json").exists()
    await m.tools["plan_practice_routine"](date=(DAY + dt.timedelta(days=1)).isoformat())
    assert len(api.searches) <= 4  # sounds are cached across days


async def test_start_swaps_first_nam_block_and_bypasses_others(env):
    m, _, bridge, loads, _ = env
    routine = await m.tools["plan_practice_routine"](date=DAY.isoformat())
    out = await m.tools["start_practice_exercise"](step=1, date=DAY.isoformat())
    assert out["ok"], out
    assert loads[-1]["replace_block_id"] == "amp"
    assert loads[-1]["tone_id"] == routine["steps"][0]["sound"]["tone_id"]
    path, body = bridge.posts[-1]
    assert path == "/set-params"
    assert {"block_id": "cab", "enabled": False} in body["blocks"]
    assert "gateEnabled" in body["params"]
    assert out["exercise"]["step"] == 1 and out["next_steps"] == [2, 3, 4, 5]


async def test_start_skips_reload_when_sound_already_loaded(env):
    m, _, bridge, loads, _ = env
    routine = await m.tools["plan_practice_routine"](date=DAY.isoformat())
    s = routine["steps"][0]["sound"]
    bridge.chain = [nam_block("amp", s["tone_id"], s["model_id"])]
    out = await m.tools["start_practice_exercise"](step=1, date=DAY.isoformat())
    assert out["loaded"] == "already loaded" and not loads


async def test_start_without_routine_fails(env):
    m = env[0]
    out = await m.tools["start_practice_exercise"](step=1, date=DAY.isoformat())
    assert out["ok"] is False and "plan_practice_routine" in out["error"]


async def test_result_drives_next_tempo(env):
    m = env[0]
    routine = await m.tools["plan_practice_routine"](date=DAY.isoformat())
    out = await m.tools["record_practice_result"](step=2, bpm_reached=100, feel="easy", date=DAY.isoformat())
    assert out["next_time_bpm"] == 106 and out["steps_left"] == [1, 3, 4, 5]
    ex_id = routine["steps"][1]["exercise_id"]
    state = practice.load_state()
    assert state["progress"][ex_id]["bpm"] == 100
    saved = await m.tools["get_practice_routine"](date=DAY.isoformat())
    assert saved["steps"][1]["done"] and saved["steps"][1]["result"]["feel"] == "easy"


async def test_preferences_and_pin(env):
    m, api, _, _, _ = env
    prefs = await m.tools["set_practice_preferences"](level="avanzato", minutes=30, focus="lead")
    assert prefs["preferences"] == {"level": "avanzato", "minutes": 30, "focus": "lead"}
    pinned = await m.tools["pin_practice_sound"](sound="crunch", tone_id=7)
    assert pinned["sound"]["tone_id"] == 7 and pinned["sound"]["model_name"] == "Crunch"
    out = await m.tools["plan_practice_routine"](date=DAY.isoformat(), refresh_sounds=True)
    assert out["total_minutes"] == 30 and out["level"] == "avanzato"
    for s in out["steps"]:
        if s["sound"]["key"] == "crunch":
            assert s["sound"]["tone_id"] == 7  # pinned survives refresh


def test_prompt_mentions_tools(env):
    text = env[0].prompts["daily_practice"](minutes="20", focus="rhythm")
    assert "plan_practice_routine" in text and "20 minuti" in text


async def test_registered_on_real_server():
    names = {t.name for t in await server.mcp.list_tools()}
    assert {"plan_practice_routine", "start_practice_exercise", "record_practice_result",
            "get_practice_routine", "set_practice_preferences", "pin_practice_sound"} <= names
    prompts = {p.name for p in await server.mcp.list_prompts()}
    assert "daily_practice" in prompts
