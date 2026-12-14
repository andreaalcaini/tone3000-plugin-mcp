#include "AssistantSession.h"

#if !JUCE_WINDOWS
#include <unistd.h>
#endif

namespace t3k::ui {

namespace {

constexpr int kProtocolVersion = 1;
// JSON-RPC error codes.
constexpr int kMethodNotFound = -32601;
// ACP's "authentication required".
constexpr int kAuthRequired = -32000;
constexpr const char* kSignInText =
    "Claude Code isn't signed in on this computer. Open a terminal, run this, type /login and sign in with your "
    "Claude account, then send your message again:";

// Claude Code's own tools that reach the computer rather than the rig:
// turned off for the session, so it works through the TONE3000 tools alone.
// `tools` (the built-ins the session has) is the first guard, this list the
// second, as SolidCraft does it.
const char* const kDisallowedTools[] = {"Bash", "BashOutput", "KillShell", "Read",  "Write",    "Edit",
                                        "MultiEdit", "NotebookEdit", "Glob", "Grep", "WebFetch", "WebSearch",
                                        "Task"};

juce::var obj() { return juce::var(new juce::DynamicObject()); }
void set(juce::var& o, const juce::Identifier& key, const juce::var& value) {
  if (auto* d = o.getDynamicObject()) d->setProperty(key, value);
}
juce::var arr(std::initializer_list<juce::var> items) {
  juce::Array<juce::var> a;
  for (const auto& i : items) a.add(i);
  return a;
}
juce::String str(const juce::var& v, const char* key) { return v.getProperty(key, {}).toString(); }

// ${VAR} expanded from this process's environment, as Claude Code does for
// .mcp.json; an unset variable is left as written.
juce::String expandEnv(const juce::String& value) {
  juce::String out;
  int i = 0;
  while (i < value.length()) {
    const int start = value.indexOf(i, "${");
    if (start < 0) break;
    const int end = value.indexOf(start + 2, "}");
    if (end < 0) break;
    out << value.substring(i, start);
    const juce::String name = value.substring(start + 2, end).upToFirstOccurrenceOf(":-", false, false);
    const juce::String fallback = value.substring(start + 2, end).fromFirstOccurrenceOf(":-", false, false);
    const juce::String found = juce::SystemStats::getEnvironmentVariable(name, {});
    out << (found.isNotEmpty() ? found : (fallback.isNotEmpty() ? fallback : value.substring(start, end + 1)));
    i = end + 1;
  }
  return out + value.substring(i);
}

juce::var nameValueList(const juce::var& source, const juce::StringPairArray& extra) {
  juce::Array<juce::var> out;
  juce::StringArray seen;
  for (const auto& key : extra.getAllKeys()) {
    auto e = obj();
    set(e, "name", key);
    set(e, "value", extra[key]);
    out.add(e);
    seen.add(key);
  }
  if (auto* d = source.getDynamicObject()) {
    for (const auto& p : d->getProperties()) {
      const juce::String key = p.name.toString();
      if (seen.contains(key)) continue;
      auto e = obj();
      set(e, "name", key);
      set(e, "value", expandEnv(p.value.toString()));
      out.add(e);
    }
  }
  return out;
}

juce::String errorText(const juce::var& error) {
  const juce::String message = str(error, "message");
  const juce::var data = error.getProperty("data", {});
  juce::String detail = data.isString() ? data.toString() : str(data, "message");
  if (detail.isEmpty() && data.isObject()) detail = str(data, "details");
  if (detail.isNotEmpty() && detail != message) return message + ": " + detail;
  return message.isNotEmpty() ? message : juce::String("unknown error");
}

juce::StringArray searchDirs() {
  juce::StringArray dirs;
#if JUCE_WINDOWS
  dirs.addTokens(juce::SystemStats::getEnvironmentVariable("PATH", {}), ";", "\"");
  // npm's global folder, missing from PATH in a host started oddly.
  dirs.add(juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile("npm").getFullPathName());
  dirs.add("C:\\Program Files\\nodejs");
#else
  dirs.addTokens(juce::SystemStats::getEnvironmentVariable("PATH", {}), ":", "");
  const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);
  for (const char* d : {"/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"}) dirs.add(d);
  for (const char* d : {".npm-global/bin", ".local/bin", ".volta/bin", ".bun/bin", ".local/share/pnpm"})
    dirs.add(home.getChildFile(d).getFullPathName());
#endif
  dirs.removeEmptyStrings();
  dirs.removeDuplicates(true);
  return dirs;
}

// The PATH entries the child gets in front (POSIX): where node usually is.
juce::StringArray extraPathDirs() {
#if JUCE_WINDOWS
  return {};
#else
  juce::StringArray dirs;
  const auto home = juce::File::getSpecialLocation(juce::File::userHomeDirectory);
  for (const char* d : {"/opt/homebrew/bin", "/usr/local/bin"}) dirs.add(d);
  for (const char* d : {".npm-global/bin", ".local/bin", ".volta/bin", ".bun/bin"})
    dirs.add(home.getChildFile(d).getFullPathName());
  return dirs;
#endif
}

juce::File which(const juce::String& name) {
  if (juce::File::isAbsolutePath(name)) return juce::File(name).existsAsFile() ? juce::File(name) : juce::File();
  for (const auto& dir : searchDirs()) {
    const juce::File d(dir);
#if JUCE_WINDOWS
    for (const char* ext : {"", ".exe", ".cmd", ".bat"}) {
      const auto f = d.getChildFile(name + ext);
      if (f.existsAsFile()) return f;
    }
#else
    const auto f = d.getChildFile(name);
    if (f.existsAsFile() && ::access(f.getFullPathName().toRawUTF8(), X_OK) == 0) return f;
#endif
  }
  return {};
}

}  // namespace

AssistantSession::AssistantSession(int bridgePort) : bridgePort_(bridgePort) {
  process_.onLine = [this](const juce::String& line) { handleLine(line); };
  process_.onExit = [this] { processExited(); };
}

AssistantSession::~AssistantSession() {
  *alive_ = false;
  process_.onLine = nullptr;
  process_.onExit = nullptr;
  process_.stop();
}

// ---------------------------------------------------------------------------
// Public actions
// ---------------------------------------------------------------------------

void AssistantSession::send(const juce::String& raw) {
  const juce::String text = raw.trim();
  if (text.isEmpty()) return;
  Entry e;
  e.kind = Entry::Kind::user;
  e.text = text;
  entries_.push_back(e);
  streaming_ = false;
  switch (state_) {
    case State::ready: sendPrompt(text); break;
    case State::starting:
    case State::working: queued_.add(text); break;
    case State::idle:
    case State::failed:
      queued_.add(text);
      connect();
      break;
  }
  changed();
}

void AssistantSession::cancel() {
  if (state_ == State::working && sessionId_.isNotEmpty()) {
    cancelled_ = true;
    queued_.clear();
    auto p = obj();
    set(p, "sessionId", sessionId_);
    notify("session/cancel", p);
  } else if (state_ == State::starting) {
    queued_.clear();
    process_.stop();
    pending_.clear();
    addNotice("Stopped.", false);
    setState(State::idle);
  }
}

void AssistantSession::newChat() {
  process_.stop();
  pending_.clear();
  queued_.clear();
  entries_.clear();
  sessionId_.clear();
  streaming_ = false;
  cancelled_ = false;
  setState(State::idle);
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

void AssistantSession::connect() {
  const auto command = findAdapter();
  if (!command) {
    fail("Claude Code's ACP adapter isn't installed. Install it once (needs Node.js and Claude Code signed in "
         "with your account), then send your message again:",
         kInstallCommand);
    return;
  }
  const auto dir = appDataDir().getChildFile("assistant");
  dir.createDirectory();
  juce::String error;
  setState(State::starting);
  if (!process_.start(command->argv, dir, command->extraPath, error)) {
    fail("Could not start Claude Code: " + error);
    return;
  }

  auto info = obj();
  set(info, "name", "tone3000");
  set(info, "title", "TONE3000");
  auto fs = obj();
  set(fs, "readTextFile", false);
  set(fs, "writeTextFile", false);
  auto caps = obj();
  set(caps, "fs", fs);
  set(caps, "terminal", false);
  auto params = obj();
  set(params, "protocolVersion", kProtocolVersion);
  set(params, "clientCapabilities", caps);
  set(params, "clientInfo", info);
  request("initialize", params, [this](const juce::var& result, const juce::var& err) {
    if (!err.isVoid()) return fail("Claude Code refused to start: " + errorText(err));
    const juce::var agent = result.getProperty("agentInfo", {});
    const juce::String name = str(agent, "title").isNotEmpty() ? str(agent, "title") : str(agent, "name");
    agentLabel_ = name.isNotEmpty() ? name : juce::String("Claude Code");
    const juce::var offer =
        result.getProperty("agentCapabilities", {}).getProperty("sessionCapabilities", {}).getProperty("systemPrompt", {});
    standardSystemPrompt_ = !offer.isVoid() && !offer.isUndefined();
    startSession();
  });
}

void AssistantSession::startSession() {
  const juce::var server = findMcpServer();
  if (server.isVoid())
    addNotice("The TONE3000 MCP server isn't registered in Claude Code, so Claude can't reach the catalog or the "
              "rig. Register it as in mcp-server/README.md (name it \"tone3000\"), then start a new chat.",
              true, "claude mcp add tone3000 --scope user --env T3K_API_KEY=t3k_cs_... -- uv run --directory "
                    "<repo>/mcp-server tone3000-mcp");
  if (bridgePort_ == 0)
    addNotice("This plugin's control bridge is off (T3K_MCP_BRIDGE=0), so Claude can search but not change the rig.",
              true);

  const auto cwd = appDataDir().getChildFile("assistant");
  request("session/new", sessionNewParams(cwd, server, systemNote(bridgePort_), standardSystemPrompt_),
          [this](const juce::var& result, const juce::var& err) {
            if (!err.isVoid()) {
              if (static_cast<int>(err.getProperty("code", 0)) == kAuthRequired)
                return fail(kSignInText, "claude");
              return fail("Claude Code could not open a session: " + errorText(err));
            }
            sessionId_ = str(result, "sessionId");
            const juce::String model = str(result.getProperty("models", {}), "currentModelId");
            const juce::String dot = juce::String::fromUTF8(" \xc2\xb7 ");
            if (model.isNotEmpty() && !agentLabel_.contains(dot)) agentLabel_ << dot << model;
            setState(State::ready);
            if (!queued_.isEmpty()) {
              // Everything typed meanwhile goes as one message.
              const juce::String all = queued_.joinIntoString("\n\n");
              queued_.clear();
              sendPrompt(all);
            }
          });
}

void AssistantSession::sendPrompt(const juce::String& text) {
  auto block = obj();
  set(block, "type", "text");
  set(block, "text", text);
  auto params = obj();
  set(params, "sessionId", sessionId_);
  set(params, "prompt", arr({block}));
  cancelled_ = false;
  streaming_ = false;
  setState(State::working);
  request("session/prompt", params, [this](const juce::var& result, const juce::var& err) {
    streaming_ = false;
    // Tool calls still marked running when the turn ends did not finish.
    for (auto& e : entries_)
      if (e.kind == Entry::Kind::tool && (e.status == "pending" || e.status == "in_progress"))
        e.status = cancelled_ ? "cancelled" : "failed";
    if (!err.isVoid()) {
      if (static_cast<int>(err.getProperty("code", 0)) == kAuthRequired)
        addNotice(kSignInText, true, "claude");
      else
        addNotice("Claude Code: " + errorText(err), true);
    } else {
      const juce::String reason = str(result, "stopReason");
      if (reason == "cancelled" || cancelled_) addNotice("Stopped.", false);
      else if (reason == "refusal") addNotice("Claude declined this request.", true);
      else if (reason == "max_tokens" || reason == "max_turn_requests")
        addNotice("Claude stopped before finishing (turn limit). Ask it to continue.", false);
    }
    cancelled_ = false;
    if (process_.running() || sessionId_.isNotEmpty()) setState(State::ready);
    if (state_ == State::ready && !queued_.isEmpty()) {
      const juce::String next = queued_.joinIntoString("\n\n");
      queued_.clear();
      sendPrompt(next);
    }
  });
}

void AssistantSession::processExited() {
  pending_.clear();
  sessionId_.clear();
  streaming_ = false;
  if (state_ == State::idle) return;
  juce::String tail = process_.errorTail();
  // The last line or two say why; a stack trace would drown the chat.
  juce::StringArray lines;
  lines.addLines(tail);
  lines.removeEmptyStrings();
  while (lines.size() > 3) lines.remove(0);
  tail = lines.joinIntoString("\n");
  fail(state_ == State::starting ? "Claude Code stopped while starting." + (tail.isNotEmpty() ? "\n" + tail : juce::String())
                                 : "Claude Code stopped. Send a message to start it again." +
                                       (tail.isNotEmpty() ? "\n" + tail : juce::String()));
}

// ---------------------------------------------------------------------------
// JSON-RPC
// ---------------------------------------------------------------------------

void AssistantSession::request(const juce::String& method, const juce::var& params, ReplyHandler onReply) {
  const int id = nextId_++;
  pending_[id] = std::move(onReply);
  auto msg = obj();
  set(msg, "jsonrpc", "2.0");
  set(msg, "id", id);
  set(msg, "method", method);
  set(msg, "params", params);
  if (!process_.writeLine(juce::JSON::toString(msg, true))) {
    pending_.erase(id);
    fail("Lost the connection to Claude Code.");
  }
}

void AssistantSession::notify(const juce::String& method, const juce::var& params) {
  auto msg = obj();
  set(msg, "jsonrpc", "2.0");
  set(msg, "method", method);
  set(msg, "params", params);
  process_.writeLine(juce::JSON::toString(msg, true));
}

void AssistantSession::respond(const juce::var& id, const juce::var& result) {
  auto msg = obj();
  set(msg, "jsonrpc", "2.0");
  set(msg, "id", id);
  set(msg, "result", result);
  process_.writeLine(juce::JSON::toString(msg, true));
}

void AssistantSession::respondError(const juce::var& id, int code, const juce::String& message) {
  auto error = obj();
  set(error, "code", code);
  set(error, "message", message);
  auto msg = obj();
  set(msg, "jsonrpc", "2.0");
  set(msg, "id", id);
  set(msg, "error", error);
  process_.writeLine(juce::JSON::toString(msg, true));
}

void AssistantSession::handleLine(const juce::String& line) {
  juce::var msg;
  if (juce::JSON::parse(line, msg).failed() || !msg.isObject()) return;  // a stray log line
  const juce::String method = str(msg, "method");
  const juce::var id = msg.getProperty("id", {});
  const juce::var params = msg.getProperty("params", {});

  if (method.isNotEmpty()) {
    if (id.isVoid()) {
      if (method == "session/update") handleUpdate(params.getProperty("update", {}));
      return;
    }
    if (method == "session/request_permission") {
      const juce::String choice = permissionChoice(params);
      auto outcome = obj();
      if (choice.isEmpty() || cancelled_) {
        set(outcome, "outcome", "cancelled");
      } else {
        set(outcome, "outcome", "selected");
        set(outcome, "optionId", choice);
      }
      if (!isOwnTool(params.getProperty("toolCall", {})))
        addNotice("Refused a request to use " + toolLabel(str(params.getProperty("toolCall", {}), "title")) +
                      ": the Assistant only uses the TONE3000 tools.",
                  false);
      auto result = obj();
      set(result, "outcome", outcome);
      respond(id, result);
      return;
    }
    // No file system, no terminal: SolidCraft's answer too.
    respondError(id, kMethodNotFound, "not supported by TONE3000: " + method);
    return;
  }

  // A reply to one of ours.
  const int key = static_cast<int>(id);
  const auto it = pending_.find(key);
  if (it == pending_.end()) return;
  auto handler = std::move(it->second);
  pending_.erase(it);
  const juce::var error = msg.getProperty("error", {});
  handler(msg.getProperty("result", {}), error.isObject() ? error : juce::var());
}

void AssistantSession::handleUpdate(const juce::var& update) {
  const juce::String kind = str(update, "sessionUpdate");
  if (kind == "agent_message_chunk") {
    const juce::var content = update.getProperty("content", {});
    if (str(content, "type") != "text") return;
    const juce::String text = str(content, "text");
    if (!streaming_ || entries_.empty() || entries_.back().kind != Entry::Kind::assistant) {
      Entry e;
      e.kind = Entry::Kind::assistant;
      entries_.push_back(e);
      streaming_ = true;
    }
    entries_.back().text << text;
    changed();
  } else if (kind == "tool_call") {
    Entry e;
    e.kind = Entry::Kind::tool;
    e.toolId = str(update, "toolCallId");
    e.text = toolLabel(str(update, "title"));
    e.status = str(update, "status");
    if (e.status.isEmpty()) e.status = "pending";
    entries_.push_back(e);
    streaming_ = false;
    changed();
  } else if (kind == "tool_call_update") {
    const juce::String id = str(update, "toolCallId");
    for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
      if (it->kind != Entry::Kind::tool || it->toolId != id) continue;
      if (update.hasProperty("status") && str(update, "status").isNotEmpty()) it->status = str(update, "status");
      if (update.hasProperty("title") && str(update, "title").isNotEmpty()) it->text = toolLabel(str(update, "title"));
      changed();
      break;
    }
  }
}

// ---------------------------------------------------------------------------
// Entries / state
// ---------------------------------------------------------------------------

void AssistantSession::fail(const juce::String& message, const juce::String& command) {
  process_.stop();
  pending_.clear();
  sessionId_.clear();
  queued_.clear();
  streaming_ = false;
  addNotice(message, true, command);
  setState(State::failed);
}

void AssistantSession::addNotice(const juce::String& text, bool error, const juce::String& command) {
  Entry e;
  e.kind = Entry::Kind::notice;
  e.text = text;
  e.error = error;
  e.command = command;
  entries_.push_back(e);
  streaming_ = false;
  changed();
}

void AssistantSession::setState(State s) {
  state_ = s;
  changed();
}

void AssistantSession::changed() {
  listeners_.call([](Listener& l) { l.assistantChanged(); });
}

// ---------------------------------------------------------------------------
// Discovery
// ---------------------------------------------------------------------------

juce::File AssistantSession::appDataDir() {
  // plugin/src/AppData.cpp's root, without the plugin's sources: the UI
  // tree also builds into the testbed.
  auto base = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
#if JUCE_MAC
  base = base.getChildFile("Application Support");
#endif
  return base.getChildFile("TONE3000");
}

juce::var AssistantSession::settings() const {
  const auto file = appDataDir().getChildFile("assistant").getChildFile("settings.json");
  if (!file.existsAsFile()) return {};
  return juce::JSON::parse(file);
}

std::optional<AssistantSession::Command> AssistantSession::findAdapter() const {
  Command c;
  c.extraPath = extraPathDirs();

  // An explicit command wins: the environment, then settings.json.
  juce::StringArray explicitArgv;
  const juce::String env = juce::SystemStats::getEnvironmentVariable("T3K_ASSISTANT_COMMAND", {});
  if (env.isNotEmpty()) explicitArgv.addTokens(env, " ", "\"");
  else if (auto* list = settings().getProperty("command", {}).getArray())
    for (const auto& a : *list) explicitArgv.add(a.toString());
  explicitArgv.removeEmptyStrings();
  if (!explicitArgv.isEmpty()) {
    explicitArgv.getReference(0) = explicitArgv[0].unquoted();
    const auto program = which(explicitArgv[0]);
    if (program == juce::File()) return std::nullopt;
    explicitArgv.set(0, program.getFullPathName());
    c.argv = explicitArgv;
    return c;
  }

  struct Known {
    const char* program;
    const char* package;  // where npm puts it, for running it with node directly
  };
  const Known known[] = {{"claude-agent-acp", "@agentclientprotocol/claude-agent-acp"},
                         {"claude-code-acp", "@zed-industries/claude-code-acp"}};
  for (const auto& k : known) {
    const auto program = which(k.program);
    if (program == juce::File()) continue;
#if JUCE_WINDOWS
    // npm's .cmd shim needs cmd.exe; run its script with node instead when
    // both are where npm puts them (no console, no cmd quoting).
    const auto script = program.getParentDirectory().getChildFile("node_modules").getChildFile(k.package)
                            .getChildFile("dist").getChildFile("index.js");
    auto node = program.getParentDirectory().getChildFile("node.exe");
    if (!node.existsAsFile()) node = which("node.exe");
    if (script.existsAsFile() && node.existsAsFile()) {
      c.argv = {node.getFullPathName(), script.getFullPathName()};
      return c;
    }
    if (program.hasFileExtension("cmd;bat")) {
      const juce::String comspec =
          juce::SystemStats::getEnvironmentVariable("ComSpec", "C:\\Windows\\System32\\cmd.exe");
      c.argv = {comspec, "/d", "/c", program.getFullPathName()};
      return c;
    }
#endif
    c.argv = {program.getFullPathName()};
    return c;
  }
  return std::nullopt;
}

juce::var AssistantSession::findMcpServer() const {
  juce::StringPairArray extraEnv;
  if (bridgePort_ > 0) extraEnv.set("T3K_BRIDGE_PORT", juce::String(bridgePort_));

  const juce::var configured = settings().getProperty("mcpServer", {});
  if (configured.isObject()) return toAcpServer(kMcpName, configured, extraEnv);

  const juce::String configDir = juce::SystemStats::getEnvironmentVariable("CLAUDE_CONFIG_DIR", {});
  const juce::File claudeJson = configDir.isNotEmpty()
                                    ? juce::File(configDir).getChildFile(".claude.json")
                                    : juce::File::getSpecialLocation(juce::File::userHomeDirectory).getChildFile(".claude.json");
  if (!claudeJson.existsAsFile()) return {};
  const juce::var entry = findServerInClaudeConfig(juce::JSON::parse(claudeJson), kMcpName);
  return entry.isObject() ? toAcpServer(kMcpName, entry, extraEnv) : juce::var();
}

// ---------------------------------------------------------------------------
// Pure helpers
// ---------------------------------------------------------------------------

juce::var AssistantSession::findServerInClaudeConfig(const juce::var& claudeJson, const juce::String& name) {
  const juce::var user = claudeJson.getProperty("mcpServers", {}).getProperty(juce::Identifier(name), {});
  if (user.isObject()) return user;
  if (auto* projects = claudeJson.getProperty("projects", {}).getDynamicObject())
    for (const auto& p : projects->getProperties()) {
      const juce::var entry = p.value.getProperty("mcpServers", {}).getProperty(juce::Identifier(name), {});
      if (entry.isObject()) return entry;
    }
  return {};
}

juce::var AssistantSession::toAcpServer(const juce::String& name, const juce::var& entry,
                                        const juce::StringPairArray& extraEnv) {
  if (!entry.isObject()) return {};
  auto out = obj();
  set(out, "name", name);
  const juce::String url = str(entry, "url");
  if (url.isNotEmpty()) {
    // http / sse: the bridge port can't ride along in the environment here.
    set(out, "type", str(entry, "type") == "sse" ? "sse" : "http");
    set(out, "url", expandEnv(url));
    set(out, "headers", nameValueList(entry.getProperty("headers", {}), {}));
    return out;
  }
  const juce::String command = expandEnv(str(entry, "command"));
  if (command.isEmpty()) return {};
  juce::Array<juce::var> args;
  if (auto* a = entry.getProperty("args", {}).getArray())
    for (const auto& v : *a) args.add(expandEnv(v.toString()));
  set(out, "command", command);
  set(out, "args", args);
  set(out, "env", nameValueList(entry.getProperty("env", {}), extraEnv));
  return out;
}

juce::var AssistantSession::sessionNewParams(const juce::File& cwd, const juce::var& mcpServer, const juce::String& note,
                                             bool standardSystemPrompt) {
  juce::Array<juce::var> disallowed;
  for (const char* t : kDisallowedTools) disallowed.add(t);

  auto permissions = obj();
  // Every tool of our server runs without asking: the user asked for it in
  // the chat, and each change is one undo step in the plugin.
  set(permissions, "allow", arr({juce::String("mcp__") + kMcpName}));
  auto claudeSettings = obj();
  set(claudeSettings, "permissions", permissions);

  auto options = obj();
  set(options, "allowDangerouslySkipPermissions", false);
  set(options, "disallowedTools", disallowed);
  // The built-in tools the session has: only plan mode's exit, so a tool a
  // later Claude Code adds stays off too.
  set(options, "tools", arr({"ExitPlanMode"}));
  set(options, "settings", claudeSettings);
  // Only the server given here: not the user's claude.ai connectors nor the
  // other servers in their Claude Code configuration.
  set(options, "strictMcpConfig", true);
  auto claudeCode = obj();
  set(claudeCode, "options", options);

  auto append = obj();
  set(append, "append", note);
  auto meta = obj();
  set(meta, "systemPrompt", append);  // the Claude adapter's own key
  set(meta, "claudeCode", claudeCode);

  auto params = obj();
  set(params, "cwd", cwd.getFullPathName());
  set(params, "mcpServers", mcpServer.isObject() ? arr({mcpServer}) : juce::var(juce::Array<juce::var>()));
  set(params, "_meta", meta);
  if (standardSystemPrompt) {
    auto text = obj();
    set(text, "type", "text");
    set(text, "text", note);
    auto sp = obj();
    set(sp, "mode", "append");
    set(sp, "content", arr({text}));
    set(params, "systemPrompt", sp);
  }
  return params;
}

bool AssistantSession::isOwnTool(const juce::var& toolCall) {
  const juce::String server =
      toolCall.getProperty("_meta", {}).getProperty("claudeCode", {}).getProperty("mcpServer", {}).getProperty("name", {}).toString();
  if (server.isNotEmpty()) return server == kMcpName;
  // The whole title is the tool's name as the adapter forms it, one word: no
  // room for a command line or a path posing as one of ours.
  const juce::String title = str(toolCall, "title");
  const juce::String prefix = juce::String("mcp__") + kMcpName + "__";
  if (!title.startsWith(prefix)) return false;
  const juce::String tool = title.substring(prefix.length());
  return tool.isNotEmpty() && tool.containsOnly("abcdefghijklmnopqrstuvwxyz0123456789_");
}

juce::String AssistantSession::permissionChoice(const juce::var& params) {
  const bool allow = isOwnTool(params.getProperty("toolCall", {}));
  const auto* options = params.getProperty("options", {}).getArray();
  if (options == nullptr) return {};
  const char* const order[] = {allow ? "allow_once" : "reject_once", allow ? "allow_always" : "reject_always"};
  for (const char* kind : order)
    for (const auto& o : *options)
      if (str(o, "kind") == kind) return str(o, "optionId");
  return {};
}

juce::String AssistantSession::toolLabel(const juce::String& title) {
  juce::String t = title.trim();
  if (t.startsWith("mcp__")) t = t.substring(5).fromFirstOccurrenceOf("__", false, false);
  if (t.isEmpty()) return "a tool";
  return t.replaceCharacter('_', ' ');
}

juce::String AssistantSession::systemNote(int bridgePort) {
  juce::String note;
  note << "You are the Assistant built into the TONE3000 guitar plugin: a chat panel inside the plugin window. "
          "The person is playing through this plugin right now and wants sounds built for them without leaving it.\n"
          "Work only through the tone3000 MCP tools: search the TONE3000 catalog of NAM captures and impulse "
          "responses (search_tones, get_tone, trending_tones, my_tones), read the rig (get_current_rig), load tones "
          "(load_tone), adjust blocks and the faceplate (set_block, set_faceplate, set_stereo), and save presets "
          "(save_preset, only when asked). Look at the current rig before changing it. Every change is one undo step "
          "in the plugin, so act instead of asking for confirmation, then say briefly what you loaded and why.\n";
  if (bridgePort > 0)
    note << "This plugin instance's control bridge is on port " << bridgePort
         << ". Always pass port=" << bridgePort << " to the tools that take a port, so you change this instance "
         << "and not another one.\n";
  note << "Keep replies short: a few sentences of plain text, no tables, no headings. Reply in the language the "
          "person writes in.";
  return note;
}

}  // namespace t3k::ui
