"""TONE3000 MCP server: search the TONE3000 catalog and drive a running
TONE3000 plugin (Standalone or inside a DAW) through its local bridge."""

from __future__ import annotations

import asyncio
import logging
import re
from pathlib import Path
from typing import Any, Literal

from mcp.server.mcpserver import MCPServer

from . import rig, takes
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
Edits are undoable with undo.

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


def main() -> None:
    mcp.run()


if __name__ == "__main__":
    main()
