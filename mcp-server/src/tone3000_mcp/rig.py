"""Pure helpers: compact views of catalog tones and of the plugin's chain
state, and the unit conversions between what a person says (dB, percent) and
what the plugin stores (normalized 0..1)."""

from __future__ import annotations

from typing import Any

# Block gains are stored normalized: 0.5 = unity, the full range is ±24 dB
# (plugin/src/Processor.cpp: (norm - 0.5) * 48).
BLOCK_GAIN_RANGE_DB = 48.0

LANES = (("chainHead", "head"), ("chain", "left"), ("chainRight", "right"), ("chainTail", "tail"))


def gain_db_to_norm(db: float) -> float:
    return max(0.0, min(1.0, db / BLOCK_GAIN_RANGE_DB + 0.5))


def gain_norm_to_db(norm: float) -> float:
    return round((float(norm) - 0.5) * BLOCK_GAIN_RANGE_DB, 2)


def _names(items: Any) -> list[str]:
    out = []
    for it in items or []:
        if isinstance(it, dict):
            name = it.get("name") or it.get("title")
            if name:
                out.append(str(name))
        elif it:
            out.append(str(it))
    return out


def tone_card(t: dict, description_chars: int = 280) -> dict:
    """The fields that help choose a tone, without images and ids noise."""
    user = t.get("user") or {}
    desc = (t.get("description") or "").strip()
    if len(desc) > description_chars:
        desc = desc[: description_chars - 1].rstrip() + "…"
    card = {
        "tone_id": t.get("id"),
        "title": t.get("title"),
        "gear": t.get("gear"),
        "format": t.get("format") or t.get("platform"),
        "creator": user.get("username"),
        "makes": _names(t.get("makes")),
        "tags": _names(t.get("tags")),
        "models_count": t.get("models_count"),
        "a2_models_count": t.get("a2_models_count"),
        "downloads": t.get("downloads_count"),
        "favorites": t.get("favorites_count"),
        "calibrated": t.get("calibrated"),
        "url": t.get("url"),
        "description": desc or None,
    }
    return {k: v for k, v in card.items() if v not in (None, [], "")}


def model_card(m: dict) -> dict:
    card = {
        "model_id": m.get("id"),
        "name": m.get("name"),
        "size": m.get("size"),
        "architecture": m.get("architecture_version"),
    }
    return {k: v for k, v in card.items() if v not in (None, "")}


def pick_model(models: list[dict], model_id: int | None = None, model_name: str | None = None) -> dict:
    """By id, else by name (exact, then case-insensitive substring), else the first."""
    if not models:
        raise ValueError("this tone has no loadable models (for NAM, only A2 models load)")
    if model_id is not None:
        for m in models:
            if m.get("id") == model_id:
                return m
        raise ValueError(f"model {model_id} is not in this tone; available: {[model_card(m) for m in models]}")
    if model_name:
        wanted = model_name.strip().lower()
        for m in models:
            if str(m.get("name", "")).strip().lower() == wanted:
                return m
        for m in models:
            if wanted in str(m.get("name", "")).lower():
                return m
        raise ValueError(f"no model named like {model_name!r}; available: {[m.get('name') for m in models]}")
    return models[0]


def _eq_view(eq: Any) -> Any:
    if not isinstance(eq, dict):
        return None
    bands = []
    for i, b in enumerate(eq.get("bands") or []):
        # Only bands that do something; a flat bell is noise in a summary.
        if b.get("type") in ("lowcut", "highcut") or abs(float(b.get("gainDb", 0))) > 0.05:
            bands.append({"index": i, **b})
    return {"enabled": eq.get("enabled"), "pre": eq.get("pre"), "active_bands": bands}


def block_view(item: dict, lane: str, index: int) -> dict:
    if item.get("kind") == "insert":
        return {"slot": index, "lane": lane, "kind": "empty", "insert_id": item.get("blockId")}
    tone = item.get("tone") or {}
    params = item.get("params") or {}
    model_name = None
    for m in tone.get("models") or []:
        if m.get("id") == item.get("activeModelId"):
            model_name = m.get("name")
    if item.get("loadFailed"):
        status = "load_failed"
    elif item.get("modelLoading") or not item.get("loaded"):
        status = "loading"
    else:
        status = "loaded"
    view = {
        "slot": index,
        "lane": lane,
        "kind": "tone",
        "block_id": item.get("blockId"),
        "tone_id": tone.get("id"),
        "title": tone.get("title"),
        "format": tone.get("format"),
        "gear": tone.get("gear"),
        "local_file": bool(tone.get("local")) or None,
        "model": model_name,
        "model_id": item.get("activeModelId"),
        "status": status,
        "enabled": params.get("enabled"),
        "input_gain_db": gain_norm_to_db(params.get("inputGain", 0.5)),
        "output_gain_db": gain_norm_to_db(params.get("outputGain", 0.5)),
        "mix_percent": round(float(params.get("mix", 1.0)) * 100, 1),
        "normalize": params.get("normalize"),
        "nam_size": params.get("slimSize") if tone.get("format") == "nam" else None,
        "eq": _eq_view(params.get("eq")),
    }
    return {k: v for k, v in view.items() if v is not None}


def rig_summary(status: dict) -> dict:
    chain = status.get("chain") or {}
    lanes = {}
    for key, name in LANES:
        items = chain.get(key)
        if isinstance(items, list):
            lanes[name] = [block_view(it, name, i) for i, it in enumerate(items)]
    params = {p["id"]: p.get("text") or p.get("value") for p in status.get("params") or []}
    inst = status.get("instance") or {}
    return {
        "instance": {
            "port": inst.get("port"),
            "host": inst.get("host"),
            "wrapper": inst.get("wrapper"),
            "signed_in": inst.get("signed_in"),
            "presets_folder": inst.get("presets_folder"),
        },
        "stereo": chain.get("stereoEnabled"),
        "routing": {"branch": "branch" in chain, "merge": "merge" in chain},
        "preset": chain.get("preset"),
        "snapshots": snapshot_view(chain.get("snapshots")),
        "can_undo": chain.get("canUndo"),
        "lanes": lanes,
        "faceplate": params,
        **({"night_mode": status["night"]} if isinstance(status.get("night"), dict) else {}),
    }


def snapshot_view(snapshots: Any) -> dict | None:
    """The plugin's snapshot payload ({active, slots}, 0-based) as the user
    sees it: slots numbered 1..4, active as a slot number or None."""
    if not isinstance(snapshots, dict):
        return None
    slots = []
    for s in snapshots.get("slots") or []:
        view = {"slot": int(s.get("slot", 0)) + 1, "name": s.get("name"), "filled": bool(s.get("filled"))}
        if s.get("fromPreset"):
            view["from_preset"] = s["fromPreset"]
        if s.get("savedAt"):
            view["saved_at"] = s["savedAt"]
        slots.append(view)
    active = snapshots.get("active", -1)
    return {"active": active + 1 if isinstance(active, int) and active >= 0 else None, "slots": slots}


def resolve_snapshot_slot(slot: int | str, snapshots: Any) -> int:
    """A 1-based slot from a number (1..4, or "2") or a slot name ("Lead",
    case-insensitive). Raises ValueError when nothing matches."""
    if isinstance(slot, int) or (isinstance(slot, str) and slot.strip().isdigit()):
        n = int(slot)
        if 1 <= n <= 4:
            return n
        raise ValueError("slot must be 1..4")
    wanted = str(slot).strip().casefold()
    for s in (snapshot_view(snapshots) or {}).get("slots", []):
        if str(s.get("name", "")).casefold() == wanted:
            return s["slot"]
    raise ValueError(f"no snapshot named {slot!r}")


def _gears(block: dict) -> set[str]:
    gear = block.get("gear")
    if isinstance(gear, str):
        return {gear}
    return set(_names(gear))


def cab_check(summary: dict) -> dict:
    """Whether every lane that holds tones ends up through a cabinet: an IR
    block, a cab capture or a full-rig (amp-cab) capture. An amp head or pedal
    alone sounds fizzy and harsh on headphones."""
    missing = []
    for lane, blocks in (summary.get("lanes") or {}).items():
        tones = [b for b in blocks if b.get("kind") == "tone" and b.get("enabled", True)]
        if not tones:
            continue
        if not any(b.get("format") == "ir" or _gears(b) & {"cab", "amp-cab"} for b in tones):
            missing.append(lane)
    return {"has_cab": not missing, "lanes_without_cab": missing}


def find_block(status: dict, block_id: str) -> dict | None:
    chain = status.get("chain") or {}
    for key, _ in LANES:
        for it in chain.get(key) or []:
            if it.get("blockId") == block_id:
                return it
    return None
