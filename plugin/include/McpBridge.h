// Local control bridge for the TONE3000 MCP server (mcp-server/).
//
// A tiny HTTP/1.1 JSON server on 127.0.0.1 that lets an external process (the
// MCP server Claude Desktop / Claude Code talks to) read the running rig and
// drive it: load a TONE3000 tone or a local .nam/.wav into the chain, set
// faceplate and per-block parameters, save/load presets, undo/redo.
//
// Design points:
//  - Loopback only. The first free port in [kBasePort, kBasePort + kPortSpan)
//    is taken, so every instance in a DAW session gets its own.
//  - Every request needs `Authorization: Bearer <token>`, a random per-instance
//    secret written (with the port) to a discovery file under the app-data
//    root (<root>/mcp-bridge/<port>.json), readable by the local user only.
//    Requests carrying an Origin header are refused, so a web page in the
//    user's browser cannot drive the plugin.
//  - Socket I/O runs on the bridge's own thread; every Processor call is
//    bounced onto the JUCE message thread (where the plugin UI calls the same
//    API), so chainMutex, undo history and the background model loader see
//    exactly the traffic they see from the editor. The UI's ChainStore polls
//    the chain revision, so it picks up bridge edits on its own.
//  - Works with the editor closed (a plugin instance inside a DAW).
//
// Endpoints (JSON in, JSON out; see mcp-server/README.md):
//   GET  /status        instance info, chain state, faceplate parameters
//   GET  /presets       preset list
//   POST /load-tone     { tone, target_insert_id?, replace_block_id?, side?, access_token? }
//   POST /load-local    { path, target_insert_id? }
//   POST /set-params    { params?: {id: value}, blocks?: [...], stereo?: bool }
//   POST /night-mode    { enabled?, ceiling_db?, squash?, headphone? }
//   POST /remove-block  { block_id }
//   POST /save-preset   { name }
//   POST /load-preset   { id }
//   POST /undo, /redo
//   GET  /smart-tuner, POST /smart-tuner, /smart-tuner/strings-changed,
//        /smart-tuner/reset   (SmartTuner.h)
//   GET  /snapshots                 quick snapshot slots (1-based on the wire)
//   POST /snapshot/save    { slot, name? }
//   POST /snapshot/recall  { slot }
//   POST /snapshot/clear   { slot }
//   POST /snapshot/rename  { slot, name }
//   GET  /takes         take recorder state + saved takes, newest first
//   POST /takes/save    { seconds?, name? }  save the last N seconds as a take
//   POST /recorder      { enabled?, seconds? }  switch the take recorder / set its length
#pragma once

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <functional>
#include <memory>

class TONE3000Processor;

class McpBridge : private juce::Thread {
public:
  static constexpr int kBasePort = 43000;
  static constexpr int kPortSpan = 32;
  static constexpr int kMaxBodyBytes = 64 * 1024 * 1024;

  explicit McpBridge(TONE3000Processor& processor);
  ~McpBridge() override;

  // 0 when no port could be bound (the bridge is then inert).
  int getPort() const { return port; }

  // Where discovery files live: <app-data root>/mcp-bridge.
  static juce::File discoveryDir();

  // The request router, socket-free so tests can drive it directly. Runs on
  // the caller's thread; the bridge thread calls it via the message thread.
  struct Response {
    int status = 200;
    juce::var body;
  };
  Response handle(const juce::String& method, const juce::String& path, const juce::var& body);

private:
  void run() override;
  void serve(juce::StreamingSocket& client);
  Response dispatchOnMessageThread(const juce::String& method, const juce::String& path,
                                   const juce::var& body);
  Response runOnMessageThread(std::function<Response()> fn);
  // POST /takes/save: the copy and the WAV writes run on the bridge thread
  // (only the rig snapshot hops to the message thread), so a long take never
  // stalls the UI.
  Response saveTake(const juce::var& body);
  void writeDiscoveryFile();

  juce::var statusPayload();
  juce::var parameterList();
  juce::var nightPayload();
  Response setParams(const juce::var& body);
  Response snapshot(const juce::String& action, const juce::var& body);

  TONE3000Processor& processor;
  std::unique_ptr<juce::StreamingSocket> listener;
  int port = 0;
  juce::String token;
  juce::File discoveryFile;
  // Cleared (on the message thread) before teardown, so a request already
  // queued with callAsync never touches a dying processor.
  std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};
