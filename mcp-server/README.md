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

Environment variables: `T3K_API_KEY` (secret key or access token),
`T3K_API_DOMAIN` (API origin, default `https://www.tone3000.com`),
`T3K_APP_DATA` (override the plugin app-data folder).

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
| `set_stereo`, `remove_block`, `undo`, `redo` | Chain editing |
| `save_preset`, `list_presets`, `load_preset` | `.t3kpreset` presets in the plugin's presets folder |
| `download_tone` | Save a tone's `.nam`/`.wav` files to a folder, no plugin needed |
| `get_tuning_status` | Smart tuner: is the guitar drifting out of tune (overall and per string), and is it time for new strings |
| `configure_smart_tuner` | Alert threshold (cents), A4 reference, tuning (preset or notes), string-life limits, guitar name, on/off |
| `log_string_change` | Record new strings (today or a date); played hours restart, the old set goes to the history |
| `mark_in_tune` | "I just tuned": forget earlier drift readings |

## Bridge protocol

JSON over HTTP/1.1 on `127.0.0.1:<port>`, header `Authorization: Bearer <token>`.

| Endpoint | Body | Result |
| --- | --- | --- |
| `GET /status` | | `{ instance, chain (getChainState), params: [{id, value, text, kind, min, max}] }` |
| `GET /presets` | | `{ presets: [{id, name, factory}] }` |
| `POST /load-tone` | `{ tone, target_insert_id?, replace_block_id?, side?, access_token? }` (`tone.models[0]` is the model loaded) | `{ block_id }` |
| `POST /load-local` | `{ path, target_insert_id? }` | `{ block_id }` |
| `POST /set-params` | `{ params?: {id: value}, stereo?: bool, blocks?: [{ block_id, enabled?, normalize?, inputGain?, outputGain?, mix?, slimSize?, irStereo?, eq?: {enabled?, pre?, reset?, bands?: [{index, type, freqHz, gainDb, q}]} }] }` | `{ applied, failed }` |
| `POST /remove-block` | `{ block_id }` | |
| `POST /save-preset` | `{ name }` | `{ preset: {id, name}, folder }` |
| `POST /load-preset` | `{ id }` | |
| `POST /undo`, `POST /redo` | | |
| `GET /smart-tuner` | | `{ listening, paused_reason, settings, drift: {verdict, overall_cents, notes_analyzed, strings: [{string, name, note, cents, samples, out_of_tune}]}, strings: {changed_at, played_hours, days_since_change, status, reasons, hours_left, history}, recent_alerts }` |
| `POST /smart-tuner` | `{ enabled?, threshold_cents?, reference_hz?, tuning?: preset \| [notes], change_after_hours?, change_after_days?, guitar? }` | status + `applied` |
| `POST /smart-tuner/strings-changed` | `{ date?: "YYYY-MM-DD", note? }` | status |
| `POST /smart-tuner/reset` | | status |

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
