# The Assistant (a chat with Claude inside the plugin)

The sparkle button in the header opens a chat panel on the right of the
plugin. You ask for a sound in plain words ("a Plexi crunch with a 4x12
Greenback cab, a bit less gain"), and Claude searches TONE3000, loads the
tones into this plugin's chain, adjusts them and saves a preset if you ask.

It works the way SolidCraft's in-app Assistant does: the plugin brings no
model and no API key. It starts **Claude Code's ACP adapter** on your computer
and talks to it over the [Agent Client Protocol](https://agentclientprotocol.com),
so Claude runs under **your own Claude Code sign-in** (your Claude
subscription). Nothing is proxied and the plugin stores no key.

```
Assistant panel ──ACP (stdio)──▶ claude-agent-acp ──▶ Claude (your account)
                                       │
                                       └──stdio──▶ tone3000-mcp ──▶ tone3000.com/api/v1
                                                         └──HTTP 127.0.0.1──▶ this plugin (McpBridge)
```

## Setup (once)

1. Node.js 18+ and Claude Code, signed in (`claude`, then `/login`).
2. The adapter: `npm install -g @agentclientprotocol/claude-agent-acp`
3. The TONE3000 MCP server registered in Claude Code under the name
   `tone3000`, user scope (see [mcp-server/README.md](../../mcp-server/README.md)):
   `claude mcp add tone3000 --scope user --env T3K_API_KEY=t3k_cs_... -- uv run --directory <repo>/mcp-server tone3000-mcp`

The panel tells you which of these is missing, with the command to copy.

## What Claude can and can't do

The session is locked down the way SolidCraft locks its own down:

- Only the `tone3000` MCP server is handed to it (`strictMcpConfig`): not
  your other Claude Code servers, not your claude.ai connectors.
- Claude Code's own tools are off (`tools: ["ExitPlanMode"]`, plus
  `disallowedTools`: Bash, Read, Write, Edit, Glob, Grep, WebFetch,
  WebSearch, Task…). If the adapter still asks to use one, the panel refuses
  and says so; it never offers a file system or terminal to the agent.
- The TONE3000 tools run without asking (`permissions.allow:
  ["mcp__tone3000"]`). Every change is one undo step in the plugin.
- The MCP server gets `T3K_BRIDGE_PORT=<this instance's port>`, and the
  system note tells Claude the port too, so a chat in one plugin window
  changes that instance even with several open in a DAW.

## Where things come from

| What | Looked up in, first match wins |
|---|---|
| Adapter command | `T3K_ASSISTANT_COMMAND` (space-separated), `<app-data>/assistant/settings.json` `"command": [...]`, then `claude-agent-acp` / `claude-code-acp` on `PATH` and npm's global folders. On Windows the npm `.cmd` shim is bypassed: its `dist/index.js` runs with `node.exe` directly (no console window). |
| MCP server | `settings.json` `"mcpServer": {command, args, env}` (or `{type: "http", url}`), then the `tone3000` entry in `~/.claude.json` (`$CLAUDE_CONFIG_DIR/.claude.json` when set): user scope first, then the first project that has one. `${VAR}` / `${VAR:-default}` are expanded. |
| Working folder | `<app-data>/assistant` (Windows `%APPDATA%\TONE3000\assistant`, macOS `~/Library/Application Support/TONE3000/assistant`, Linux `~/.config/TONE3000/assistant`). |

## Code

- `plugin/ui/services/AgentProcess.*`: the child process with stdio pipes
  (POSIX: own process group, socket stdin so a dead child is an error, not
  a SIGPIPE; Windows: hidden window, kill-on-close job object).
- `plugin/ui/services/AssistantSession.*`: the ACP client (JSON-RPC 2.0,
  one message per line), discovery, permission answers, the transcript.
- `plugin/ui/views/assistant/AssistantPanel.*`: the panel. `PluginRoot`
  owns the session for the editor's lifetime, so closing the panel keeps the
  chat; closing the plugin window stops the agent.
- Tests: `plugin/ui/testbed/AssistantTests.cpp`
  (`T3K_UI_TEST_FILTER=Assistant UiTestbed --selftest`).
