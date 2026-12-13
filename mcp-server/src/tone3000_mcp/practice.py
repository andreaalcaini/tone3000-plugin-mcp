"""MCP tools for daily practice routines (see practice_plan for the content).

Flow: plan_practice_routine builds today's routine and finds a catalog tone
for each sound; start_practice_exercise loads a step's sound into the plugin
and returns what to play; record_practice_result stores the tempo reached so
the next routine starts from there.

State lives next to the plugin's own data, in ``<app-data>/practice/``:
``state.json`` (preferences, chosen sounds, tempo progress per exercise) and
``routines/<YYYY-MM-DD>.json`` (one routine per day, with results).
"""

from __future__ import annotations

import datetime as dt
import json
import os
import tempfile
from pathlib import Path
from typing import Any, Awaitable, Callable, Literal

from . import practice_plan as plan
from . import rig
from .api import ApiError, Tone3000Api
from .bridge import BridgeClient, BridgeError, app_data_root

Category = Literal["warmup", "technique", "rhythm", "lead", "improv"]
SoundKey = Literal["clean", "edge", "crunch", "lead"]
Level = Literal["principiante", "intermedio", "avanzato"]


# ---------------------------------------------------------------------------
# Storage
# ---------------------------------------------------------------------------


def practice_dir() -> Path:
    return app_data_root() / "practice"


def _read_json(path: Path, default: Any) -> Any:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return default


def _write_json(path: Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=path.name, suffix=".tmp")
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(value, f, ensure_ascii=False, indent=2)
    os.replace(tmp, path)


def load_state() -> dict[str, Any]:
    state = _read_json(practice_dir() / "state.json", {})
    state.setdefault("preferences", {})
    state.setdefault("sounds", {})
    state.setdefault("progress", {})
    return state


def save_state(state: dict[str, Any]) -> None:
    _write_json(practice_dir() / "state.json", state)


def routine_path(day: dt.date) -> Path:
    return practice_dir() / "routines" / f"{day.isoformat()}.json"


def parse_day(date: str | None) -> dt.date:
    return dt.date.fromisoformat(date) if date else dt.date.today()


# ---------------------------------------------------------------------------
# Sounds
# ---------------------------------------------------------------------------


async def resolve_sound(api: Tone3000Api, key: str) -> dict[str, Any]:
    """Find a catalog tone for a sound profile: the best A2 full-rig match
    whose variants include one named like the profile (Clean, Crunch...)."""
    s = plan.SOUNDS[key]
    payload = await api.search_tones(s.query, gears=[s.gear], format="nam", sort="best-match", page_size=10)
    tried = 0
    for t in payload.get("data", []):
        if t.get("a2_models_count") == 0:
            continue
        models = await api.list_models(t["id"], nam=True)
        model = plan.model_by_hints(models, s.model_hints)
        if model:
            return {
                "tone_id": t["id"],
                "tone_title": t.get("title"),
                "model_id": model.get("id"),
                "model_name": model.get("name"),
                "source": "search",
            }
        tried += 1
        if tried >= 3:
            break
    raise ApiError(f"no loadable tone found on TONE3000 for {s.label!r} (search {s.query!r})")


async def resolve_sounds(
    api: Tone3000Api, keys: set[str], state: dict[str, Any], refresh: bool = False
) -> dict[str, str]:
    """Fill state['sounds'] for `keys`; pinned sounds are kept even on refresh.
    Returns errors by sound key."""
    errors = {}
    for key in sorted(keys):
        current = state["sounds"].get(key)
        if current and (not refresh or current.get("source") == "pinned"):
            continue
        try:
            state["sounds"][key] = await resolve_sound(api, key)
        except (ApiError, KeyError) as e:
            errors[key] = str(e)
    return errors


# ---------------------------------------------------------------------------
# Plugin
# ---------------------------------------------------------------------------


def _tone_blocks(status: dict) -> list[dict]:
    summary = rig.rig_summary(status)
    lanes = summary["lanes"]
    order = [lanes.get(n, []) for n in ("left", "head", "right", "tail")]
    return [b for lane in order for b in lane if b.get("kind") == "tone"]


LoadTone = Callable[..., Awaitable[dict]]


async def load_sound_into_plugin(
    bridge: BridgeClient, load_tone: LoadTone, sound: dict[str, Any], key: str, port: int | None
) -> dict[str, Any]:
    """Make the plugin play `sound`: swap it into the first NAM block (keeping
    that block's place), or into the first empty slot; bypass the other tone
    blocks so only the practice sound is heard; set the noise gate."""
    status = await bridge.call("GET", "/status", port=port)
    blocks = _tone_blocks(status)
    nam_blocks = [b for b in blocks if b.get("format") == "nam"]
    target = nam_blocks[0] if nam_blocks else None
    out: dict[str, Any] = {"ok": True}

    if target and target.get("tone_id") == sound["tone_id"] and target.get("model_id") == sound.get("model_id"):
        block_id = target["block_id"]
        out["loaded"] = "already loaded"
    else:
        res = await load_tone(
            sound["tone_id"],
            model_id=sound.get("model_id"),
            replace_block_id=target["block_id"] if target else None,
            port=port,
        )
        if not res.get("ok"):
            return res
        block_id = res["block_id"]
        out["loaded"] = f"{res.get('tone')} / {res.get('model')}"

    updates: list[dict[str, Any]] = [{"block_id": block_id, "enabled": True}]
    bypassed = []
    for b in blocks:
        if b["block_id"] != block_id and b.get("enabled") is not False:
            updates.append({"block_id": b["block_id"], "enabled": False})
            bypassed.append(b.get("title"))
    gate = plan.SOUNDS[key].gate_threshold_db
    params: dict[str, Any] = {"gateEnabled": gate is not None}
    if gate is not None:
        params["gateThreshold"] = gate
    res = await bridge.call("POST", "/set-params", {"blocks": updates, "params": params}, port=port)
    out["block_id"] = block_id
    if bypassed:
        out["bypassed"] = bypassed
    if res.get("failed"):
        out["not_applied"] = res["failed"]
    return out


# ---------------------------------------------------------------------------
# Tools
# ---------------------------------------------------------------------------


def register(mcp: Any, api: Tone3000Api, bridge: BridgeClient, load_tone: LoadTone) -> None:
    def fail(e: Exception | str) -> dict:
        return {"ok": False, "error": str(e)}

    def read_routine(day: dt.date) -> dict | None:
        return _read_json(routine_path(day), None)

    @mcp.tool()
    async def plan_practice_routine(
        minutes: int | None = None,
        level: Level | None = None,
        focus: Category | None = None,
        date: str | None = None,
        new_exercises: bool = False,
        refresh_sounds: bool = False,
    ) -> dict:
        """Build the daily guitar practice routine (default 15 minutes): warm-up,
        technique, rhythm, lead/chords and free playing, each with minutes,
        metronome tempo (bpm), instructions, goal, pickup and the TONE3000
        sound to use. Exercises rotate day by day; tempos follow the player's
        progress (record_practice_result). Sounds are catalog tones found once
        and then reused (change them with pin_practice_sound).

        minutes/level/focus default to the saved preferences (15, intermedio,
        none). focus gives one section twice the time. date: YYYY-MM-DD, default
        today. new_exercises=True swaps today's exercises for others.
        refresh_sounds=True searches the catalog again for unpinned sounds.
        Saves the routine; then call start_practice_exercise(step=1).
        """
        try:
            day = parse_day(date)
        except ValueError as e:
            return fail(e)
        state = load_state()
        prefs = state["preferences"]
        lvl = level or prefs.get("level") or "intermedio"
        exclude: set[str] = set()
        if new_exercises:
            old = read_routine(day)
            exclude = {s["exercise_id"] for s in (old or {}).get("steps", [])}
        p = plan.PlanInput(
            day=day,
            minutes=minutes or prefs.get("minutes") or 15,
            level=lvl,
            focus=focus if focus is not None else prefs.get("focus"),
            progress=state["progress"],
            exclude=exclude,
        )
        routine = plan.build_routine(p)
        needed = {s["sound"]["key"] for s in routine["steps"]}
        errors = await resolve_sounds(api, needed, state, refresh=refresh_sounds)
        save_state(state)
        p.sounds = state["sounds"]
        routine = plan.build_routine(p)
        _write_json(routine_path(day), routine)
        out = {"ok": True, **routine}
        if errors:
            out["sound_errors"] = errors
            out["note"] = "Some sounds were not found on TONE3000; the routine still works, " \
                          "start_practice_exercise will retry, or use pin_practice_sound."
        return out

    @mcp.tool()
    async def get_practice_routine(date: str | None = None) -> dict:
        """The saved practice routine of a day (default today), with the steps
        already done and their results."""
        try:
            day = parse_day(date)
        except ValueError as e:
            return fail(e)
        routine = read_routine(day)
        if routine is None:
            return fail(f"no routine for {day.isoformat()}; call plan_practice_routine")
        return {"ok": True, **routine}

    @mcp.tool()
    async def start_practice_exercise(step: int, date: str | None = None, port: int | None = None) -> dict:
        """Load the sound for one step of today's routine into the running
        plugin and return what to play (instructions, bpm, minutes, pickup).
        The sound replaces the first NAM block's tone (or goes into an empty
        slot); other tone blocks are bypassed; the noise gate is set for the
        sound. All changes are undoable with undo."""
        try:
            day = parse_day(date)
        except ValueError as e:
            return fail(e)
        routine = read_routine(day)
        if routine is None:
            return fail(f"no routine for {day.isoformat()}; call plan_practice_routine first")
        entry = next((s for s in routine["steps"] if s["step"] == step), None)
        if entry is None:
            return fail(f"step {step} is not in the routine (1..{len(routine['steps'])})")
        key = entry["sound"]["key"]
        sound = entry["sound"] if entry["sound"].get("tone_id") else None
        if sound is None:
            state = load_state()
            errors = await resolve_sounds(api, {key}, state)
            if errors:
                return fail(errors[key])
            save_state(state)
            sound = plan.sound_view(key, state["sounds"][key])
            entry["sound"] = sound
            _write_json(routine_path(day), routine)
        try:
            loaded = await load_sound_into_plugin(bridge, load_tone, sound, key, port)
        except BridgeError as e:
            return fail(e)
        remaining = [s["step"] for s in routine["steps"] if not s.get("done") and s["step"] != step]
        return {**loaded, "exercise": entry, "next_steps": remaining}

    @mcp.tool()
    async def record_practice_result(
        step: int,
        bpm_reached: int | None = None,
        feel: Literal["easy", "ok", "hard"] = "ok",
        notes: str = "",
        date: str | None = None,
    ) -> dict:
        """Mark a step of the routine as done, with the tempo the player
        reached cleanly and how it felt (easy / ok / hard). The next routine
        with this exercise starts from that tempo: +6 bpm if easy, +3 if ok,
        -4 if hard."""
        try:
            day = parse_day(date)
        except ValueError as e:
            return fail(e)
        routine = read_routine(day)
        if routine is None:
            return fail(f"no routine for {day.isoformat()}")
        entry = next((s for s in routine["steps"] if s["step"] == step), None)
        if entry is None:
            return fail(f"step {step} is not in the routine")
        bpm = int(bpm_reached or entry["bpm"])
        entry["done"] = True
        entry["result"] = {"bpm": bpm, "feel": feel, "notes": notes}
        _write_json(routine_path(day), routine)
        state = load_state()
        state["progress"][entry["exercise_id"]] = {"bpm": bpm, "feel": feel, "date": day.isoformat()}
        save_state(state)
        ex = plan.EXERCISES_BY_ID.get(entry["exercise_id"])
        upcoming = plan.next_bpm(ex, routine.get("level", "intermedio"), state["progress"][entry["exercise_id"]]) if ex else bpm
        left = [s["step"] for s in routine["steps"] if not s.get("done")]
        return {"ok": True, "next_time_bpm": upcoming, "steps_left": left, "routine_done": not left}

    @mcp.tool()
    async def set_practice_preferences(
        level: Level | None = None,
        minutes: int | None = None,
        focus: Category | None = None,
        clear_focus: bool = False,
    ) -> dict:
        """Save the defaults for plan_practice_routine: level (principiante,
        intermedio, avanzato), minutes (5..60) and a focus section."""
        state = load_state()
        prefs = state["preferences"]
        if level:
            prefs["level"] = level
        if minutes:
            prefs["minutes"] = max(plan.MIN_MINUTES, min(plan.MAX_MINUTES, int(minutes)))
        if focus:
            prefs["focus"] = focus
        if clear_focus:
            prefs.pop("focus", None)
        save_state(state)
        return {"ok": True, "preferences": prefs, "sounds": {k: plan.sound_view(k, v) for k, v in state["sounds"].items()}}

    @mcp.tool()
    async def pin_practice_sound(
        sound: SoundKey,
        tone_id: int,
        model_id: int | None = None,
        model_name: str | None = None,
    ) -> dict:
        """Choose the TONE3000 tone (and variant) used for one practice sound:
        clean, edge (edge of breakup), crunch or lead. Applies to future
        routines and to today's steps not done yet."""
        try:
            tone = await api.get_tone(tone_id)
            fmt = (tone.get("format") or tone.get("platform") or "").lower()
            if fmt != "nam":
                return fail("practice sounds are NAM tones (amp or full rig), not IRs")
            models = await api.list_models(tone_id, nam=True)
            if model_id is None and model_name is None:
                model = plan.model_by_hints(models, plan.SOUNDS[sound].model_hints)
                if model is None:
                    raise ValueError("this tone has no A2 models")
            else:
                model = rig.pick_model(models, model_id, model_name)
        except (ApiError, ValueError) as e:
            return fail(e)
        state = load_state()
        state["sounds"][sound] = {
            "tone_id": tone_id,
            "tone_title": tone.get("title"),
            "model_id": model.get("id"),
            "model_name": model.get("name"),
            "source": "pinned",
        }
        save_state(state)
        day = dt.date.today()
        routine = read_routine(day)
        if routine:
            for s in routine["steps"]:
                if s["sound"]["key"] == sound and not s.get("done"):
                    s["sound"] = plan.sound_view(sound, state["sounds"][sound])
            _write_json(routine_path(day), routine)
        return {"ok": True, "sound": plan.sound_view(sound, state["sounds"][sound])}

    @mcp.prompt(title="Routine di pratica giornaliera")
    def daily_practice(minutes: str = "", focus: str = "") -> str:
        """Prepare today's guitar practice routine and guide me through it, loading the right sound for each exercise."""
        extra = []
        if minutes.strip():
            extra.append(f"durata {minutes.strip()} minuti")
        if focus.strip():
            extra.append(f"focus: {focus.strip()}")
        ask = f" ({', '.join(extra)})" if extra else ""
        return (
            f"Prepara la mia routine di chitarra di oggi{ask} con plan_practice_routine "
            "(focus accetta warmup, technique, rhythm, lead, improv). Mostrami la routine in breve: "
            "per ogni esercizio sezione, titolo, minuti, bpm e suono. Poi guidami un esercizio alla volta: "
            "carica il suono con start_practice_exercise, dimmi cosa suonare, il tempo del metronomo e il "
            "pickup da usare, e aspetta che io torni. Quando ho finito chiedimi a che bpm sono arrivato "
            "pulito e com'è andata (facile, giusto, difficile) e salvalo con record_practice_result, "
            "poi passa al prossimo. Parlami in italiano."
        )
