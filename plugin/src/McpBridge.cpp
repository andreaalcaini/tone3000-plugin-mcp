#include "McpBridge.h"

#include "AppData.h"
#include "Processor.h"

#if JUCE_MAC || JUCE_LINUX || JUCE_BSD || JUCE_IOS
#include <sys/stat.h>
#include <unistd.h>
#elif JUCE_WINDOWS
#include <process.h>
#endif

namespace {

constexpr int kDispatchTimeoutMs = 20'000;
// Short enough that teardown (stopThread below) never waits on a stalled client.
constexpr int kSocketTimeoutMs = 3'000;

juce::var errorBody(const juce::String& message) {
  auto* obj = new juce::DynamicObject();
  obj->setProperty("ok", false);
  obj->setProperty("error", message);
  return juce::var(obj);
}

McpBridge::Response error(int status, const juce::String& message) {
  return {status, errorBody(message)};
}

McpBridge::Response ok(juce::DynamicObject* extra = nullptr) {
  juce::DynamicObject::Ptr obj = extra != nullptr ? extra : new juce::DynamicObject();
  obj->setProperty("ok", true);
  return {200, juce::var(obj.get())};
}

int processId() {
#if JUCE_WINDOWS
  return _getpid();
#else
  return static_cast<int>(getpid());
#endif
}

juce::String randomToken() {
  // Two v4 UUIDs (OS-seeded) concatenated: 244 random bits, hex only.
  return (juce::Uuid().toDashedString() + juce::Uuid().toDashedString()).removeCharacters("-");
}

const char* reasonPhrase(int status) {
  switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 503: return "Service Unavailable";
    default: return status >= 500 ? "Internal Server Error" : "Error";
  }
}

bool writeAll(juce::StreamingSocket& socket, const void* data, int size) {
  const char* p = static_cast<const char*>(data);
  while (size > 0) {
    if (socket.waitUntilReady(false, kSocketTimeoutMs) != 1) return false;
    const int n = socket.write(p, size);
    if (n <= 0) return false;
    p += n;
    size -= n;
  }
  return true;
}

void sendResponse(juce::StreamingSocket& socket, const McpBridge::Response& response) {
  const juce::String json = juce::JSON::toString(response.body, true);
  const auto utf8 = json.toRawUTF8();
  const int bodyLen = static_cast<int>(json.getNumBytesAsUTF8());
  juce::String head;
  head << "HTTP/1.1 " << response.status << " " << reasonPhrase(response.status) << "\r\n"
       << "Content-Type: application/json; charset=utf-8\r\n"
       << "Content-Length: " << bodyLen << "\r\n"
       << "Cache-Control: no-store\r\n"
       << "Connection: close\r\n\r\n";
  if (writeAll(socket, head.toRawUTF8(), static_cast<int>(head.getNumBytesAsUTF8())))
    writeAll(socket, utf8, bodyLen);
}

// Parameter value in the parameter's own units (dB, 0..10, choice index,
// 0/1), from either a number or a bool.
float denormalisedValue(juce::RangedAudioParameter& param) {
  return param.convertFrom0to1(param.getValue());
}

}  // namespace

McpBridge::McpBridge(TONE3000Processor& p) : juce::Thread("TONE3000 MCP bridge"), processor(p) {
  token = randomToken();
  for (int candidate = kBasePort; candidate < kBasePort + kPortSpan; ++candidate) {
    auto socket = std::make_unique<juce::StreamingSocket>();
    if (socket->createListener(candidate, "127.0.0.1")) {
      listener = std::move(socket);
      port = candidate;
      break;
    }
  }
  if (listener == nullptr) {
    juce::Logger::writeToLog("[McpBridge] No free port in " + juce::String(kBasePort) + ".." +
                             juce::String(kBasePort + kPortSpan - 1) + "; bridge disabled");
    return;
  }
  writeDiscoveryFile();
  juce::Logger::writeToLog("[McpBridge] Listening on 127.0.0.1:" + juce::String(port));
  startThread();
}

McpBridge::~McpBridge() {
  alive->store(false);
  signalThreadShouldExit();
  if (listener != nullptr) listener->close();
  stopThread(kSocketTimeoutMs + 2000);
  if (discoveryFile != juce::File()) discoveryFile.deleteFile();
}

juce::File McpBridge::discoveryDir() { return t3k::appdata::root().getChildFile("mcp-bridge"); }

void McpBridge::writeDiscoveryFile() {
  const auto dir = discoveryDir();
  if (!dir.createDirectory()) return;
#if !JUCE_WINDOWS
  ::chmod(dir.getFullPathName().toRawUTF8(), 0700);
#endif
  discoveryFile = dir.getChildFile(juce::String(port) + ".json");

  auto* info = new juce::DynamicObject();
  info->setProperty("port", port);
  info->setProperty("token", token);
  info->setProperty("pid", processId());
  info->setProperty("wrapper", juce::AudioProcessor::getWrapperTypeDescription(processor.wrapperType));
  info->setProperty("host", juce::PluginHostType().getHostDescription());
  info->setProperty("started", juce::Time::getCurrentTime().toISO8601(true));
  info->setProperty("version", JucePlugin_VersionString);

  // The folder is owner-only (0700), so the token is never readable by
  // other local users; the file is tightened too once written
  // (replaceWithText writes a temp file and renames it into place).
  discoveryFile.replaceWithText(juce::JSON::toString(juce::var(info), false));
#if !JUCE_WINDOWS
  ::chmod(discoveryFile.getFullPathName().toRawUTF8(), 0600);
#endif
}

void McpBridge::run() {
  auto lastCheck = juce::Time::getMillisecondCounter();
  while (!threadShouldExit()) {
    // Self-heal the discovery file (deleted by hand, by a cleanup, or by a
    // client that mistook a busy instance for a dead one). Checked between
    // connections and at least every few seconds via the ready-wait below.
    if (juce::Time::getMillisecondCounter() - lastCheck > 3000) {
      lastCheck = juce::Time::getMillisecondCounter();
      if (!discoveryFile.existsAsFile()) writeDiscoveryFile();
    }
    if (listener->waitUntilReady(true, 1000) != 1) continue;
    std::unique_ptr<juce::StreamingSocket> client(listener->waitForNextConnection());
    if (threadShouldExit()) break;
    if (client == nullptr) {
      // A listener closed under us (teardown) or a transient accept error.
      wait(50);
      continue;
    }
    serve(*client);
    client->close();
  }
}

void McpBridge::serve(juce::StreamingSocket& client) {
  // --- Read the head (request line + headers) ---
  juce::MemoryBlock raw;
  int headEnd = -1;
  char buffer[8192];
  while (headEnd < 0) {
    if (client.waitUntilReady(true, kSocketTimeoutMs) != 1) return;
    const int n = client.read(buffer, sizeof(buffer), false);
    if (n <= 0) return;
    raw.append(buffer, static_cast<size_t>(n));
    const auto* data = static_cast<const char*>(raw.getData());
    for (size_t i = 3; i < raw.getSize(); ++i)
      if (data[i - 3] == '\r' && data[i - 2] == '\n' && data[i - 1] == '\r' && data[i] == '\n') {
        headEnd = static_cast<int>(i) + 1;
        break;
      }
    if (headEnd < 0 && raw.getSize() > 64 * 1024) return sendResponse(client, error(413, "header too large"));
  }

  const juce::String head(static_cast<const char*>(raw.getData()), static_cast<size_t>(headEnd));
  juce::StringArray lines;
  lines.addTokens(head, "\r\n", "");
  lines.removeEmptyStrings();
  if (lines.isEmpty()) return sendResponse(client, error(400, "empty request"));

  juce::StringArray requestLine;
  requestLine.addTokens(lines[0], " ", "");
  if (requestLine.size() < 2) return sendResponse(client, error(400, "bad request line"));
  const juce::String method = requestLine[0].toUpperCase();
  const juce::String path = requestLine[1].upToFirstOccurrenceOf("?", false, false);

  juce::StringPairArray headers(false);
  for (int i = 1; i < lines.size(); ++i)
    headers.set(lines[i].upToFirstOccurrenceOf(":", false, false).trim().toLowerCase(),
                lines[i].fromFirstOccurrenceOf(":", false, false).trim());

  // --- Gatekeeping ---
  if (headers.containsKey("origin")) return sendResponse(client, error(403, "browser requests are not accepted"));
  if (headers["authorization"] != "Bearer " + token) return sendResponse(client, error(401, "bad or missing token"));

  // --- Body ---
  const int contentLength = headers["content-length"].getIntValue();
  if (contentLength < 0 || contentLength > kMaxBodyBytes) return sendResponse(client, error(413, "body too large"));
  juce::MemoryBlock body(static_cast<const char*>(raw.getData()) + headEnd, raw.getSize() - static_cast<size_t>(headEnd));
  while (static_cast<int>(body.getSize()) < contentLength) {
    if (client.waitUntilReady(true, kSocketTimeoutMs) != 1) return;
    const int n = client.read(buffer, juce::jmin(static_cast<int>(sizeof(buffer)),
                                                 contentLength - static_cast<int>(body.getSize())), false);
    if (n <= 0) return;
    body.append(buffer, static_cast<size_t>(n));
  }

  juce::var json;
  if (contentLength > 0) {
    const auto parsed = juce::JSON::parse(body.toString(), json);
    if (parsed.failed()) return sendResponse(client, error(400, "invalid JSON: " + parsed.getErrorMessage()));
  }

  if (method == "POST" && path == "/takes/save") return sendResponse(client, saveTake(json));
  sendResponse(client, dispatchOnMessageThread(method, path, json));
}

McpBridge::Response McpBridge::dispatchOnMessageThread(const juce::String& method, const juce::String& path,
                                                       const juce::var& body) {
  return runOnMessageThread([this, method, path, body] { return handle(method, path, body); });
}

McpBridge::Response McpBridge::runOnMessageThread(std::function<Response()> fn) {
  struct Pending {
    juce::WaitableEvent done;
    Response response{503, errorBody("plugin is shutting down")};
  };
  auto pending = std::make_shared<Pending>();
  auto flag = alive;
  const bool posted = juce::MessageManager::callAsync([pending, flag, fn = std::move(fn)] {
    if (flag->load()) {
      try {
        pending->response = fn();
      } catch (const std::exception& e) {
        pending->response = error(500, e.what());
      }
    }
    pending->done.signal();
  });
  if (!posted) return error(503, "no message thread");
  // Waited in slices so teardown, which runs on the message thread and so
  // can never serve this request, does not stall on it.
  for (int waited = 0; !pending->done.wait(50); waited += 50)
    if (threadShouldExit() || waited >= kDispatchTimeoutMs) return error(503, "plugin message thread is busy");
  return pending->response;
}

// ---------------------------------------------------------------------------
// Router (message thread)
// ---------------------------------------------------------------------------

McpBridge::Response McpBridge::handle(const juce::String& method, const juce::String& path, const juce::var& body) {
  const auto str = [&body](const char* key) { return body.getProperty(key, {}).toString(); };

  if (method == "GET" && (path == "/status" || path == "/"))
    return {200, statusPayload()};

  if (method == "GET" && path == "/presets") return {200, processor.getPresetList()};

  if (path == "/smart-tuner" || path.startsWith("/smart-tuner/")) {
    auto reply = processor.getSmartTuner().handleRequest(method, path, body);
    return {reply.status, reply.body};
  }

  if (method == "GET" && path == "/snapshots") {
    auto* out = new juce::DynamicObject();
    out->setProperty("snapshots", processor.getSnapshots());
    return ok(out);
  }

  if (method == "GET" && path == "/takes") {
    auto* out = new juce::DynamicObject();
    out->setProperty("recorder", processor.getTakeRecorder().statusVar());
    out->setProperty("takes", TakeRecorder::listTakes(body.getProperty("limit", 50)));
    return ok(out);
  }

  if (method != "POST") return error(404, "unknown endpoint " + method + " " + path);

  if (path == "/load-tone") {
    const juce::var tone = body.getProperty("tone", {});
    if (!tone.isObject()) return error(400, "`tone` (TONE3000 tone object with a `models` array) is required");
    const juce::var models = tone.getProperty("models", {});
    if (!models.isArray() || models.getArray()->isEmpty())
      return error(400, "`tone.models` must hold the model to load (first entry)");

    // The plugin downloads model_url with its own Bearer token (the signed-in
    // UI keeps it fresh). A plugin nobody signed in to yet (an instance whose
    // editor never opened) borrows the caller's credential.
    const juce::String accessToken = str("access_token");
    if (accessToken.isNotEmpty() && processor.getAccessToken().isEmpty()) processor.setAccessToken(accessToken);

    const juce::String side = str("side");
    if (side == "left" || side == "right") processor.setActiveEditChain(side);

    const juce::String toneJson = juce::JSON::toString(tone, true);
    const juce::String replaceId = str("replace_block_id");
    auto* out = new juce::DynamicObject();
    if (replaceId.isNotEmpty()) {
      if (!processor.swapTone(replaceId.toStdString(), toneJson)) {
        delete out;
        return error(400, "could not replace block " + replaceId);
      }
      out->setProperty("block_id", replaceId);
      out->setProperty("replaced", true);
    } else {
      const auto blockId = processor.loadTone(toneJson, str("target_insert_id").toStdString());
      if (blockId.empty()) {
        delete out;
        return error(400, "the plugin rejected the tone");
      }
      out->setProperty("block_id", juce::String(blockId));
    }
    out->setProperty("note", "model download runs in the background; poll /status for loaded/loadFailed");
    return ok(out);
  }

  if (path == "/load-local") {
    const juce::String rawPath = str("path");
    if (!juce::File::isAbsolutePath(rawPath)) return error(400, "`path` must be an absolute path");
    const juce::File file(rawPath);
    if (!file.exists()) return error(400, "no such file or folder: " + rawPath);
    const juce::var result = processor.loadLocalTonePath(file, str("target_insert_id").toStdString());
    if (result.hasProperty("error")) return error(400, result["error"].toString());
    auto* out = new juce::DynamicObject();
    out->setProperty("block_id", result["blockId"]);
    return ok(out);
  }

  if (path == "/set-params") return setParams(body);

  if (path == "/night-mode") {
    // Every field optional: { enabled?, ceiling_db?, squash?, headphone? }.
    const auto setPlain = [this](const char* id, float plain) {
      if (auto* param = processor.getParameters().getParameter(id)) {
        param->beginChangeGesture();
        param->setValueNotifyingHost(param->convertTo0to1(plain));
        param->endChangeGesture();
      }
    };
    const auto asFloat = [](const juce::var& v) {
      return v.isBool() ? (static_cast<bool>(v) ? 1.0f : 0.0f) : static_cast<float>(static_cast<double>(v));
    };
    if (body.hasProperty("ceiling_db")) {
      const float db = asFloat(body["ceiling_db"]);
      if (db < NightMode::kCeilingMinDb || db > NightMode::kCeilingMaxDb)
        return error(400, "`ceiling_db` must be between " + juce::String(NightMode::kCeilingMinDb) + " and " +
                              juce::String(NightMode::kCeilingMaxDb));
      setPlain("nightCeiling", db);
    }
    if (body.hasProperty("squash")) setPlain("nightSquash", juce::jlimit(0.0f, 1.0f, asFloat(body["squash"])));
    if (body.hasProperty("headphone")) setPlain("nightHeadphone", static_cast<bool>(body["headphone"]) ? 1.0f : 0.0f);
    if (body.hasProperty("enabled")) setPlain("nightEnabled", static_cast<bool>(body["enabled"]) ? 1.0f : 0.0f);
    auto* out = new juce::DynamicObject();
    out->setProperty("night", nightPayload());
    return ok(out);
  }

  if (path == "/remove-block") {
    if (!processor.removeChainBlock(str("block_id").toStdString())) return error(400, "unknown block");
    return ok();
  }

  if (path == "/save-preset") {
    const juce::String name = str("name").trim();
    if (name.isEmpty()) return error(400, "`name` is required");
    const juce::var saved = processor.savePreset(name);
    if (!saved.isObject()) return error(500, "could not save the preset");
    auto* out = new juce::DynamicObject();
    out->setProperty("preset", saved);
    out->setProperty("folder", processor.getUserPresetsDir().getFullPathName());
    return ok(out);
  }

  if (path == "/load-preset") {
    if (!processor.loadPreset(str("id"))) return error(400, "unknown preset id");
    return ok();
  }

  if (path.startsWith("/snapshot/")) return snapshot(path.fromFirstOccurrenceOf("/snapshot/", false, false), body);

  if (path == "/recorder") {
    auto& recorder = processor.getTakeRecorder();
    if (body.hasProperty("seconds")) recorder.setLengthSeconds(static_cast<double>(body["seconds"]));
    if (body.hasProperty("enabled")) {
      recorder.setEnabled(static_cast<bool>(body["enabled"]));
      // Allocated at the host rate, known once audio has started.
      if (processor.getSampleRate() > 0.0) recorder.prepare(processor.getSampleRate());
    }
    auto* out = new juce::DynamicObject();
    out->setProperty("recorder", recorder.statusVar());
    return ok(out);
  }

  if (path == "/undo") return processor.undoChain() ? ok() : error(400, "nothing to undo");
  if (path == "/redo") return processor.redoChain() ? ok() : error(400, "nothing to redo");

  return error(404, "unknown endpoint " + method + " " + path);
}

// Quick snapshots. Slots are 1..N on the wire (what the UI shows), 0-based
// in the processor.
McpBridge::Response McpBridge::snapshot(const juce::String& action, const juce::var& body) {
  const int wireSlot = body.getProperty("slot", 0);
  const int slot = wireSlot - 1;
  if (slot < 0 || slot >= TONE3000Processor::kNumSnapshots)
    return error(400, "`slot` must be 1.." + juce::String(TONE3000Processor::kNumSnapshots));
  const juce::String name = body.getProperty("name", {}).toString();

  bool done = false;
  if (action == "save") done = processor.saveSnapshot(slot, name);
  else if (action == "recall") done = processor.recallSnapshot(slot);
  else if (action == "clear") done = processor.clearSnapshot(slot);
  else if (action == "rename") done = processor.renameSnapshot(slot, name);
  else return error(404, "unknown snapshot action " + action);

  if (!done) {
    if (action == "rename") return error(400, "`name` is required");
    if (action == "save") return error(500, "could not save the snapshot");
    return error(400, "snapshot " + juce::String(wireSlot) + " is empty");
  }
  auto* out = new juce::DynamicObject();
  out->setProperty("snapshots", processor.getSnapshots());
  if (action == "recall")
    out->setProperty("note", "models load in the background; poll /status for loaded");
  return ok(out);
}

juce::var McpBridge::parameterList() {
  juce::Array<juce::var> list;
  for (auto* p : processor.getParameters().processor.getParameters()) {
    auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(p);
    if (ranged == nullptr) continue;
    auto* obj = new juce::DynamicObject();
    obj->setProperty("id", ranged->getParameterID());
    obj->setProperty("value", denormalisedValue(*ranged));
    obj->setProperty("text", ranged->getCurrentValueAsText());
    if (auto* b = dynamic_cast<juce::AudioParameterBool*>(ranged)) {
      obj->setProperty("kind", "bool");
      juce::ignoreUnused(b);
    } else if (auto* c = dynamic_cast<juce::AudioParameterChoice*>(ranged)) {
      obj->setProperty("kind", "choice");
      juce::Array<juce::var> choices;
      for (const auto& s : c->choices) choices.add(s);
      obj->setProperty("choices", choices);
    } else {
      const auto& range = ranged->getNormalisableRange();
      obj->setProperty("kind", "float");
      obj->setProperty("min", range.start);
      obj->setProperty("max", range.end);
      obj->setProperty("default", ranged->convertFrom0to1(ranged->getDefaultValue()));
    }
    list.add(juce::var(obj));
  }
  return list;
}

juce::var McpBridge::statusPayload() {
  auto* instance = new juce::DynamicObject();
  instance->setProperty("port", port);
  instance->setProperty("pid", processId());
  instance->setProperty("wrapper", juce::AudioProcessor::getWrapperTypeDescription(processor.wrapperType));
  instance->setProperty("host", juce::PluginHostType().getHostDescription());
  instance->setProperty("version", JucePlugin_VersionString);
  instance->setProperty("signed_in", processor.getAccessToken().isNotEmpty());
  instance->setProperty("sample_rate", processor.getSampleRate());
  instance->setProperty("presets_folder", processor.getUserPresetsDir().getFullPathName());

  auto* out = new juce::DynamicObject();
  out->setProperty("ok", true);
  out->setProperty("instance", juce::var(instance));
  out->setProperty("chain", processor.getChainState(-1));
  out->setProperty("params", parameterList());
  out->setProperty("night", nightPayload());
  out->setProperty("recorder", processor.getTakeRecorder().statusVar());
  return juce::var(out);
}

juce::var McpBridge::nightPayload() {
  auto& apvts = processor.getParameters();
  const auto plain = [&apvts](const char* id) {
    auto* p = apvts.getParameter(id);
    return p != nullptr ? p->convertFrom0to1(p->getValue()) : 0.0f;
  };
  auto* night = new juce::DynamicObject();
  night->setProperty("enabled", plain("nightEnabled") > 0.5f);
  night->setProperty("ceiling_db", plain("nightCeiling"));
  night->setProperty("squash", plain("nightSquash"));
  night->setProperty("headphone", plain("nightHeadphone") > 0.5f);
  night->setProperty("gain_reduction_db", processor.getNightModeReductionDb());
  return juce::var(night);
}

McpBridge::Response McpBridge::saveTake(const juce::var& body) {
  TakeRecorder::SaveRequest request;
  request.seconds = static_cast<double>(body.getProperty("seconds", 60.0));
  request.name = body.getProperty("name", {}).toString();

  const Response snapshot = runOnMessageThread([this] {
    auto* meta = new juce::DynamicObject();
    meta->setProperty("rig", processor.takeRigSnapshot());
    meta->setProperty("source", "mcp");
    return Response{200, juce::var(meta)};
  });
  if (snapshot.status == 200) request.metadata = snapshot.body;

  const juce::var result = processor.getTakeRecorder().save(request);
  return {static_cast<bool>(result.getProperty("ok", false)) ? 200 : 400, result};
}

McpBridge::Response McpBridge::setParams(const juce::var& body) {
  juce::StringArray applied, failed;

  // Faceplate / host parameters, in their own units.
  if (auto* params = body.getProperty("params", {}).getDynamicObject()) {
    for (const auto& prop : params->getProperties()) {
      const juce::String id = prop.name.toString();
      auto* param = processor.getParameters().getParameter(id);
      if (param == nullptr) {
        failed.add(id + " (unknown parameter)");
        continue;
      }
      const float plain = prop.value.isBool() ? (static_cast<bool>(prop.value) ? 1.0f : 0.0f)
                                              : static_cast<float>(static_cast<double>(prop.value));
      param->beginChangeGesture();
      param->setValueNotifyingHost(param->convertTo0to1(plain));
      param->endChangeGesture();
      applied.add(id);
    }
  }

  if (body.hasProperty("stereo")) {
    processor.setStereoMode(static_cast<bool>(body["stereo"]));
    applied.add("stereo");
  }

  // Per-block edits.
  if (auto* blocks = body.getProperty("blocks", {}).getArray()) {
    for (const auto& b : *blocks) {
      const std::string id = b.getProperty("block_id", {}).toString().toStdString();
      const juce::String tag = "block " + juce::String(id) + ".";
      for (const char* key : {"enabled", "normalize", "inputGain", "outputGain", "mix"}) {
        if (!b.hasProperty(key)) continue;
        const juce::var v = b[key];
        const double value = v.isBool() ? (static_cast<bool>(v) ? 1.0 : 0.0) : static_cast<double>(v);
        (processor.setBlockParam(id, key, value) ? applied : failed).add(tag + key);
      }
      if (b.hasProperty("slimSize"))
        (processor.setBlockSlimSize(id, static_cast<double>(b["slimSize"])) ? applied : failed).add(tag + "slimSize");
      if (b.hasProperty("irStereo"))
        (processor.setBlockIrStereo(id, static_cast<bool>(b["irStereo"])) ? applied : failed).add(tag + "irStereo");

      const juce::var eq = b.getProperty("eq", {});
      if (eq.isObject()) {
        if (static_cast<bool>(eq.getProperty("reset", false)))
          (processor.resetBlockEq(id) ? applied : failed).add(tag + "eq.reset");
        if (eq.hasProperty("enabled"))
          (processor.setBlockEqEnabled(id, static_cast<bool>(eq["enabled"])) ? applied : failed).add(tag + "eq.enabled");
        if (eq.hasProperty("pre"))
          (processor.setBlockEqPre(id, static_cast<bool>(eq["pre"])) ? applied : failed).add(tag + "eq.pre");
        if (auto* bands = eq.getProperty("bands", {}).getArray()) {
          for (const auto& band : *bands) {
            const int index = band.getProperty("index", -1);
            (processor.setBlockEqBand(id, index, band) ? applied : failed).add(tag + "eq.band" + juce::String(index));
          }
        }
      }
    }
  }

  auto* out = new juce::DynamicObject();
  juce::Array<juce::var> a, f;
  for (const auto& s : applied) a.add(s);
  for (const auto& s : failed) f.add(s);
  out->setProperty("applied", a);
  out->setProperty("failed", f);
  Response r = ok(out);
  if (!failed.isEmpty() && applied.isEmpty()) r.status = 400;
  if (r.status != 200) r.body.getDynamicObject()->setProperty("ok", false);
  return r;
}
