# TONE3000 MCP server

Lets an AI client (Claude Desktop, Claude Code, any MCP client) search the
[TONE3000](https://www.tone3000.com) catalog of NAM captures and impulse
responses in plain language and load them straight into a running TONE3000
plugin, tweak the chain, and save the result as a `.t3kpreset`.

> "Find me a Plexi-style crunch, put a 4x12 Greenback IR after it, back the
> gain off 3 dB and save it as *Plexi crunch*."

## How it fits together

```
Claude ──stdio──▶ tone3000-mcp (this package) ──HTTPS──▶ tone3000.com/api/v1   (search, tone details)
                         │
                         └──HTTP 127.0.0.1:43000+──▶ TONE3000 plugin (McpBridge)  (load, params, presets)
```

* **Catalog tools** call the TONE3000 API directly. NAM searches always ask
  for `architecture=2`, since the plugin loads A2 models only.
* **Plugin tools** talk to the bridge built into the plugin
  (`plugin/include/McpBridge.h`). Every plugin instance (the Standalone app,
  or each instance in a DAW) listens on the first free port from 43000 and
  writes `<app-data>/mcp-bridge/<port>.json` with its port and a random
  per-instance token. This server reads those files, so there is nothing to
  configure. The bridge only listens on loopback, requires the token, and
  refuses browser requests.
* Loads go through the same `Processor` calls the plugin UI uses
  (`loadTone`, `swapTone`, `setBlockParam`, `setBlockEqBand`, `savePreset`),
  on the JUCE message thread, so undo/redo, background model download,
  presets and the open editor all behave as if the change was made by hand.
  It works with the plugin window closed.

App-data folder: `%APPDATA%\TONE3000` (Windows), `~/Library/Application
Support/TONE3000` (macOS), `~/.config/TONE3000` (Linux).

## Setup

1. Build the plugin from this fork (the bridge is on by default; CMake
   option `T3K_MCP_BRIDGE`, runtime opt-out with the environment variable
   `T3K_MCP_BRIDGE=0`).
2. Make a TONE3000 secret key at tone3000.com > Settings > API Keys
   (`t3k_cs_...`). It is used for searching (anonymous search is heavily
   rate-limited) and, when the plugin is not signed in, for downloading
   models. Keep it private.
3. Install [uv](https://docs.astral.sh/uv/) and register the server.

**Claude Code** (from the repo root):

```sh
claude mcp add tone3000 --env T3K_API_KEY=t3k_cs_... -- uv run --directory mcp-server tone3000-mcp
```

**Claude Desktop** (`claude_desktop_config.json`):

```json
{
  "mcpServers": {
    "tone3000": {
      "command": "uv",
      "args": ["run", "--directory", "C:\\path\\to\\tone3000-plugin\\mcp-server", "tone3000-mcp"],
      "env": { "T3K_API_KEY": "t3k_cs_..." }
    }
  }
}
```

Without uv: `pip install ./mcp-server` and use `tone3000-mcp` (or
`python -m tone3000_mcp`) as the command.

Environment variables: `T3K_API_KEY` (secret key or access token), `T3K_GUITAR` (your guitar, for `match_song_tone`),
`T3K_API_DOMAIN` (API origin, default `https://www.tone3000.com`),
`T3K_APP_DATA` (override the plugin app-data folder).

### Pinning one plugin instance

With several instances open (a DAW session), the plugin tools drive the most
recently started one unless a tool call passes `port`. Setting
`T3K_BRIDGE_PORT=<port>` in this server's environment makes that port the
default; the plugin's in-app Assistant (`plugin/docs/assistant.md`) sets it
to its own instance.

## Tools

| Tool | What it does |
| --- | --- |
| `search_tones` | Catalog search: text, gear (`amp-cab`, `amp`, `cab`, `pedal`, `outboard`, `space`, `experimental`), format (`nam`/`ir`), sort, tags, makes, creators, calibrated, verified |
| `trending_tones`, `my_tones` | Trending tones; your favorites / recently used / created |
| `get_tone` | Full description and the tone's model variants (Clean, Crunch, Lead, ...) |
| `list_plugin_instances` | Running plugin instances (one per DAW track) |
| `get_current_rig` | The chain: block ids, empty slots, tone/model, load status, gains (dB), mix, EQ, faceplate |
| `load_tone` | Load a tone/variant into an empty slot, or swap a block's tone in place; waits for the download |
| `load_local_file` | Load a local `.nam`/`.wav` or a folder of them |
| `set_block` | Bypass, input/output gain (dB), mix, normalize, NAM size, 6-band EQ |
| `set_faceplate` | Global parameters: gate, tone stack, levels, spread, oversampling, ... |
| `night_mode` | Headphone night mode: crossfeed + softer treble, soft compression, hard output ceiling (dBFS). Reports lanes with no cab |
| `set_stereo`, `remove_block`, `undo`, `redo` | Chain editing |
| `save_preset`, `list_presets`, `load_preset` | `.t3kpreset` presets in the plugin's presets folder |
| `list_snapshots`, `save_snapshot`, `recall_snapshot`, `rename_snapshot`, `clear_snapshot` | Four quick snapshot slots per instance (Clean, Crunch, Lead, Ambient by default), saved with the project; address a slot by number (1..4) or name |
| `download_tone` | Save a tone's `.nam`/`.wav` files to a folder, no plugin needed |
| `match_song_tone` | Rebuild a song's guitar tone: takes the reference rig (pedals, amp, cab, pickup), finds each piece on TONE3000, loads the chain in signal order, sets gains/EQ and compensates for your guitar's pickups |
| `practice_stats` | Practice diary: minutes played (today/week/month/year/all), days, sessions, streak, minutes per gear, most played tones, notes |
| `add_practice_note` | Write a note in the diary, optionally tied to a tone |
| `tone_of_the_day` | One new tone a day: trending, never played, never suggested before, of a gear that changes daily; same answer all day |
| `get_tuning_status` | Smart tuner: is the guitar drifting out of tune (overall and per string), and is it time for new strings |
| `configure_smart_tuner` | Alert threshold (cents), A4 reference, tuning (preset or notes), string-life limits, guitar name, on/off |
| `log_string_change` | Record new strings (today or a date); played hours restart, the old set goes to the history |
| `mark_in_tune` | "I just tuned": forget earlier drift readings |
| `save_take` | Save the last N seconds you played as a take (and analyze it) |
| `list_takes`, `analyze_take` | Saved takes; timing, tuning/intonation, notes and key, dynamics, levels, noise, tone balance, hints |
| `set_take_recorder` | Turn the always-on recorder on/off, set how many minutes it keeps |

## Matching a song's tone

Ask for a sound: *"I want the solo tone of Comfortably Numb"*, or use the
`song_tone` prompt (in Claude Desktop: the + menu > tone3000). Claude works
out the reference rig from what it knows (the guitarist's pedals, amp, cab
and the pickup used on that part), then calls `match_song_tone`:

1. each piece is searched on TONE3000 (NAM A2 only) with the gear name plus
   known aliases (*Plexi* → *1959*, *Super Lead*; *Tube Screamer* → *TS808*,
   *TS9*...), and scored on title/make/tag match, popularity and calibration;
   a different circuit (*Op-Amp*, *bass*) is penalised;
2. the model variant closest to the hint (*lead*, *crunch gain 6*) is picked;
3. the chain is cleared (`replace_chain`, undoable), the pieces load in signal
   order (pedals → amp → cab → room); a full-rig `amp-cab` capture skips the
   separate cab;
4. gains, EQ and the noise gate are applied, and if your guitar's pickup
   differs from the original (say a Strat single coil for a Les Paul song) the
   first block gets a pre-EQ and an input trim that move it toward the
   original pickup. The answer says which pickup to play.

`dry_run=true` returns the plan without touching the plugin. Delay,
modulation and reverb are not capturable by NAM: Claude names them instead.

Set your guitar once with the environment variable `T3K_GUITAR` (e.g.
`Strat HSS`, `Les Paul`, `Tele`, `SSS`, `HH`) next to `T3K_API_KEY`, or say
it in the chat.

## Daily practice routines

A 15-minute (5 to 60) guitar routine with the right sound loaded for each
exercise. Ask Claude "prepara la mia routine di oggi", or use the
`daily_practice` prompt.

| Tool | What it does |
| --- | --- |
| `plan_practice_routine` | Today's routine: warm-up, technique, rhythm, lead/chords, free playing; minutes, metronome bpm, instructions, goal, pickup and sound for each step |
| `start_practice_exercise` | Loads a step's sound into the plugin (swaps the first NAM block's tone, bypasses the other tone blocks, sets the gate; undoable) and returns what to play |
| `record_practice_result` | Marks a step done with the tempo reached and how it felt; the next routine starts from there (+6 bpm easy, +3 ok, -4 hard) |
| `get_practice_routine` | A day's routine with results |
| `set_practice_preferences` | Default level (principiante / intermedio / avanzato), minutes, focus section |
| `pin_practice_sound` | Pick the TONE3000 tone used for a sound (`clean`, `edge`, `crunch`, `lead`) |

Exercises (in Italian, in `practice_plan.py`) rotate day by day. Each sound
is found on the catalog once (A2 full rig, variant named like the sound) and
reused until pinned or refreshed. State is kept in
`<app-data>/practice/`: `state.json` (preferences, sounds, tempo per
exercise) and `routines/<date>.json`.

## Practice diary

The plugin counts the time it hears the guitar (input peak above -50 dBFS,
with a 2 s hold so the gaps between phrases count too) and, once a minute,
appends what it heard to `<app-data>/practice/<YYYY-MM>.jsonl`, one line per
rig played in that minute:

```json
{"v":1,"start":"2026-12-13T21:04:10.000+01:00","end":"2026-12-13T21:05:10.000+01:00","played_s":41.5,
 "pid":1234,"wrapper":"Standalone","host":"Unknown",
 "rig":[{"tone_id":123,"title":"...","gear":"amp","format":"nam","model":"Crunch"}]}
```

Only enabled tone blocks are listed; local files carry `"local": true` and
no `tone_id`. Minutes nobody played write nothing. Several instances
hearing the same guitar (two DAW tracks) are counted once: within a minute
the server keeps the instance that heard the most. In a DAW the plugin
also hears playback of recorded guitar, which counts as playing.

The server adds `notes.jsonl` (diary notes) and `suggestions.json` (the
tone of the day per date) to the same folder. Nothing leaves the computer.
Set `T3K_PRACTICE_LOG=0` before starting the plugin to stop logging.

## Record and listen back

The plugin keeps the last few minutes of playing in memory (default 3
minutes, about 35 MB per minute at 48 kHz): the dry guitar as it reaches the
plugin and the processed sound you hear. It is on by default in the
Standalone app and off inside a DAW (`set_take_recorder`, or the first press
of the button, turns it on; `T3K_TAKE_RECORDER=0/1` overrides).

Press the red record button in the top bar (next to the tuner), or ask
Claude ("save what I just played and tell me what to improve"), and the
buffer is written, silence at the ends trimmed, to
`<Documents>/TONE3000/Takes` (`T3K_TAKES_DIR` overrides):

- `<date time> <name>.wav`: the processed sound, stereo, 24-bit
- `<date time> <name> DI.wav`: the dry guitar, mono, 24-bit (re-amp it later)
- `<date time> <name>.json`: length, levels and the rig that played it

`analyze_take` reads a take with numpy only: estimated tempo and how close
notes land to the beat, tempo drift, overall tuning offset and intonation in
cents, detected notes, range and key (single notes; chords are skipped),
pick-attack evenness, input/output peaks and clipping, noise between phrases,
and energy per frequency band, plus plain-language hints for Claude to coach
from. The numbers are estimates: `caveats` says when one does not apply
(free time, mostly chords, no DI file).

## Bridge protocol

JSON over HTTP/1.1 on `127.0.0.1:<port>`, header `Authorization: Bearer <token>`.

| Endpoint | Body | Result |
| --- | --- | --- |
| `GET /status` | | `{ instance, chain (getChainState), params: [{id, value, text, kind, min, max}] }` |
| `GET /presets` | | `{ presets: [{id, name, factory}] }` |
| `POST /load-tone` | `{ tone, target_insert_id?, replace_block_id?, side?, access_token? }` (`tone.models[0]` is the model loaded) | `{ block_id }` |
| `POST /load-local` | `{ path, target_insert_id? }` | `{ block_id }` |
| `POST /set-params` | `{ params?: {id: value}, stereo?: bool, blocks?: [{ block_id, enabled?, normalize?, inputGain?, outputGain?, mix?, slimSize?, irStereo?, eq?: {enabled?, pre?, reset?, bands?: [{index, type, freqHz, gainDb, q}]} }] }` | `{ applied, failed }` |
| `POST /night-mode` | `{ enabled?, ceiling_db? (-40..-6), squash? (0..1), headphone? }` | `{ night: { enabled, ceiling_db, squash, headphone, gain_reduction_db } }` |
| `POST /remove-block` | `{ block_id }` | |
| `POST /save-preset` | `{ name }` | `{ preset: {id, name}, folder }` |
| `POST /load-preset` | `{ id }` | |
| `POST /undo`, `POST /redo` | | |
| `GET /smart-tuner` | | `{ listening, paused_reason, settings, drift: {verdict, overall_cents, notes_analyzed, strings: [{string, name, note, cents, samples, out_of_tune}]}, strings: {changed_at, played_hours, days_since_change, status, reasons, hours_left, history}, recent_alerts }` |
| `POST /smart-tuner` | `{ enabled?, threshold_cents?, reference_hz?, tuning?: preset \| [notes], change_after_hours?, change_after_days?, guitar? }` | status + `applied` |
| `POST /smart-tuner/strings-changed` | `{ date?: "YYYY-MM-DD", note? }` | status |
| `POST /smart-tuner/reset` | | status |
| `GET /snapshots` | | `{ snapshots: { active, slots: [{slot, name, filled, savedAt?, fromPreset?}] } }` (0-based here; `/status` carries the same under `chain.snapshots`) |
| `POST /snapshot/save` | `{ slot (1..4), name? }` | `{ snapshots }` |
| `POST /snapshot/recall`, `/snapshot/clear` | `{ slot }` | `{ snapshots }` |
| `POST /snapshot/rename` | `{ slot, name }` | `{ snapshots }` |
| `GET /takes` | | `{ recorder: {enabled, length_seconds, buffered_seconds, sample_rate, folder}, takes: [{id, wav, di_wav, json, meta}] }` |
| `POST /takes/save` | `{ seconds?, name? }` | `{ id, wav, di_wav, json, seconds, sample_rate, peak_db, di_peak_db }` |
| `POST /recorder` | `{ enabled?, seconds? }` | `{ recorder }` |

Block gains and mix are normalized 0..1 on the wire (gain 0.5 = unity,
range ±24 dB); the MCP tools take dB and percent.

## Smart tuner

The plugin listens in the background (not only while the tuner screen is
open) and keeps clean, sustained notes: the attack, bends, vibrato and short
notes are skipped. The median deviation of recent notes is the overall
drift; notes on the pitch of an open string give a per-string estimate
(finger pressure and intonation add a few cents, so the default threshold is
10 cents). When a string or the whole guitar passes the threshold, the plugin
shows a toast ("B string 14 cents flat: time to retune"), at most once a
minute and again after 5 minutes if it is still out. Opening and closing the
tuner screen counts as retuning.

Played time (input above about -48 dBFS while the smart tuner listens) and
days since the last logged string change give the string advice: change
around 100 h or 90 days by default, sooner if the guitar keeps drifting once
the strings are broken in. Settings and stats live in
`<app-data>/smart-tuner.json`, shared by every instance.

## Development

```sh
cd mcp-server
uv run --extra dev pytest
```
