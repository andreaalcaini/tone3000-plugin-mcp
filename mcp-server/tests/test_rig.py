import pytest

from tone3000_mcp import rig


def test_gain_conversions_round_trip():
    assert rig.gain_db_to_norm(0) == 0.5
    assert rig.gain_db_to_norm(24) == 1.0
    assert rig.gain_db_to_norm(-30) == 0.0  # clamped
    assert rig.gain_norm_to_db(rig.gain_db_to_norm(6)) == 6.0


MODELS = [
    {"id": 1, "name": "Clean"},
    {"id": 2, "name": "Crunch Gain 5"},
    {"id": 3, "name": "Lead TS9 Boosted"},
]


def test_pick_model():
    assert rig.pick_model(MODELS)["id"] == 1
    assert rig.pick_model(MODELS, model_id=3)["id"] == 3
    assert rig.pick_model(MODELS, model_name="crunch gain 5")["id"] == 2
    assert rig.pick_model(MODELS, model_name="ts9")["id"] == 3
    with pytest.raises(ValueError):
        rig.pick_model(MODELS, model_id=99)
    with pytest.raises(ValueError):
        rig.pick_model([])


STATUS = {
    "ok": True,
    "instance": {"port": 43000, "host": "Unknown", "wrapper": "Standalone", "signed_in": True},
    "chain": {
        "revision": 7,
        "stereoEnabled": False,
        "canUndo": True,
        "chain": [
            {
                "blockId": "b1",
                "kind": "tone",
                "tone": {"id": 42, "title": "JCM800", "format": "nam", "gear": "amp", "models": [{"id": 5, "name": "Crunch"}]},
                "activeModelId": 5,
                "loaded": True,
                "loadFailed": False,
                "modelLoading": False,
                "params": {
                    "enabled": True,
                    "normalize": False,
                    "slimSize": 1.0,
                    "inputGain": 0.625,
                    "outputGain": 0.5,
                    "mix": 1.0,
                    "eq": {"enabled": True, "pre": False, "bands": [
                        {"type": "lowcut", "freqHz": 20, "gainDb": 0, "q": 0.7},
                        {"type": "lowshelf", "freqHz": 100, "gainDb": 0, "q": 0.7},
                        {"type": "bell", "freqHz": 800, "gainDb": -3, "q": 1.0},
                    ]},
                },
            },
            {"blockId": "ins1", "kind": "insert"},
        ],
    },
    "params": [{"id": "gateEnabled", "value": 1.0, "text": "On"}],
}


def test_rig_summary():
    s = rig.rig_summary(STATUS)
    left = s["lanes"]["left"]
    assert left[0]["block_id"] == "b1"
    assert left[0]["model"] == "Crunch"
    assert left[0]["status"] == "loaded"
    assert left[0]["input_gain_db"] == 6.0
    assert [b["index"] for b in left[0]["eq"]["active_bands"]] == [0, 2]
    assert left[1] == {"slot": 1, "lane": "left", "kind": "empty", "insert_id": "ins1"}
    assert s["faceplate"]["gateEnabled"] == "On"
    assert rig.find_block(STATUS, "b1")["activeModelId"] == 5
    assert rig.find_block(STATUS, "zzz") is None


def test_tone_card_trims():
    card = rig.tone_card({"id": 1, "title": "x", "description": "a" * 1000, "user": {"username": "me"},
                          "makes": [{"name": "Marshall"}], "tags": ["metal"], "images": ["u"]})
    assert card["creator"] == "me" and card["makes"] == ["Marshall"] and card["tags"] == ["metal"]
    assert len(card["description"]) == 280
    assert "images" not in card


def test_rig_summary_reports_night_mode():
    status = dict(STATUS, night={"enabled": True, "ceiling_db": -18.0})
    assert rig.rig_summary(status)["night_mode"]["enabled"] is True
    assert "night_mode" not in rig.rig_summary(STATUS)


def test_cab_check():
    # The amp-only rig above has no cab.
    assert rig.cab_check(rig.rig_summary(STATUS)) == {"has_cab": False, "lanes_without_cab": ["left"]}
    with_ir = {"lanes": {"left": [
        {"kind": "tone", "format": "nam", "gear": "amp"},
        {"kind": "tone", "format": "ir", "gear": "cab"},
    ]}}
    assert rig.cab_check(with_ir)["has_cab"] is True
    full_rig = {"lanes": {"left": [{"kind": "tone", "format": "nam", "gear": "amp-cab"}]}}
    assert rig.cab_check(full_rig)["has_cab"] is True
    empty = {"lanes": {"left": [{"kind": "empty"}]}}
    assert rig.cab_check(empty)["has_cab"] is True
