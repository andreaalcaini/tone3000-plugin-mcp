import pytest

from tone3000_mcp import rig

PAYLOAD = {
    "active": 2,
    "slots": [
        {"slot": 0, "name": "Clean", "filled": True, "fromPreset": "Twin", "savedAt": "2026-12-14T00:00:00Z"},
        {"slot": 1, "name": "Crunch", "filled": False},
        {"slot": 2, "name": "Lead", "filled": True},
        {"slot": 3, "name": "Ambient", "filled": False},
    ],
}


def test_snapshot_view_is_one_based():
    view = rig.snapshot_view(PAYLOAD)
    assert view["active"] == 3
    assert [s["slot"] for s in view["slots"]] == [1, 2, 3, 4]
    assert view["slots"][0]["from_preset"] == "Twin"
    assert "from_preset" not in view["slots"][1]


def test_snapshot_view_none_active():
    assert rig.snapshot_view({"active": -1, "slots": []})["active"] is None
    assert rig.snapshot_view(None) is None


def test_resolve_slot_by_number_and_name():
    assert rig.resolve_snapshot_slot(2, None) == 2
    assert rig.resolve_snapshot_slot("4", None) == 4
    assert rig.resolve_snapshot_slot("lead", PAYLOAD) == 3
    with pytest.raises(ValueError):
        rig.resolve_snapshot_slot(5, None)
    with pytest.raises(ValueError):
        rig.resolve_snapshot_slot("Solo", PAYLOAD)


def test_rig_summary_carries_snapshots():
    summary = rig.rig_summary({"chain": {"snapshots": PAYLOAD}})
    assert summary["snapshots"]["active"] == 3
