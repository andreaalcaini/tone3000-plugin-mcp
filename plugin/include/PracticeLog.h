// Practice diary: records how long you play and with which tones.
//
// Every kTickMs the message thread reads the processor's PracticeMeter and
// credits the time played since the last tick to the rig loaded right now
// (the enabled tone blocks of every lane). About once a minute, and when the
// plugin closes, the credited time is appended as JSON lines to
// <app-data>/practice/<YYYY-MM>.jsonl, one line per rig:
//
//   {"v":1,"start":"2026-12-13T21:04:10.000+01:00","end":"...","played_s":41.5,
//    "pid":1234,"wrapper":"Standalone","host":"Unknown",
//    "rig":[{"tone_id":123,"title":"...","gear":"amp","format":"nam","model":"Crunch"}]}
//
// Nothing is written for minutes nobody played. The MCP server
// (mcp-server/src/tone3000_mcp/diary.py) reads the files to report stats
// and pick a tone of the day. Opt out with T3K_PRACTICE_LOG=0.
#pragma once

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <map>

class TONE3000Processor;

class PracticeLog : private juce::Timer {
public:
  static constexpr int kTickMs = 15'000;
  static constexpr int kFlushMs = 60'000;

  explicit PracticeLog(TONE3000Processor& processor);
  ~PracticeLog() override;

  static juce::File folder();

  // The enabled tone blocks of a getChainState() payload, as the compact
  // `rig` array of a log line. Public for tests.
  static juce::var rigFromChainState(const juce::var& chainState);

  // Credit `seconds` to `rig` (message thread; the timer calls it).
  void credit(const juce::var& rig, double seconds);
  // Append everything credited so far and start a new segment.
  void flush();

private:
  void timerCallback() override;

  struct Pending {
    juce::var rig;
    double seconds = 0.0;
  };

  TONE3000Processor& processor;
  double lastPlayed = 0.0;
  juce::var lastRig;  // the rig at the last tick
  juce::Time segmentStart;
  juce::uint32 lastFlushMs = 0;
  std::map<juce::String, Pending> pending;  // keyed by the rig's JSON
};
