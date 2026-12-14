// The Assistant: a chat with Claude inside the plugin, run the way SolidCraft
// runs its in-app agent chat. The plugin brings no model and no key: it
// starts Claude Code's Agent Client Protocol adapter (`claude-agent-acp`,
// npm @agentclientprotocol/claude-agent-acp) on this computer, which works
// under the user's own Claude Code sign-in, and hands it one MCP server,
// the TONE3000 one (mcp-server/), pinned to this plugin instance's control
// bridge. Claude Code's own shell, file and web tools are turned off for the
// session, so the chat can search TONE3000 and change the rig, and nothing
// else.
//
// ACP is JSON-RPC 2.0, one message per line over the adapter's stdio:
//   initialize → session/new { cwd, mcpServers, _meta.claudeCode.options }
//   session/prompt { prompt } … session/update notifications (message
//   chunks, tool calls) … the prompt's reply { stopReason }
//   session/request_permission (agent → us): TONE3000 tools are allowed,
//   anything else is refused.
//
// Where things come from (docs/assistant.md):
//   adapter     T3K_ASSISTANT_COMMAND, or <app-data>/assistant/settings.json
//               "command", or claude-agent-acp / claude-code-acp on PATH
//               (plus npm's usual global folders)
//   MCP server  settings.json "mcpServer", or the `tone3000` server the user
//               registered in Claude Code (~/.claude.json, user scope first)
//
// One per editor (PluginRoot owns it); closing the editor stops the agent.
// Everything runs on the message thread.
#pragma once

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "AgentProcess.h"

namespace t3k::ui {

class AssistantSession {
public:
  enum class State { idle, starting, ready, working, failed };

  struct Entry {
    enum class Kind { user, assistant, tool, notice };
    Kind kind = Kind::notice;
    juce::String text;
    // tool: ACP toolCallId and status (pending, in_progress, completed, failed)
    juce::String toolId, status;
    // notice: a command the user can copy (an install or login step)
    juce::String command;
    bool error = false;
  };

  struct Listener {
    virtual ~Listener() = default;
    virtual void assistantChanged() = 0;
  };

  // `bridgePort`: this instance's McpBridge port (0 when the bridge is off).
  explicit AssistantSession(int bridgePort);
  ~AssistantSession();

  void addListener(Listener* l) { listeners_.add(l); }
  void removeListener(Listener* l) { listeners_.remove(l); }

  State state() const { return state_; }
  const std::vector<Entry>& entries() const { return entries_; }
  // "Claude Code 0.x" once connected; the model when the agent names it.
  juce::String agentLabel() const { return agentLabel_; }

  // Sends a message, starting the agent first when needed.
  void send(const juce::String& text);
  // Stops the turn in progress (session/cancel).
  void cancel();
  // Forgets the conversation and stops the agent; the next message starts
  // a fresh session.
  void newChat();

  // The install command shown when no adapter is found.
  static constexpr const char* kInstallCommand = "npm install -g @agentclientprotocol/claude-agent-acp";
  // The MCP server's name in the session; tools reach Claude as
  // mcp__tone3000__<tool>.
  static constexpr const char* kMcpName = "tone3000";

  // --- Pure helpers, public for SelfTests ---
  // The `session/new` parameters.
  static juce::var sessionNewParams(const juce::File& cwd, const juce::var& mcpServer, const juce::String& note,
                                    bool standardSystemPrompt);
  // A Claude Code / Claude Desktop style server entry ({command, args, env}
  // or {type: http, url, headers}) as ACP's McpServer, with `extraEnv`
  // added; void when the entry is unusable.
  static juce::var toAcpServer(const juce::String& name, const juce::var& entry,
                               const juce::StringPairArray& extraEnv);
  // The `tone3000` entry of a ~/.claude.json: user scope, else the first
  // project that has one.
  static juce::var findServerInClaudeConfig(const juce::var& claudeJson, const juce::String& name);
  // Whether a permission request is for one of our MCP server's tools.
  static bool isOwnTool(const juce::var& toolCall);
  // The optionId to answer a permission request with: allow (once) for our
  // tools, reject for anything else; empty when nothing fits (cancelled).
  static juce::String permissionChoice(const juce::var& params);
  // "mcp__tone3000__search_tones" → "search tones".
  static juce::String toolLabel(const juce::String& title);
  // The system note appended to Claude Code's system prompt.
  static juce::String systemNote(int bridgePort);

private:
  using ReplyHandler = std::function<void(const juce::var& result, const juce::var& error)>;

  void connect();
  void startSession();
  void sendPrompt(const juce::String& text);
  void handleLine(const juce::String& line);
  void handleUpdate(const juce::var& update);
  void request(const juce::String& method, const juce::var& params, ReplyHandler onReply);
  void notify(const juce::String& method, const juce::var& params);
  void respond(const juce::var& id, const juce::var& result);
  void respondError(const juce::var& id, int code, const juce::String& message);
  void processExited();
  void fail(const juce::String& message, const juce::String& command = {});
  void addNotice(const juce::String& text, bool error, const juce::String& command = {});
  void setState(State s);
  void changed();

  // Discovery.
  struct Command {
    juce::StringArray argv;
    juce::StringArray extraPath;
  };
  std::optional<Command> findAdapter() const;
  juce::var findMcpServer() const;
  static juce::File appDataDir();
  juce::var settings() const;

  const int bridgePort_;
  AgentProcess process_;
  State state_ = State::idle;
  std::vector<Entry> entries_;
  juce::String agentLabel_;
  juce::String sessionId_;
  bool standardSystemPrompt_ = false;
  // Messages typed before the session was up, sent once it is.
  juce::StringArray queued_;
  int nextId_ = 1;
  std::map<int, ReplyHandler> pending_;
  // An assistant text entry still receiving chunks.
  bool streaming_ = false;
  bool cancelled_ = false;
  juce::ListenerList<Listener> listeners_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);

  JUCE_DECLARE_NON_COPYABLE(AssistantSession)
};

}  // namespace t3k::ui
