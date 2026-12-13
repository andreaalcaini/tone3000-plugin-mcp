import itertools

import pytest

from tone3000_mcp import rig, server, songmatch
from tone3000_mcp.server import RigComponent

# ---------------------------------------------------------------------------
# Pure helpers
# ---------------------------------------------------------------------------


def test_parse_guitar():
    hss = songmatch.parse_guitar("Strat HSS")
    assert hss.pickups == {"bridge": "humbucker", "middle": "single", "neck": "single"}
    assert songmatch.parse_guitar("Les Paul").pickups == {"bridge": "humbucker", "neck": "humbucker"}
    assert songmatch.parse_guitar("Fender Stratocaster").pickups["bridge"] == "single"
    assert songmatch.parse_guitar("Tele").pickups == {"bridge": "single", "neck": "single"}
    assert songmatch.parse_guitar("SG P90").pickups["neck"] == "p90"
    assert songmatch.parse_guitar("HH").pickups == {"bridge": "humbucker", "neck": "humbucker"}
    assert songmatch.parse_guitar("") is None
    assert songmatch.parse_guitar("ukulele") is None


def test_normalize_pickup():
    assert songmatch.normalize_pickup("neck single coil") == ("neck", "single")
    assert songmatch.normalize_pickup("Bridge humbucker") == ("bridge", "humbucker")
    assert songmatch.normalize_pickup("P90") == (None, "p90")
    assert songmatch.normalize_pickup(None) == (None, None)


def test_plan_pickup_same_type_no_compensation():
    plan = songmatch.plan_pickup(songmatch.parse_guitar("Strat HSS"), "neck single")
    assert plan.position == "neck" and plan.bands == [] and plan.input_gain_db == 0


def test_plan_pickup_bridge_single_on_hss_uses_humbucker_with_comp():
    plan = songmatch.plan_pickup(songmatch.parse_guitar("Strat HSS"), "bridge single")
    # Same type exists (middle/neck single): prefer type over position.
    assert plan.player_type == "single" and plan.bands == []


def test_plan_pickup_humbucker_reference_on_sss():
    plan = songmatch.plan_pickup(songmatch.parse_guitar("Strat SSS"), "bridge humbucker")
    assert plan.position == "bridge" and plan.player_type == "single"
    assert plan.input_gain_db > 0
    assert {b["index"] for b in plan.bands} == {1, 2, 4}


def test_plan_pickup_single_reference_on_les_paul():
    plan = songmatch.plan_pickup(songmatch.parse_guitar("Les Paul"), "neck single")
    assert plan.position == "neck" and plan.input_gain_db < 0
    assert any(b["type"] == "highshelf" and b["gainDb"] > 0 for b in plan.bands)


def test_expand_queries():
    qs = songmatch.expand_queries("Electro-Harmonix Big Muff Pi", ["Ram's Head"])
    assert qs[0] == "Ram's Head" and "Big Muff" in qs and len(qs) <= 4
    assert songmatch.expand_queries("Marshall Plexi")[:2] == ["Marshall Plexi", "Plexi"]


def test_score_tone_prefers_named_gear_and_needs_a2():
    good = {"title": "Big Muff Pi Ram's Head", "format": "nam", "downloads": 10, "a2_models_count": 3}
    popular_wrong = {"title": "Klon Centaur", "format": "nam", "downloads": 50000, "a2_models_count": 3}
    no_a2 = {"title": "Big Muff Pi", "format": "nam", "downloads": 10, "a2_models_count": 0}
    s = lambda c: songmatch.score_tone(c, "Big Muff Pi")
    assert s(good) > s(popular_wrong)
    assert s(no_a2) < 0


def test_pick_variant():
    models = [{"id": 1, "name": "Clean"}, {"id": 2, "name": "Crunch Gain 4"},
              {"id": 3, "name": "Crunch Gain 7"}, {"id": 4, "name": "Lead"}]
    assert songmatch.pick_variant(models, "lead")["id"] == 4
    assert songmatch.pick_variant(models, "crunch gain 6")["id"] == 3
    assert songmatch.pick_variant(models, "nothing like it") is None
    assert songmatch.pick_variant(models, None) is None


def test_merge_bands_later_wins():
    a = [{"index": 2, "gainDb": -2}, {"index": 4, "gainDb": 2}]
    b = [{"index": 2, "gainDb": 3}]
    assert songmatch.merge_bands(a, b) == [{"index": 2, "gainDb": 3}, {"index": 4, "gainDb": 2}]


# ---------------------------------------------------------------------------
# match_song_tone end to end, with a fake catalog and a fake plugin
# ---------------------------------------------------------------------------

CATALOG = {
    101: {"id": 101, "title": "Big Muff Pi Ram's Head", "gear": "pedal", "format": "nam", "a2_models_count": 2,
          "downloads_count": 900, "user": {"username": "fuzzguy"}},
    102: {"id": 102, "title": "Klon Centaur", "gear": "pedal", "format": "nam", "a2_models_count": 2,
          "downloads_count": 90000},
    201: {"id": 201, "title": "Hiwatt DR103 Custom 100", "gear": "amp", "format": "nam", "a2_models_count": 3,
          "downloads_count": 400},
    301: {"id": 301, "title": "Hiwatt SE4123 4x12 Fane", "gear": "cab", "format": "ir", "downloads_count": 300},
    401: {"id": 401, "title": "Plexi 1959 full rig", "gear": "amp-cab", "format": "nam", "a2_models_count": 1,
          "downloads_count": 100},
}
MODELS = {
    101: [{"id": 1011, "name": "Sustain 5", "model_url": "u"}, {"id": 1012, "name": "Sustain 8", "model_url": "u"}],
    102: [{"id": 1021, "name": "Gain 3", "model_url": "u"}],
    201: [{"id": 2011, "name": "Clean", "model_url": "u"}, {"id": 2012, "name": "Lead Normal", "model_url": "u"}],
    301: [{"id": 3011, "name": "SM57", "model_url": "u"}],
    401: [{"id": 4011, "name": "Crunch", "model_url": "u"}],
}


class FakeApi:
    token = "t3k_cs_test"

    def __init__(self):
        self.searches = []

    async def search_tones(self, query, *, gears=None, format=None, **_):
        self.searches.append((query, tuple(gears or ()), format))
        words = songmatch.tokens(query)
        hits = [t for t in CATALOG.values()
                if (not gears or t["gear"] in gears) and words & songmatch.tokens(t["title"])]
        return {"data": hits}

    async def get_tone(self, tone_id):
        return dict(CATALOG[tone_id])

    async def list_models(self, tone_id, *, nam):
        return list(MODELS[tone_id])


class FakeBridge:
    """Just enough of the plugin: one lane with a trailing empty slot."""

    def __init__(self, blocks=()):
        self.ids = itertools.count(1)
        self.lane = [dict(b) for b in blocks] + [self._insert()]
        self.calls = []
        self.params = {}

    def _insert(self):
        return {"blockId": f"ins{next(self.ids)}", "kind": "insert"}

    async def call(self, method, path, body=None, port=None):
        self.calls.append((method, path, body))
        if path == "/status":
            return {"chain": {"chain": [dict(b) for b in self.lane], "stereoEnabled": False}}
        if path == "/remove-block":
            self.lane = [b for b in self.lane if b["blockId"] != body["block_id"]]
            return {"ok": True}
        if path == "/load-tone":
            block = {"blockId": f"blk{next(self.ids)}", "kind": "tone", "loaded": True,
                     "tone": body["tone"], "activeModelId": body["tone"]["models"][0]["id"], "params": {}}
            idx = next(i for i, b in enumerate(self.lane) if b["blockId"] == body["target_insert_id"])
            self.lane[idx] = block
            if not any(b["kind"] == "insert" for b in self.lane[idx + 1:]):
                self.lane.append(self._insert())
            return {"ok": True, "block_id": block["blockId"]}
        if path == "/set-params":
            for b in body.get("blocks", []):
                self.params[b["block_id"]] = b
            return {"ok": True, "applied": 1, "failed": []}
        if path == "/save-preset":
            return {"ok": True, "preset": {"id": "p1", "name": body["name"]}}
        raise AssertionError(path)


@pytest.fixture
def fakes(monkeypatch):
    api, bridge = FakeApi(), FakeBridge(blocks=[{"blockId": "old", "kind": "tone"}])
    monkeypatch.setattr(server, "api", api)
    monkeypatch.setattr(server, "bridge", bridge)
    monkeypatch.delenv("T3K_GUITAR", raising=False)
    return api, bridge


GILMOUR = [
    RigComponent(role="cab", gear_name="Hiwatt 4x12 Fane"),
    RigComponent(role="amp", gear_name="Hiwatt DR103", variant_hint="lead", output_gain_db=-2),
    RigComponent(role="pedal", gear_name="Big Muff Pi", queries=["Ram's Head"], variant_hint="sustain 7",
                 input_gain_db=2),
]


async def test_dry_run_plans_without_touching_the_plugin(fakes):
    api, bridge = fakes
    out = await server.match_song_tone(song="Comfortably Numb", components=GILMOUR,
                                       reference_pickup="bridge humbucker", guitar="Strat SSS", dry_run=True)
    assert out["ok"] and out["dry_run"]
    assert [p["role"] for p in out["pieces"]] == ["pedal", "amp", "cab"]  # signal order
    muff = out["pieces"][0]["chosen"]
    assert muff["tone_id"] == 101 and muff["model"] == "Sustain 8"
    assert out["pieces"][1]["chosen"]["model"] == "Lead Normal"
    assert out["pickup"]["play_pickup"] == "bridge" and out["pickup"]["input_trim_db"] == 3.0
    assert bridge.calls == []
    assert all(fmt == "nam" for q, gears, fmt in api.searches if "pedal" in gears)


async def test_loads_in_order_with_pickup_compensation(fakes):
    _, bridge = fakes
    out = await server.match_song_tone(
        song="Comfortably Numb", components=GILMOUR, reference_pickup="bridge humbucker", guitar="Strat SSS",
        tone_eq_bands=[{"index": 3, "type": "bell", "freqHz": 2000, "gainDb": 1.5, "q": 1}],
        preset_name="Comfortably Numb solo",
    )
    assert out["ok"], out
    titles = [b["tone"]["title"] for b in bridge.lane if b["kind"] == "tone"]
    assert titles == ["Big Muff Pi Ram's Head", "Hiwatt DR103 Custom 100", "Hiwatt SE4123 4x12 Fane"]
    assert ("POST", "/remove-block", {"block_id": "old"}) in bridge.calls
    muff_id, amp_id, cab_id = (p["block_id"] for p in out["pieces"])
    first = bridge.params[muff_id]
    assert first["eq"]["pre"] is True and {b["index"] for b in first["eq"]["bands"]} == {1, 2, 4}
    assert first["inputGain"] == rig.gain_db_to_norm(2 + 3)  # component + single->humbucker trim
    assert bridge.params[amp_id]["outputGain"] == rig.gain_db_to_norm(-2)
    assert bridge.params[cab_id]["eq"]["bands"][0]["index"] == 3 and "pre" not in bridge.params[cab_id]["eq"]
    assert out["preset"]["name"] == "Comfortably Numb solo"


async def test_full_rig_capture_skips_the_cab(fakes):
    _, bridge = fakes
    out = await server.match_song_tone(
        song="x", components=[RigComponent(role="amp", gear_name="Marshall Plexi 1959"),
                              RigComponent(role="cab", gear_name="Hiwatt 4x12 Fane")],
        replace_chain=False,
    )
    assert out["ok"]
    assert out["pieces"][0]["chosen"]["gear"] == "amp-cab"
    assert "already includes a cab" in out["pieces"][1]["skipped"]
    titles = [b.get("tone", {}).get("title", b["blockId"]) for b in bridge.lane if b["kind"] == "tone"]
    assert titles == ["old", "Plexi 1959 full rig"]  # kept, new rig after it
    assert not any(c[1] == "/remove-block" for c in bridge.calls)


async def test_nothing_found(fakes):
    out = await server.match_song_tone(song="x", components=[RigComponent(role="pedal", gear_name="Zzyzx")])
    assert out["ok"] is False and "not found" in out["warnings"][0]


async def test_prompt_registered():
    names = {p.name for p in await server.mcp.list_prompts()}
    assert "song_tone" in names
