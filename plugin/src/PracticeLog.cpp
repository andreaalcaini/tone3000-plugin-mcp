#include "PracticeLog.h"

#include "AppData.h"
#include "Processor.h"

#if JUCE_WINDOWS
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

// Less than this, between two flushes, is a stray pluck or a knock on the
// guitar, not practice.
constexpr double kMinSecondsToLog = 1.0;

int processId() {
#if JUCE_WINDOWS
  return _getpid();
#else
  return static_cast<int>(getpid());
#endif
}

}  // namespace

PracticeLog::PracticeLog(TONE3000Processor& p) : processor(p) {
  lastPlayed = processor.getPracticeMeter().playedSeconds();
  segmentStart = juce::Time::getCurrentTime();
  lastFlushMs = juce::Time::getMillisecondCounter();
  startTimer(kTickMs);
}

PracticeLog::~PracticeLog() {
  stopTimer();
  // The last partial minute goes to the rig seen at the last tick: the chain
  // may already be half torn down, so it is not read again here.
  const double now = processor.getPracticeMeter().playedSeconds();
  if (now > lastPlayed && lastRig.isArray()) credit(lastRig, now - lastPlayed);
  lastPlayed = now;
  flush();
}

juce::File PracticeLog::folder() { return t3k::appdata::root().getChildFile("practice"); }

juce::var PracticeLog::rigFromChainState(const juce::var& chainState) {
  juce::Array<juce::var> rig;
  for (const char* lane : {"chainHead", "chain", "chainRight", "chainTail"}) {
    const auto* items = chainState.getProperty(lane, {}).getArray();
    if (items == nullptr) continue;
    for (const auto& item : *items) {
      if (item.getProperty("kind", {}).toString() != "tone") continue;
      if (!static_cast<bool>(item.getProperty("params", {}).getProperty("enabled", true))) continue;
      const juce::var tone = item.getProperty("tone", {});
      if (!tone.isObject()) continue;

      auto* entry = new juce::DynamicObject();
      if (static_cast<bool>(tone.getProperty("local", false))) {
        entry->setProperty("local", true);
      } else {
        entry->setProperty("tone_id", tone.getProperty("id", {}));
      }
      entry->setProperty("title", tone.getProperty("title", {}));
      entry->setProperty("gear", tone.getProperty("gear", {}));
      entry->setProperty("format", tone.getProperty("format", {}));
      const juce::var activeModel = item.getProperty("activeModelId", {});
      if (const auto* models = tone.getProperty("models", {}).getArray())
        for (const auto& m : *models)
          if (m.getProperty("id", {}) == activeModel) entry->setProperty("model", m.getProperty("name", {}));
      rig.add(juce::var(entry));
    }
  }
  return rig;
}

void PracticeLog::credit(const juce::var& rig, double seconds) {
  if (seconds <= 0.0) return;
  auto& slot = pending[juce::JSON::toString(rig, true)];
  slot.rig = rig;
  slot.seconds += seconds;
}

void PracticeLog::timerCallback() {
  const double now = processor.getPracticeMeter().playedSeconds();
  const double played = now - lastPlayed;
  lastPlayed = now;
  lastRig = rigFromChainState(processor.getChainState(-1));
  credit(lastRig, played);

  if (juce::Time::getMillisecondCounter() - lastFlushMs >= static_cast<juce::uint32>(kFlushMs)) flush();
}

void PracticeLog::flush() {
  const auto end = juce::Time::getCurrentTime();
  lastFlushMs = juce::Time::getMillisecondCounter();

  juce::String lines;
  for (const auto& [key, slot] : pending) {
    if (slot.seconds < kMinSecondsToLog) continue;
    auto* line = new juce::DynamicObject();
    line->setProperty("v", 1);
    line->setProperty("start", segmentStart.toISO8601(true));
    line->setProperty("end", end.toISO8601(true));
    line->setProperty("played_s", std::round(slot.seconds * 10.0) / 10.0);
    line->setProperty("pid", processId());
    line->setProperty("wrapper", juce::AudioProcessor::getWrapperTypeDescription(processor.wrapperType));
    line->setProperty("host", juce::PluginHostType().getHostDescription());
    line->setProperty("rig", slot.rig);
    lines << juce::JSON::toString(juce::var(line), true) << "\n";
  }
  pending.clear();
  segmentStart = end;
  if (lines.isEmpty()) return;

  const auto dir = folder();
  if (!dir.createDirectory()) return;
  // One file per month keeps every file small; append only, so several
  // instances (one per DAW track) can share it.
  const auto file = dir.getChildFile(end.formatted("%Y-%m") + ".jsonl");
  if (!file.appendText(lines, false, false, "\n"))
    juce::Logger::writeToLog("[PracticeLog] could not write " + file.getFullPathName());
}
