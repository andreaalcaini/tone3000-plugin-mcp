// A child process the editor talks to over its standard input and output,
// one line of text per message: what the Assistant (AssistantSession) needs
// to run an Agent Client Protocol adapter such as Claude Code's
// (`claude-agent-acp`). juce::ChildProcess reads a child's output but cannot
// write to its input, hence this class.
//
// Lines arrive on the message thread (onLine), never after the object is
// gone. Standard error is kept (the last few KB) so a failed start can say
// why. The child gets its own process group (POSIX) or a kill-on-close job
// object (Windows), so stopping it also stops what it started (the Claude
// Code CLI, the MCP servers).
#pragma once

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <functional>
#include <memory>

namespace t3k::ui {

class AgentProcess {
public:
  AgentProcess();
  ~AgentProcess();

  // One complete line of the child's standard output (no line ending).
  std::function<void(const juce::String& line)> onLine;
  // The child's output closed (it exited or crashed). Once per start.
  std::function<void()> onExit;

  // argv[0] is an absolute path to the program. `extraPath` folders go in
  // front of the child's PATH (a host started from the macOS Dock has a
  // bare PATH, where `#!/usr/bin/env node` finds nothing). False with
  // `error` set when the process could not start.
  bool start(const juce::StringArray& argv, const juce::File& workingDir, const juce::StringArray& extraPath,
             juce::String& error);
  // Writes `line` plus "\n". False when the child is gone.
  bool writeLine(const juce::String& line);
  // Ends the child and whatever it started. Safe to call twice.
  void stop();
  bool running() const;
  // The tail of the child's standard error.
  juce::String errorTail() const;

  // Platform state (AgentProcess.cpp); public only so its reader threads
  // can share part of it.
  struct Impl;

private:
  std::unique_ptr<Impl> impl_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

  JUCE_DECLARE_NON_COPYABLE(AgentProcess)
};

}  // namespace t3k::ui
