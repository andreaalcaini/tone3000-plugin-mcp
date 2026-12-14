"""TONE3000 MCP server: search the TONE3000 catalog and drive a running
TONE3000 plugin (Standalone or inside a DAW) through its local bridge."""

from __future__ import annotations

import asyncio
import logging
import os
import re
from datetime import timedelta
from pathlib import Path
from typing import Any, Literal

from mcp.server.mcpserver import MCPServer
from pydantic import BaseModel, Field

from . import diary, practice, rig, smart_tuner, songmatch, takes
from .api import GEARS, SORTS, ApiError, Tone3000Api
from .bridge import BridgeClient, BridgeError

INSTRUCTIONS = """\
Tools for the TONE3000 guitar plugin and the TONE3000 catalog of NAM captures
(neural amp/pedal models) and impulse responses (IRs).

Typical flow: search_tones to find candidates (gear: amp-cab = full rig,
amp = head only, cab = cabinet IRs/captures, pedal, outboard, space = rooms),
get_tone to see a tone's model variants (e.g. Clean / Crunch / Lead, gain
settings), then load_tone into the running plugin. get_current_rig shows what
is loaded (block ids, empty slots, gains, EQ). An amp head usually wants a cab
IR after it; a full rig (amp-cab) does not. Use set_block to set gains (dB),
mix and EQ of a block, set_faceplate for global controls (gate, tone stack,
input/output level), save_preset to store the rig as a .t3kpreset.
Quick snapshots: four slots per plugin instance (default Clean, Crunch, Lead,
Ambient) saved with the project, for switching sounds instantly mid-song.
Build a sound, then save_snapshot(slot) it; recall_snapshot(slot or name)
switches back. list_snapshots shows what each slot holds.
Edits are undoable with undo.

To match the guitar tone of a song ("the sound of Comfortably Numb"), work out
the reference rig yourself (pedals, amp, cab, the pickup used on that part),
then call match_song_tone with it: it searches the catalog, loads the chain
in signal order, sets gains and EQ, and compensates for the player's guitar.
The prompt song_tone walks through it.

Practice diary: the plugin logs how long the player plays and with which
tones. practice_stats reports it (time per day, streak, sessions, favourite
tones), add_practice_note keeps a diary note, tone_of_the_day proposes one
new tone a day (the same one all day) that can then be loaded with load_tone.

Night mode (night_mode) is for playing on headphones at low volume: headphone
voicing (crossfeed + softer treble), soft compression and a hard output
ceiling, as the last stage of the plugin. It is monitoring state: presets do
not store it and loading a preset leaves it on. When asked to set up for quiet
or late-night headphone playing, turn it on and make sure the chain has a cab
(the tool reports lanes without one; add a cab IR with search_tones gear=cab).

Record and listen back: the plugin keeps the last few minutes of playing
(dry DI and processed). save_take writes them as a WAV take and analyzes it;
analyze_take reads any saved take (default the newest). The analysis gives
numbers (timing vs the estimated tempo, tuning/intonation in cents, picking
dynamics, notes and key, levels, noise, tone balance) plus hints: use them to
coach the player with concrete, kind, prioritized advice (2-4 things to work
on, and what went well), not a dump of the numbers. A tone hint can be acted
on directly with set_block / set_faceplate.
"""

# httpx logs every request at INFO; keep stderr for real problems.
logging.getLogger("httpx").setLevel(logging.WARNING)

mcp = MCPServer("tone3000", instructions=INSTRUCTIONS)
api = Tone3000Api.from_env()
bridge = BridgeClient()


def _fail(e: Exception) -> dict:
    return {"ok": False, "error": str(e)}


# ---------------------------------------------------------------------------
# Catalog
# ---------------------------------------------------------------------------


@mcp.tool()
async def search_tones(
    query: str = "",
    gear: list[str] | None = None,
    format: Literal["nam", "ir"] | None = None,
    sort: Literal["best-match", "trending", "downloads-all-time", "newest", "oldest"] | None = None,
    tags: list[str] | None = None,
    makes: list[str] | None = None,
    creators: list[str] | None = None,
    calibrated: bool = False,
    verified: bool = False,
    limit: int = 10,
    page: int = 1,
) -> dict:
    """Search the TONE3000 catalog.

    query: free text (amp/pedal name, style, artist sound...).
    gear: any of amp-cab, amp, cab, pedal, outboard, space, experimental.
    format: "nam" for neural captures, "ir" for impulse responses.
    NAM results are restricted to A2 models, the only ones the plugin loads.
    Returns compact cards; use get_tone for a tone's model variants.
    """
    bad = [g for g in gear or [] if g not in GEARS]
    if bad:
        return _fail(ValueError(f"unknown gear {bad}; use {list(GEARS)}"))
    try:
        payload = await api.search_tones(
            query,
            gears=gear,
            format=format,
            sort=sort or ("best-match" if query.strip() else "trending"),
            tags=tags,
            makes=makes,
            creators=creators,
            calibrated=calibrated,
            verified=verified,
            page=page,
            page_size=limit,
        )
    except ApiError as e:
        return _fail(e)
    return {
        "ok": True,
        "total": payload.get("total"),
        "page": payload.get("page"),
        "total_pages": payload.get("total_pages"),
        "tones": [rig.tone_card(t) for t in payload.get("data", [])],
    }


@mcp.tool()
async def trending_tones(gear: str | None = None) -> dict:
    """The TONE3000 homepage's trending tones (top 10), optionally for one gear type."""
    try:
        payload = await api.trending(gear)
    except ApiError as e:
        return _fail(e)
    return {"ok": True, "tones": [rig.tone_card(t) for t in payload.get("data", [])]}


@mcp.tool()
async def my_tones(which: Literal["favorited", "downloaded", "created"] = "favorited", query: str = "") -> dict:
    """Tones from the signed-in account: favorites, recently used, or created by you.
    Needs T3K_API_KEY."""
    try:
        payload = await api.profile_tones(which, query)
    except (ApiError, ValueError) as e:
        return _fail(e)
    return {"ok": True, "tones": [rig.tone_card(t) for t in payload.get("data", [])]}


@mcp.tool()
async def get_tone(tone_id: int) -> dict:
    """A tone's details (full description, creator notes) and its loadable
    model variants (for NAM: A2 only), each with model_id and name."""
    try:
        tone = await api.get_tone(tone_id)
        fmt = (tone.get("format") or tone.get("platform") or "").lower()
        models = await api.list_models(tone_id, nam=fmt == "nam")
    except ApiError as e:
        return _fail(e)
    card = rig.tone_card(tone, description_chars=4000)
    card["models"] = [rig.model_card(m) for m in models]
    return {"ok": True, "tone": card}


# ---------------------------------------------------------------------------
# Plugin
# ---------------------------------------------------------------------------


@mcp.tool()
async def list_plugin_instances() -> dict:
    """Running TONE3000 plugin instances (Standalone, or one per DAW track).
    Pass `port` to the other tools to pick one; by default the most recently
    started is used."""
    out = []
    for inst, status in await bridge.live_instances():
        summary = rig.rig_summary(status)
        tones = [b.get("title") for lane in summary["lanes"].values() for b in lane if b.get("kind") == "tone"]
        out.append({"port": inst.port, "where": inst.label, "started": inst.started, "tones": tones})
    return {"ok": True, "instances": out}


@mcp.tool()
async def get_current_rig(port: int | None = None, raw: bool = False) -> dict:
    """The plugin's current signal chain: lanes (left; right/head/tail in
    stereo), each block's id, tone, model, load status, gains (dB), mix and
    active EQ bands, empty slots (insert_id), and the faceplate parameters.
    raw=True returns the plugin's full payload instead."""
    try:
        status = await bridge.call("GET", "/status", port=port)
    except BridgeError as e:
        return _fail(e)
    if raw:
        return status
    return {"ok": True, **rig.rig_summary(status)}


async def _wait_for_block(block_id: str, port: int | None, timeout_s: float = 30.0) -> dict:
    deadline = asyncio.get_running_loop().time() + timeout_s
    view: dict = {}
    while True:
        status = await bridge.call("GET", "/status", port=port)
        item = rig.find_block(status, block_id)
        if item is None:
            return {"status": "gone"}
        view = rig.block_view(item, "", 0)
        if view.get("status") != "loading" or asyncio.get_running_loop().time() >= deadline:
            return view
        await asyncio.sleep(0.5)


@mcp.tool()
async def load_tone(
    tone_id: int,
    model_id: int | None = None,
    model_name: str | None = None,
    target_insert_id: str | None = None,
    replace_block_id: str | None = None,
    side: Literal["left", "right"] | None = None,
    port: int | None = None,
    wait: bool = True,
) -> dict:
    """Load a TONE3000 tone into the running plugin.

    model_id / model_name pick the variant (see get_tone); default the first.
    replace_block_id swaps the tone of an existing block in place (keeps its
    position, gains and EQ). Otherwise the tone lands in target_insert_id
    (an empty slot from get_current_rig) or, if omitted, the first empty
    slot of the active lane (`side` in stereo). With wait=True the call
    returns once the model has downloaded and loaded (or failed).
    """
    try:
        tone = await api.get_tone(tone_id)
        fmt = (tone.get("format") or tone.get("platform") or "").lower()
        if fmt not in ("nam", "ir"):
            return _fail(ValueError(f"format {fmt!r} does not load in the plugin (NAM and IR only)"))
        models = await api.list_models(tone_id, nam=fmt == "nam")
        model = rig.pick_model(models, model_id, model_name)
    except (ApiError, ValueError) as e:
        return _fail(e)

    payload: dict[str, Any] = {"tone": {**tone, "models": [model]}}
    if replace_block_id:
        payload["replace_block_id"] = replace_block_id
    if target_insert_id:
        payload["target_insert_id"] = target_insert_id
    if side:
        payload["side"] = side
    if api.token:
        # Used only if the plugin holds no session token of its own.
        payload["access_token"] = api.token
    try:
        result = await bridge.call("POST", "/load-tone", payload, port=port)
        block_id = result["block_id"]
        out = {"ok": True, "block_id": block_id, "tone": tone.get("title"), "model": model.get("name")}
        if wait:
            state = await _wait_for_block(block_id, port)
            out["status"] = state.get("status")
            if state.get("status") == "load_failed":
                out["ok"] = False
                out["error"] = (
                    "The plugin could not download the model. Sign in to TONE3000 in the plugin, "
                    "or set T3K_API_KEY for this MCP server."
                )
        return out
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def load_local_file(path: str, target_insert_id: str | None = None, port: int | None = None) -> dict:
    """Load a local .nam (A2) or IR .wav file, or a folder of them (one
    block, one model per file), into the running plugin. `path` is on the
    machine running the plugin."""
    try:
        result = await bridge.call(
            "POST", "/load-local", {"path": str(Path(path).expanduser()), "target_insert_id": target_insert_id or ""},
            port=port,
        )
        return {"ok": True, "block_id": result.get("block_id")}
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def set_block(
    block_id: str,
    enabled: bool | None = None,
    input_gain_db: float | None = None,
    output_gain_db: float | None = None,
    mix_percent: float | None = None,
    normalize: bool | None = None,
    nam_size: float | None = None,
    eq_enabled: bool | None = None,
    eq_pre: bool | None = None,
    eq_reset: bool = False,
    eq_bands: list[dict] | None = None,
    port: int | None = None,
) -> dict:
    """Adjust one chain block (ids from get_current_rig).

    enabled: bypass (False) or engage. input/output gain in dB (-24..+24, 0 = unity;
    input gain drives a NAM amp/pedal harder). mix_percent: wet/dry 0..100.
    normalize: loudness normalization. nam_size: NAM A2 size 0 (lite) .. 1 (full).
    EQ (6 bands; band 0 low cut, 1 low shelf, 2-3 bells, 4 high shelf, 5 high cut):
    eq_bands = [{"index": 2, "type": "bell", "freqHz": 800, "gainDb": -3, "q": 1.0}, ...];
    types: lowcut, lowshelf, bell, highshelf, highcut. eq_pre puts the EQ before the model.
    """
    block: dict[str, Any] = {"block_id": block_id}
    if enabled is not None:
        block["enabled"] = enabled
    if normalize is not None:
        block["normalize"] = normalize
    if input_gain_db is not None:
        block["inputGain"] = rig.gain_db_to_norm(input_gain_db)
    if output_gain_db is not None:
        block["outputGain"] = rig.gain_db_to_norm(output_gain_db)
    if mix_percent is not None:
        block["mix"] = max(0.0, min(1.0, mix_percent / 100.0))
    if nam_size is not None:
        block["slimSize"] = max(0.0, min(1.0, nam_size))
    eq: dict[str, Any] = {}
    if eq_reset:
        eq["reset"] = True
    if eq_enabled is not None:
        eq["enabled"] = eq_enabled
    if eq_pre is not None:
        eq["pre"] = eq_pre
    if eq_bands:
        eq["bands"] = eq_bands
    if eq:
        block["eq"] = eq
    try:
        return await bridge.call("POST", "/set-params", {"blocks": [block]}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def set_faceplate(params: dict[str, float | bool], port: int | None = None) -> dict:
    """Set global plugin parameters in their own units, by id (see the
    `faceplate` section of get_current_rig). Common ones: gateEnabled (bool),
    gateThreshold (dB, -100..0), toneEqEnabled (bool), toneBass / toneMid /
    toneTreble (0..10), inputLevel / outputLevel (0..1, 0.5 = unity),
    spreadEnabled (bool), osEnabled (bool, oversampling)."""
    try:
        return await bridge.call("POST", "/set-params", {"params": params}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def night_mode(
    enabled: bool = True,
    ceiling_db: float | None = None,
    squash: float | None = None,
    headphone: bool | None = None,
    port: int | None = None,
) -> dict:
    """Night mode: play on headphones at midnight without surprises. The last
    stage of the plugin: headphone voicing (crossfeed so hard-panned stereo
    chains do not tire the ears, and a gentle -3 dB treble shelf at 6 kHz),
    a soft compressor that evens out pick attacks, and a peak limiter whose
    ceiling the output can never cross, whatever the output knob says.

    enabled: turn it on/off. ceiling_db: the hard output ceiling in dBFS,
    -40..-6 (default -18; -24 or lower is very quiet). squash: compression
    amount 0..1 (0 = limiter only, 0.5 default, 1 = heavy). headphone:
    crossfeed + treble softening (default on). Omitted settings are kept.

    It is not stored in presets, so it stays on while presets change. The
    reply says whether every chain lane goes through a cab: an amp head
    without a cab IR sounds harsh on headphones, so add one (search_tones with
    gear=["cab"]) when `lanes_without_cab` is not empty."""
    body: dict[str, Any] = {"enabled": enabled}
    if ceiling_db is not None:
        body["ceiling_db"] = ceiling_db
    if squash is not None:
        body["squash"] = squash
    if headphone is not None:
        body["headphone"] = headphone
    try:
        out = await bridge.call("POST", "/night-mode", body, port=port)
        if not out.get("ok", True):
            return out
        status = await bridge.call("GET", "/status", port=port)
    except BridgeError as e:
        return _fail(e)
    result = {"ok": True, "night_mode": out.get("night"), **rig.cab_check(rig.rig_summary(status))}
    if enabled and result["lanes_without_cab"]:
        result["advice"] = (
            "No cab in lane(s) " + ", ".join(result["lanes_without_cab"]) + ": on headphones an amp "
            "without a cabinet sounds fizzy. Load a cab IR after the amp (search_tones gear=['cab'])."
        )
    return result


@mcp.tool()
async def set_stereo(enabled: bool, port: int | None = None) -> dict:
    """Switch between a mono chain and two side-by-side stereo chains (left/right)."""
    try:
        return await bridge.call("POST", "/set-params", {"stereo": enabled}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def remove_block(block_id: str, port: int | None = None) -> dict:
    """Remove a block from the chain."""
    try:
        return await bridge.call("POST", "/remove-block", {"block_id": block_id}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def undo(port: int | None = None) -> dict:
    """Undo the last chain edit (tone loads, params, EQ, presets)."""
    try:
        return await bridge.call("POST", "/undo", {}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def redo(port: int | None = None) -> dict:
    """Redo the last undone chain edit."""
    try:
        return await bridge.call("POST", "/redo", {}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def save_preset(name: str, port: int | None = None) -> dict:
    """Save the current rig (chain with embedded models, so it loads offline,
    plus faceplate settings) as a .t3kpreset in the plugin's presets folder."""
    try:
        return await bridge.call("POST", "/save-preset", {"name": name}, port=port)
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def list_presets(port: int | None = None) -> dict:
    """The plugin's presets (factory and user), with ids for load_preset."""
    try:
        return {"ok": True, **(await bridge.call("GET", "/presets", port=port))}
    except BridgeError as e:
        return _fail(e)


@mcp.tool()
async def load_preset(preset_id: str, port: int | None = None) -> dict:
    """Load a preset by id (from list_presets). Undoable."""
    try:
        return await bridge.call("POST", "/load-preset", {"id": preset_id}, port=port)
    except BridgeError as e:
        return _fail(e)


# ---------------------------------------------------------------------------
# Song tone matching
# ---------------------------------------------------------------------------


class RigComponent(BaseModel):
    """One piece of the reference rig, in the guitarist's own gear terms."""

    role: Literal["pedal", "outboard", "amp", "amp-cab", "cab", "space"] = Field(
        description="pedal = drive/fuzz/boost/compressor; amp = head or combo (a full-rig amp-cab "
        "capture also qualifies); amp-cab = amp with its cab; cab = cabinet IR; space = room IR. "
        "Delay, modulation and reverb pedals are not capturable: leave them out."
    )
    gear_name: str = Field(description="The real gear, e.g. 'Electro-Harmonix Big Muff Pi', 'Hiwatt DR103', '4x12 Greenback'.")
    queries: list[str] = Field(default_factory=list, description="Extra catalog search terms, most specific first.")
    variant_hint: str | None = Field(None, description="Model variant to prefer, e.g. 'lead', 'crunch gain 6', 'boosted'.")
    tone_id: int | None = Field(None, description="Use this exact catalog tone instead of searching.")
    input_gain_db: float | None = Field(None, description="Block input gain in dB (drive into the model).")
    output_gain_db: float | None = Field(None, description="Block output gain in dB (level).")
    mix_percent: float | None = None
    eq_bands: list[dict] | None = Field(
        None, description='Block EQ bands, e.g. [{"index": 2, "type": "bell", "freqHz": 800, "gainDb": 2, "q": 1}]; '
        "bands 0 lowcut, 1 lowshelf, 2-3 bell, 4 highshelf, 5 highcut."
    )
    optional: bool = Field(False, description="Skip silently if nothing fits in the catalog.")


_ROLE_SEARCH: dict[str, tuple[list[str], str | None]] = {
    # role -> (gears to search, format)
    "pedal": (["pedal"], "nam"),
    "outboard": (["outboard", "pedal"], "nam"),
    "amp": (["amp", "amp-cab"], "nam"),
    "amp-cab": (["amp-cab", "amp"], "nam"),
    "cab": (["cab"], None),
    "space": (["space"], None),
}


async def _find_component(c: RigComponent, prefer_gear: str | None = None) -> dict:
    """Search the catalog for one rig piece and pick tone + model variant."""
    gears, fmt = _ROLE_SEARCH[c.role]
    wanted = " ".join([c.gear_name, *c.queries])
    cards: dict[int, dict] = {}
    errors: list[str] = []
    if c.tone_id is not None:
        cards[c.tone_id] = rig.tone_card(await api.get_tone(c.tone_id))
        cards[c.tone_id]["_score"] = 99.0
    else:
        for q in songmatch.expand_queries(c.gear_name, c.queries):
            try:
                payload = await api.search_tones(q, gears=gears, format=fmt, sort="best-match", page_size=10)
            except ApiError as e:
                errors.append(str(e))
                if "429" in str(e) or "401" in str(e) or "not reachable" in str(e):
                    break
                continue
            for t in payload.get("data", []):
                card = rig.tone_card(t)
                if card.get("tone_id") is None or card["tone_id"] in cards:
                    continue
                card["_score"] = songmatch.score_tone(card, wanted, gear=prefer_gear or c.role)
                cards[card["tone_id"]] = card
            # A title that names the gear outright is good enough: save the
            # rate limit for the other pieces.
            if cards and max(x["_score"] for x in cards.values()) >= 3.0:
                break

    ranked = sorted(cards.values(), key=lambda x: x["_score"], reverse=True)
    for card in ranked[:3]:
        try:
            tone = await api.get_tone(card["tone_id"])
            tfmt = (tone.get("format") or tone.get("platform") or "").lower()
            if tfmt not in ("nam", "ir"):
                continue
            models = await api.list_models(card["tone_id"], nam=tfmt == "nam")
        except ApiError as e:
            errors.append(str(e))
            continue
        if not models:
            continue
        model = songmatch.pick_variant(models, c.variant_hint) or models[0]
        return {
            "found": True,
            "tone": tone,
            "model": model,
            "chosen": {
                "tone_id": card["tone_id"],
                "title": tone.get("title"),
                "creator": card.get("creator"),
                "gear": tone.get("gear"),
                "format": tfmt,
                "url": card.get("url"),
                "model": model.get("name"),
                "model_id": model.get("id"),
                "other_variants": [m.get("name") for m in models if m is not model][:12],
                "match_score": card["_score"],
            },
            "alternatives": [
                {"tone_id": x["tone_id"], "title": x.get("title"), "creator": x.get("creator"), "match_score": x["_score"]}
                for x in ranked if x["tone_id"] != card["tone_id"]
            ][:3],
        }
    return {"found": False, "errors": errors[:3], "alternatives": []}


def _first_free_slot_after(status: dict, after_block_id: str | None) -> str | None:
    """The first empty slot of the main lane after a block (or the lane's
    first one), so pieces land in signal order whatever else is there."""
    lane = (status.get("chain") or {}).get("chain") or []
    start = 0
    if after_block_id:
        for i, it in enumerate(lane):
            if it.get("blockId") == after_block_id:
                start = i + 1
    for it in lane[start:]:
        if it.get("kind") == "insert":
            return it.get("blockId")
    return None


@mcp.tool()
async def match_song_tone(
    song: str,
    components: list[RigComponent],
    artist: str | None = None,
    part: str | None = None,
    reference_pickup: str | None = None,
    guitar: str | None = None,
    tone_eq_bands: list[dict] | None = None,
    gate_threshold_db: float | None = None,
    replace_chain: bool = True,
    dry_run: bool = False,
    preset_name: str | None = None,
    port: int | None = None,
) -> dict:
    """Rebuild a song's guitar tone in the plugin from its reference rig.

    You (the model) supply the rig the guitarist used for that part:
    `components` in any order (pedals, amp, cab, room; skip delay/modulation/
    reverb, which NAM cannot capture) and `reference_pickup` (e.g. 'neck
    single', 'bridge humbucker'). This tool searches TONE3000 for each piece
    (NAM A2 only), picks the best-matching tone and variant, and, unless
    dry_run, clears the chain (replace_chain), loads the pieces in signal
    order, applies gains/EQ, and compensates for the player's `guitar`
    (e.g. 'Strat HSS'; default: env T3K_GUITAR) with a pre-EQ and input trim
    on the first block when its pickups differ from the reference.
    tone_eq_bands goes on the last block (post EQ) for the overall voicing.
    gate_threshold_db turns the noise gate on. preset_name saves the result.
    Everything is undoable. Returns what was chosen, alternatives, and which
    pickup to play.
    """
    player = songmatch.parse_guitar(guitar or os.environ.get("T3K_GUITAR"))
    pickup = songmatch.plan_pickup(player, reference_pickup)
    out: dict[str, Any] = {
        "ok": True,
        "song": song,
        "artist": artist,
        "part": part,
        "guitar": player.label if player else None,
        "pickup": pickup.as_dict(),
        "pieces": [],
        "warnings": [],
    }

    # 1. Search every piece.
    found: list[tuple[RigComponent, dict, dict]] = []
    # Without a cab in the rig, an amp is best matched by a full-rig capture.
    has_cab = any(c.role == "cab" for c in components)
    for c in songmatch.order_components(components):
        res = await _find_component(c, prefer_gear="amp-cab" if c.role == "amp" and not has_cab else None)
        piece = {"role": c.role, "gear_name": c.gear_name}
        if res["found"]:
            piece.update(chosen=res["chosen"], alternatives=res["alternatives"])
            found.append((c, res, piece))
        else:
            piece["skipped"] = "nothing suitable in the catalog" + (f" ({'; '.join(res['errors'])})" if res["errors"] else "")
            if not c.optional:
                out["warnings"].append(f"{c.gear_name}: not found; try other search terms or a tone_id.")
        out["pieces"].append(piece)

    # A full-rig capture already has its cab.
    has_full_rig = any(r["chosen"]["gear"] == "amp-cab" for c, r, _ in found if c.role in ("amp", "amp-cab"))
    if has_full_rig:
        for entry in [e for e in found if e[0].role == "cab"]:
            found.remove(entry)
            entry[2]["skipped"] = "the amp capture already includes a cab"
    elif any(r["chosen"]["gear"] == "amp" for _, r, _ in found) and not any(c.role == "cab" for c, _, _ in found):
        out["warnings"].append("Amp head without a cab: add a cab component or it will sound harsh.")

    if not found:
        out["ok"] = False
        out["error"] = "No piece of the rig was found on TONE3000."
        return out
    if dry_run:
        out["dry_run"] = True
        return out

    # 2. Build the chain.
    try:
        status = await bridge.call("GET", "/status", port=port)
        chain = status.get("chain") or {}
        if replace_chain:
            if chain.get("stereoEnabled"):
                await bridge.call("POST", "/set-params", {"stereo": False}, port=port)
                out["warnings"].append("Stereo chains switched off: the rig is mono.")
                status = await bridge.call("GET", "/status", port=port)
                chain = status.get("chain") or {}
            for key, _ in rig.LANES:
                for it in chain.get(key) or []:
                    if it.get("kind") == "tone":
                        await bridge.call("POST", "/remove-block", {"block_id": it["blockId"]}, port=port)

        loaded: list[tuple[RigComponent, dict, str]] = []
        prev: str | None = None
        for c, r, piece in found:
            status = await bridge.call("GET", "/status", port=port)
            payload: dict[str, Any] = {"tone": {**r["tone"], "models": [r["model"]]}}
            slot = _first_free_slot_after(status, prev)
            if slot:
                payload["target_insert_id"] = slot
            if api.token:
                payload["access_token"] = api.token
            res = await bridge.call("POST", "/load-tone", payload, port=port)
            prev = res["block_id"]
            loaded.append((c, piece, prev))

        # 3. Wait for downloads, then gains and EQ.
        for i, (c, piece, block_id) in enumerate(loaded):
            piece["block_id"] = block_id
            state = await _wait_for_block(block_id, port, timeout_s=45.0)
            piece["status"] = state.get("status")
            if state.get("status") == "load_failed":
                out["warnings"].append(f"{c.gear_name}: download failed (sign in to TONE3000 in the plugin or set T3K_API_KEY).")

            block: dict[str, Any] = {"block_id": block_id}
            in_db = c.input_gain_db or 0.0
            bands: list[dict] = list(c.eq_bands or [])
            pre = None
            if i == 0 and pickup.bands:
                in_db += pickup.input_gain_db
                bands = songmatch.merge_bands(pickup.bands, bands)
                pre = True
            if i == len(loaded) - 1 and tone_eq_bands:
                if pre:
                    out["warnings"].append("Single-block rig: tone EQ merged into the pickup pre-EQ.")
                bands = songmatch.merge_bands(bands, tone_eq_bands)
            if in_db:
                block["inputGain"] = rig.gain_db_to_norm(in_db)
            if c.output_gain_db is not None:
                block["outputGain"] = rig.gain_db_to_norm(c.output_gain_db)
            if c.mix_percent is not None:
                block["mix"] = max(0.0, min(1.0, c.mix_percent / 100.0))
            if bands:
                block["eq"] = {"enabled": True, "bands": bands, **({"pre": True} if pre else {})}
            if len(block) > 1:
                res = await bridge.call("POST", "/set-params", {"blocks": [block]}, port=port)
                if res.get("failed"):
                    out["warnings"].append(f"{c.gear_name}: some settings were not applied: {res['failed']}")
                piece["settings"] = {k: v for k, v in {
                    "input_gain_db": round(in_db, 2) or None,
                    "output_gain_db": c.output_gain_db,
                    "mix_percent": c.mix_percent,
                    "eq_pre": pre,
                    "eq_bands": bands or None,
                }.items() if v is not None}

        if gate_threshold_db is not None:
            await bridge.call(
                "POST", "/set-params",
                {"params": {"gateEnabled": True, "gateThreshold": max(-100.0, min(0.0, gate_threshold_db))}},
                port=port,
            )
        if preset_name:
            saved = await bridge.call("POST", "/save-preset", {"name": preset_name}, port=port)
            out["preset"] = saved.get("preset")
    except BridgeError as e:
        out["ok"] = False
        out["error"] = str(e)
    return out


@mcp.prompt(title="Match a song's guitar tone")
def song_tone(song: str, artist: str = "", part: str = "", guitar: str = "") -> str:
    """Rebuild the guitar sound of a song in the TONE3000 plugin."""
    who = f" by {artist}" if artist else ""
    which = f", the {part}" if part else ""
    mine = guitar or os.environ.get("T3K_GUITAR") or "(ask me which guitar I play, if you need it)"
    return f"""I want the guitar tone of "{song}"{who}{which} in my TONE3000 plugin. My guitar: {mine}.

1. From what you know, work out the reference rig for that exact part: the
   guitar and pickup used (position and type), drive/fuzz/boost pedals, the
   amp (and its channel/gain), the cab and speakers. Say how sure you are;
   if sources disagree, pick the most documented setup. Skip delay,
   modulation and reverb: NAM captures cannot reproduce them, but name the
   settings so I can add them elsewhere.
2. Call match_song_tone with dry_run=true, the rig as components (with good
   search terms and a variant_hint for gain/channel), reference_pickup,
   sensible input/output gains, a gate threshold for high-gain tones, and a
   tone_eq_bands voicing if the record calls for it.
3. Show me the plan in a few lines: what was found for each piece, which
   pickup to play, what is missing. If a piece matched poorly, search_tones
   for better candidates and pass tone_id.
4. Then call match_song_tone again without dry_run to load it, check
   get_current_rig, and tell me what to play and what to tweak by ear
   (gain, EQ) — then offer to save it as a preset named after the song.
"""


# Quick snapshots
# ---------------------------------------------------------------------------


async def _snapshot_call(action: str, slot: int | str, port: int | None, name: str | None = None) -> dict:
    try:
        current = None
        if not (isinstance(slot, int) or str(slot).strip().isdigit()):
            current = (await bridge.call("GET", "/snapshots", port=port)).get("snapshots")
        n = rig.resolve_snapshot_slot(slot, current)
        body: dict[str, Any] = {"slot": n}
        if name:
            body["name"] = name
        out = await bridge.call("POST", f"/snapshot/{action}", body, port=port)
    except (BridgeError, ValueError) as e:
        return _fail(e)
    result = {"ok": bool(out.get("ok", True)), "slot": n, "snapshots": rig.snapshot_view(out.get("snapshots"))}
    if "error" in out:
        result["error"] = out["error"]
    return result


@mcp.tool()
async def list_snapshots(port: int | None = None) -> dict:
    """The plugin's four quick snapshot slots (1..4): name, whether it holds
    a rig, the preset it was taken from, and which slot is active."""
    try:
        out = await bridge.call("GET", "/snapshots", port=port)
    except BridgeError as e:
        return _fail(e)
    return {"ok": True, **(rig.snapshot_view(out.get("snapshots")) or {})}


@mcp.tool()
async def save_snapshot(slot: int | str, name: str | None = None, port: int | None = None) -> dict:
    """Store the current rig (chain with models + faceplate) in a quick
    snapshot slot, replacing what it held. slot: 1..4 or a slot name
    ("Clean", "Crunch", "Lead", "Ambient" by default). name renames the slot.
    Snapshots are saved with the DAW project / standalone session."""
    return await _snapshot_call("save", slot, port, name)


@mcp.tool()
async def recall_snapshot(slot: int | str, port: int | None = None) -> dict:
    """Switch the plugin to a quick snapshot (gapless, undoable). slot: 1..4
    or its name (e.g. "Lead")."""
    return await _snapshot_call("recall", slot, port)


@mcp.tool()
async def rename_snapshot(slot: int | str, name: str, port: int | None = None) -> dict:
    """Rename a quick snapshot slot (1..4 or its current name)."""
    return await _snapshot_call("rename", slot, port, name)


@mcp.tool()
async def clear_snapshot(slot: int | str, port: int | None = None) -> dict:
    """Empty a quick snapshot slot (1..4 or its name)."""
    return await _snapshot_call("clear", slot, port)


# ---------------------------------------------------------------------------
# Takes (record and listen back)
# ---------------------------------------------------------------------------


def _analysis(item: dict) -> dict:
    take = takes.load_take(item["wav"], item.get("di_wav"))
    return takes.analyze(take)


async def _find_take(take: str | None, port: int | None) -> dict:
    """A take entry by id, by path, or the newest one."""
    if take and take.lower().endswith(".wav") and Path(take).expanduser().exists():
        wav = Path(take).expanduser()
        if wav.stem.endswith(takes.DI_SUFFIX):
            wav = wav.with_name(wav.stem[: -len(takes.DI_SUFFIX)] + ".wav")
        di = wav.with_name(wav.stem + takes.DI_SUFFIX + ".wav")
        return {"id": wav.stem, "wav": str(wav), "di_wav": str(di) if di.exists() else None}
    try:
        listing = (await bridge.call("GET", "/takes", port=port)).get("takes") or []
    except BridgeError:
        listing = takes.list_local_takes()
    if not listing:
        raise ValueError(f"no saved takes (folder: {takes.takes_dir()})")
    if not take:
        return listing[0]
    for item in listing:
        if item.get("id") == take:
            return item
    for item in listing:
        if take.lower() in str(item.get("id", "")).lower():
            return item
    raise ValueError(f"no take matching {take!r}; recent: {[i.get('id') for i in listing[:10]]}")


@mcp.tool()
async def save_take(
    seconds: float = 120,
    name: str | None = None,
    analyze: bool = True,
    port: int | None = None,
) -> dict:
    """Save what the player just played as a take (record and listen back).

    The plugin always keeps the last few minutes (see set_take_recorder);
    this writes the newest `seconds` of it (silence at the ends trimmed) as
    <Documents>/TONE3000/Takes/<date time> <name>.wav (processed, stereo)
    plus a ' DI.wav' (dry guitar) and a .json with the rig. With analyze=True
    the result includes the take's analysis (see analyze_take).
    """
    try:
        saved = await bridge.call("POST", "/takes/save", {"seconds": seconds, "name": name or ""}, port=port)
    except BridgeError as e:
        return _fail(e)
    out = {k: saved.get(k) for k in ("ok", "id", "seconds", "wav", "di_wav", "peak_db", "di_peak_db")}
    if analyze:
        try:
            out["analysis"] = await asyncio.to_thread(_analysis, saved)
        except (OSError, ValueError) as e:
            out["analysis_error"] = str(e)
    return out


@mcp.tool()
async def list_takes(limit: int = 20, port: int | None = None) -> dict:
    """Saved takes, newest first (id, length, date, rig, files), and the
    recorder's state (on/off, how many minutes it keeps, how much is buffered).
    Works without a running plugin (reads the takes folder)."""
    recorder = None
    try:
        payload = await bridge.call("GET", "/takes", port=port)
        listing, recorder = payload.get("takes") or [], payload.get("recorder")
    except BridgeError:
        listing = takes.list_local_takes(limit=limit)
    return {
        "ok": True,
        "recorder": recorder,
        "folder": (recorder or {}).get("folder") or str(takes.takes_dir()),
        "takes": [takes.take_card(t) for t in listing[:limit]],
    }


@mcp.tool()
async def analyze_take(take: str | None = None, port: int | None = None) -> dict:
    """Analyze a saved take: `take` is an id from list_takes (or part of
    it, e.g. a name), a path to a .wav, or omitted for the newest.

    Returns timing (estimated bpm, how far notes land from the beat, tempo
    drift), pitch (detected notes, key guess, overall tuning offset and
    intonation in cents; single notes only, chords are skipped), dynamics
    (pick attack evenness), levels (input/output peaks, clipping, noise
    between phrases), tone (energy per frequency band) and `hints`. Read
    `caveats` before trusting a number.
    """
    try:
        item = await _find_take(take, port)
        result = await asyncio.to_thread(_analysis, item)
    except (OSError, ValueError) as e:
        return _fail(e)
    return {"ok": True, "id": item.get("id"), "wav": item.get("wav"), **result}


@mcp.tool()
async def set_take_recorder(
    enabled: bool | None = None,
    minutes: float | None = None,
    port: int | None = None,
) -> dict:
    """Turn the always-on take recorder on/off or set how many minutes it
    keeps (0.2-10; default 3). On by default in the Standalone app, off in a
    DAW. It only keeps what is played after it is on; resizing clears it.
    Memory: about 35 MB per minute at 48 kHz."""
    body: dict[str, Any] = {}
    if enabled is not None:
        body["enabled"] = enabled
    if minutes is not None:
        body["seconds"] = max(10.0, min(600.0, minutes * 60.0))
    try:
        return await bridge.call("POST", "/recorder", body, port=port)
    except BridgeError as e:
        return _fail(e)


# ---------------------------------------------------------------------------
# Offline
# ---------------------------------------------------------------------------


def _safe_filename(name: str) -> str:
    return re.sub(r"[^\w.\- ]+", "_", name).strip() or "model"


@mcp.tool()
async def download_tone(
    tone_id: int,
    dest_dir: str,
    model_id: int | None = None,
    model_name: str | None = None,
    all_models: bool = False,
) -> dict:
    """Download a tone's model file(s) (.nam or .wav) into dest_dir, without
    the plugin. Needs T3K_API_KEY. The files can then be loaded with
    load_local_file or dragged into any NAM/IR loader."""
    try:
        tone = await api.get_tone(tone_id)
        fmt = (tone.get("format") or tone.get("platform") or "").lower()
        models = await api.list_models(tone_id, nam=fmt == "nam")
        chosen = models if all_models else [rig.pick_model(models, model_id, model_name)]
        ext = ".nam" if fmt == "nam" else ".wav"
        folder = Path(dest_dir).expanduser() / _safe_filename(tone.get("title") or str(tone_id))
        folder.mkdir(parents=True, exist_ok=True)
        files = []
        for m in chosen:
            data = await api.download(m["model_url"])
            target = folder / (_safe_filename(m.get("name") or str(m["id"])) + ext)
            target.write_bytes(data)
            files.append(str(target))
    except (ApiError, ValueError, OSError) as e:
        return _fail(e)
    return {"ok": True, "folder": str(folder), "files": files}


# Daily practice routines (tools in practice.py).
practice.register(mcp, api, bridge, load_tone)


# ---------------------------------------------------------------------------
# Practice diary
# ---------------------------------------------------------------------------


@mcp.tool()
async def practice_stats(period: Literal["today", "week", "month", "year", "all"] = "week") -> dict:
    """Practice diary stats from the plugin's playing-time log: total minutes,
    days played, sessions, streak (days in a row with 5+ minutes), minutes
    per gear type, most played tones (with variants), per-day minutes
    (week/month) and diary notes. Playing time counts only while the
    plugin hears the guitar. week = the last 7 days including today."""
    try:
        return {"ok": True, **diary.summarize(period)}
    except OSError as e:
        return _fail(e)


@mcp.tool()
async def add_practice_note(text: str, tone_id: int | None = None) -> dict:
    """Write a note in the practice diary (what you worked on, a riff, a tone
    you liked...). tone_id links it to a TONE3000 tone."""
    if not text.strip():
        return _fail(ValueError("empty note"))
    try:
        return {"ok": True, "note": diary.add_note(text, tone_id)}
    except OSError as e:
        return _fail(e)


@mcp.tool()
async def tone_of_the_day(gear: str | None = None, new_pick: bool = False) -> dict:
    """Today's tone to discover: a trending TONE3000 tone you have never
    played (per the diary) and that was never suggested before, of a gear
    type that changes day by day and steps away from what you play most.
    The same tone is returned all day; new_pick=True draws another one,
    gear forces a gear type. Load it with load_tone(tone_id)."""
    if gear is not None and gear not in GEARS:
        return _fail(ValueError(f"unknown gear {gear!r}; use {list(GEARS)}"))
    today = diary._now().date()
    key = today.isoformat()
    past = diary.load_suggestions()
    if key in past and not new_pick and (gear is None or past[key].get("tone", {}).get("gear") == gear):
        return {"ok": True, "date": key, **past[key]}

    try:
        recent = diary.load_records(today - timedelta(days=30))
        played = diary.played_tone_ids(diary.load_records())
    except OSError as e:
        return _fail(e)
    exclude = played | {int(s["tone"]["tone_id"]) for s in past.values() if s.get("tone", {}).get("tone_id")}
    if gear:
        why = f"A {gear} you have never played."
    else:
        gear, why = diary.pick_gear(recent, today)

    pick = None
    try:
        for page in (1 + today.toordinal() % 3, 1, 2):
            payload = await api.search_tones("", gears=[gear], sort="trending", page=page, page_size=25)
            pick = diary.choose(payload.get("data", []), exclude, today)
            if pick:
                break
        if pick is None:
            pick = diary.choose((await api.trending()).get("data", []), exclude, today)
            why = "A trending tone you have never played."
    except ApiError as e:
        return _fail(e)
    if pick is None:
        return _fail(RuntimeError("no new tone found: you have played or been offered every trending one"))

    suggestion = {"tone": rig.tone_card(pick), "why": why}
    try:
        diary.save_suggestion(today, suggestion)
    except OSError:
        pass  # still worth answering
    return {"ok": True, "date": key, **suggestion}


# Smart tuner tools (tuning drift, string wear): see smart_tuner.py.
smart_tuner.register(mcp, bridge)


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
