// The Assistant's pure logic (services/AssistantSession: the ACP session
// parameters, the MCP server hand-over, the permission answers) and the
// AgentProcess pipe round trip. Registered with the other "ui" tests, so
// `UiTestbed --selftest` runs them (T3K_UI_TEST_FILTER=Assistant for these
// alone).
#include <juce_gui_basics/juce_gui_basics.h>

#include "services/AgentProcess.h"
#include "services/AssistantSession.h"

namespace t3k::ui {

namespace {

juce::var parse(const char* json) { return juce::JSON::parse(juce::String(json)); }

juce::String envValue(const juce::var& server, const juce::String& name) {
  if (auto* list = server.getProperty("env", {}).getArray())
    for (const auto& e : *list)
      if (e.getProperty("name", {}).toString() == name) return e.getProperty("value", {}).toString();
  return "<missing>";
}

}  // namespace

class AssistantSessionTests : public juce::UnitTest {
public:
  AssistantSessionTests() : juce::UnitTest("Assistant session", "ui") {}

  void runTest() override {
    beginTest("a Claude Code server entry becomes ACP's, pinned to this instance");
    {
      juce::StringPairArray extra;
      extra.set("T3K_BRIDGE_PORT", "43001");
      const auto entry = parse(R"({"type":"stdio","command":"uv","args":["run","tone3000-mcp"],
                                   "env":{"T3K_API_KEY":"t3k_cs_x","T3K_BRIDGE_PORT":"1","LEFT":"${T3K_SURELY_UNSET_VAR}",
                                          "DEF":"${T3K_SURELY_UNSET_VAR:-fallback}"}})");
      const auto s = AssistantSession::toAcpServer("tone3000", entry, extra);
      expectEquals(s.getProperty("name", {}).toString(), juce::String("tone3000"));
      expectEquals(s.getProperty("command", {}).toString(), juce::String("uv"));
      expectEquals(s.getProperty("args", {}).getArray()->size(), 2);
      expectEquals(envValue(s, "T3K_API_KEY"), juce::String("t3k_cs_x"));
      // Ours wins over the entry's own.
      expectEquals(envValue(s, "T3K_BRIDGE_PORT"), juce::String("43001"));
      expectEquals(envValue(s, "LEFT"), juce::String("${T3K_SURELY_UNSET_VAR}"));
      expectEquals(envValue(s, "DEF"), juce::String("fallback"));

      const auto http = AssistantSession::toAcpServer("tone3000", parse(R"({"type":"http","url":"http://x/mcp"})"), extra);
      expectEquals(http.getProperty("type", {}).toString(), juce::String("http"));
      expect(AssistantSession::toAcpServer("tone3000", parse(R"({"args":[]})"), extra).isVoid());
    }

    beginTest("the user-scope server wins over a project's");
    {
      const auto cfg = parse(R"({"projects":{"/a":{"mcpServers":{"tone3000":{"command":"project"}}}},
                                 "mcpServers":{"tone3000":{"command":"user"}}})");
      expectEquals(AssistantSession::findServerInClaudeConfig(cfg, "tone3000").getProperty("command", {}).toString(),
                   juce::String("user"));
      const auto projectOnly = parse(R"({"projects":{"/a":{"mcpServers":{}},"/b":{"mcpServers":{"tone3000":{"command":"b"}}}}})");
      expectEquals(AssistantSession::findServerInClaudeConfig(projectOnly, "tone3000").getProperty("command", {}).toString(),
                   juce::String("b"));
      expect(AssistantSession::findServerInClaudeConfig(parse("{}"), "tone3000").isVoid());
    }

    beginTest("the session gets our server only, and none of Claude Code's own tools");
    {
      const auto server = parse(R"({"name":"tone3000","command":"uv","args":[],"env":[]})");
      const auto p = AssistantSession::sessionNewParams(juce::File::getSpecialLocation(juce::File::tempDirectory), server,
                                                        "note", false);
      expectEquals(p.getProperty("mcpServers", {}).getArray()->size(), 1);
      const auto options = p["_meta"]["claudeCode"]["options"];
      expect(static_cast<bool>(options["strictMcpConfig"]));
      expect(!static_cast<bool>(options["allowDangerouslySkipPermissions"]));
      for (const char* tool : {"Bash", "Write", "Edit", "Read", "WebFetch", "WebSearch", "Task"})
        expect(options["disallowedTools"].getArray()->contains(tool), tool);
      expectEquals(options["tools"].getArray()->size(), 1);
      expect(options["settings"]["permissions"]["allow"].getArray()->contains("mcp__tone3000"));
      expectEquals(p["_meta"]["systemPrompt"]["append"].toString(), juce::String("note"));
      expect(!p.hasProperty("systemPrompt"));
      const auto standard = AssistantSession::sessionNewParams({}, {}, "note", true);
      expectEquals(standard["systemPrompt"]["mode"].toString(), juce::String("append"));
      expectEquals(standard.getProperty("mcpServers", {}).getArray()->size(), 0);
    }

    beginTest("TONE3000 tools are allowed, anything else refused");
    {
      const auto ask = [](const char* toolCall) {
        auto params = parse(R"({"options":[{"optionId":"yes","kind":"allow_once"},{"optionId":"always","kind":"allow_always"},
                                            {"optionId":"no","kind":"reject_once"}]})");
        params.getDynamicObject()->setProperty("toolCall", parse(toolCall));
        return AssistantSession::permissionChoice(params);
      };
      expectEquals(ask(R"({"title":"mcp__tone3000__load_tone"})"), juce::String("yes"));
      expectEquals(ask(R"({"title":"anything","_meta":{"claudeCode":{"mcpServer":{"name":"tone3000"}}}})"),
                   juce::String("yes"));
      expectEquals(ask(R"({"title":"Bash rm -rf /"})"), juce::String("no"));
      expectEquals(ask(R"({"title":"mcp__tone3000__x; rm -rf /"})"), juce::String("no"));
      expectEquals(ask(R"({"title":"mcp__tone3000__load_tone","_meta":{"claudeCode":{"mcpServer":{"name":"other"}}}})"),
                   juce::String("no"));
      expectEquals(ask(R"({"title":"mcp__other__load_tone"})"), juce::String("no"));
      // Nothing to refuse with: no answer (the session cancels).
      auto onlyAllow = parse(R"({"toolCall":{"title":"Bash"},"options":[{"optionId":"yes","kind":"allow_once"}]})");
      expect(AssistantSession::permissionChoice(onlyAllow).isEmpty());
    }

    beginTest("tool titles read as words");
    expectEquals(AssistantSession::toolLabel("mcp__tone3000__search_tones"), juce::String("search tones"));
    expectEquals(AssistantSession::toolLabel("Fetch"), juce::String("Fetch"));
    expectEquals(AssistantSession::toolLabel(""), juce::String("a tool"));

    beginTest("the system note pins the instance's port");
    expect(AssistantSession::systemNote(43002).contains("port=43002"));
    expect(!AssistantSession::systemNote(0).contains("port="));

#if !JUCE_WINDOWS
    beginTest("a child process echoes a line back through the pipes");
    {
      AgentProcess process;
      juce::StringArray lines;
      bool exited = false;
      process.onLine = [&](const juce::String& line) { lines.add(line); };
      process.onExit = [&] { exited = true; };
      juce::String error;
      const bool started = process.start({"/bin/sh", "-c", "read l; echo \"got $l\"; echo oops >&2; exit 0"},
                                         juce::File::getSpecialLocation(juce::File::tempDirectory), {}, error);
      expect(started, error);
      expect(process.writeLine(juce::String::fromUTF8("{\"x\":\"\xc3\xa8\"}")));
      for (int i = 0; i < 200 && !exited; ++i) juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
      expect(exited);
      expectEquals(lines.size(), 1);
      expectEquals(lines[0], juce::String::fromUTF8("got {\"x\":\"\xc3\xa8\"}"));
      expectEquals(process.errorTail(), juce::String("oops"));
      process.stop();
      expect(!process.writeLine("late"));

      juce::String err2;
      expect(!AgentProcess().start({}, {}, {}, err2));
    }
#endif
  }
};
static AssistantSessionTests assistantSessionTests;

}  // namespace t3k::ui
