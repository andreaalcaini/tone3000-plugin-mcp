// Smart tuner: notices when the guitar drifts out of tune while you play,
// and keeps track of how worn the strings are.
//
// Unlike the tuner screen (TunerDetector, only on while the screen is up),
// the smart tuner listens in the background whenever it is enabled. It owns
// its own TunerDetector fed from the raw input, and a message-thread timer
// reads it a few times a second:
//
//  - TuningDrift splits the readings into notes and keeps only clean,
//    sustained ones (no attack transient, no bend or vibrato). Each kept note
//    gives a deviation in cents from equal temperament at the reference
//    pitch. The median over the recent notes is the overall drift; notes on
//    the pitch of an open string of the tuning (the notes most often played
//    as open strings) give a per-string estimate.
//  - When the overall drift or a string passes the threshold, an alert is
//    raised (shown as a toast in the editor, listed for the MCP bridge).
//    Opening and closing the tuner screen counts as retuning: the drift
//    history starts over.
//  - StringWear turns played time (input above a level), days since the last
//    string change and how often the guitar drifted into a suggestion of
//    when to change strings.
//
// Settings and string stats live in <app-data>/smart-tuner.json, shared by
// every instance (the guitar is the same whichever DAW track it goes into).
// Each instance merges its played time into the file periodically.
#pragma once

#include "TunerDetector.h"

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <atomic>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

namespace smarttuner {

// Open-string MIDI notes, lowest string first. Names: standard, eb, d,
// drop-d, drop-c, open-g, open-d, dadgad, 7-standard. Empty when unknown.
std::vector<int> tuningPreset(const juce::String& name);
// "E2", "F#3", "Bb1" → MIDI note; -1 when it does not parse.
int parseNoteName(const juce::String& name);
juce::String noteName(int midi);

struct DriftSettings {
  double referenceHz = 440.0;
  double thresholdCents = 10.0;
  std::vector<int> openStrings{40, 45, 50, 55, 59, 64};  // standard E
};

// Pure analysis: readings in, drift estimate out. No timers, no files.
class TuningDrift {
public:
  static constexpr double kMinConfidence = 0.88;
  static constexpr double kAttackMs = 120.0;       // skipped: a plucked string starts sharp
  static constexpr double kSettledSpanMs = 900.0;  // analysed after the attack
  static constexpr double kMinSettledMs = 250.0;
  static constexpr int kMinReadings = 4;
  static constexpr double kMaxSpreadCents = 8.0;   // more is a bend or vibrato
  static constexpr size_t kMaxNotes = 48;
  static constexpr size_t kMaxPerString = 8;
  static constexpr double kMaxAgeMs = 10.0 * 60.0 * 1000.0;
  static constexpr size_t kMinNotesOverall = 8;
  static constexpr size_t kMinNotesPerString = 3;

  struct StringDrift {
    int index = 0;  // 0 = lowest string
    int midi = 0;
    double cents = 0;
    size_t samples = 0;
    bool outOfTune = false;
  };

  struct Snapshot {
    size_t notes = 0;
    std::optional<double> overallCents;
    bool overallOut = false;
    std::vector<StringDrift> strings;  // every string, with or without data
    bool anyOut() const;
  };

  void setSettings(const DriftSettings& s);
  const DriftSettings& settings() const { return settings_; }

  // One detector reading. frequency 0 (or low confidence) ends the note.
  void addReading(double frequency, double confidence, double nowMs);
  void reset();
  Snapshot snapshot(double nowMs) const;

private:
  struct Note {
    int midi;
    double cents;
    double timeMs;
  };
  void closeSegment();
  void expire(double nowMs);

  DriftSettings settings_;
  std::deque<Note> notes_;
  std::vector<std::deque<Note>> perString_;
  // Current note being heard.
  int segMidi_ = -1;
  double segStartMs_ = 0;
  std::vector<std::pair<double, double>> seg_;  // (time, cents)
};

struct WearLimits {
  double changeAfterHours = 100.0;
  double changeAfterDays = 90.0;
};

struct WearInput {
  bool changeKnown = false;
  double daysSinceChange = 0;
  double playedHours = 0;
  int settledAlerts = 0;  // drift alerts after the break-in hours
};

struct WearAdvice {
  juce::String status;  // unknown | new | good | change_soon | change_now
  juce::StringArray reasons;
  std::optional<double> hoursLeft;
};

constexpr double kBreakInHours = 2.0;
WearAdvice adviseStrings(const WearInput& in, const WearLimits& limits);

}  // namespace smarttuner

class SmartTuner : private juce::Timer {
public:
  // `mainTunerOpen` says whether the tuner screen is up (then the smart
  // tuner pauses, and closing it counts as a retune). `settingsFile` is
  // where settings and string stats persist; tests pass a temp file.
  SmartTuner(std::function<bool()> mainTunerOpen, juce::File settingsFile = defaultFile());
  ~SmartTuner() override;

  static juce::File defaultFile();

  void prepare(double sampleRate) { detector.prepare(sampleRate); }

  // Real-time thread: cheap ring-buffer copy, only while enabled.
  void pushSamples(const float* samples, int numSamples) {
    if (enabled.load(std::memory_order_relaxed)) detector.pushSamples(samples, numSamples);
  }

  // Message thread. Starts the timer (loads the settings file first).
  void start();

  // Newest alert for the editor's toast: { id, message, kind, time_ms }
  // (void when none yet). `id` grows by one per alert.
  juce::var latestAlert() const;

  // The bridge's /smart-tuner endpoints (message thread).
  struct Reply {
    int status = 200;
    juce::var body;
  };
  Reply handleRequest(const juce::String& method, const juce::String& path, const juce::var& body);

  // Exposed for tests: one analysis step at `nowMs` with a given reading.
  void stepForTesting(double frequency, double confidence, double levelDb, double nowMs) {
    step(frequency, confidence, levelDb, nowMs);
  }
  juce::var statusForTesting(double nowMs) { return status(nowMs); }
  void flushForTesting() { flush(true); }

private:
  static constexpr int kTickMs = 50;
  static constexpr int kIdleTickMs = 1000;
  static constexpr double kPlayingLevelDb = -48.0;
  static constexpr double kAlertCooldownMs = 5.0 * 60.0 * 1000.0;
  static constexpr double kFlushEveryMs = 30.0 * 1000.0;
  static constexpr size_t kMaxAlerts = 10;

  void timerCallback() override;
  void step(double frequency, double confidence, double levelDb, double nowMs);
  void raiseAlert(const juce::String& kind, const juce::String& message, double nowMs);
  juce::String driftSignature(const smarttuner::TuningDrift::Snapshot& snap) const;
  juce::String driftMessage(const smarttuner::TuningDrift::Snapshot& snap) const;
  void checkStrings(double nowMs);

  juce::var status(double nowMs);
  juce::var configVar() const;
  Reply configure(const juce::var& body);
  Reply stringsChanged(const juce::var& body);

  // Persistence: the file is shared with other instances, so every write
  // re-reads it, merges this instance's deltas and writes it back.
  void load();
  void flush(bool force);
  juce::var readFile() const;
  void writeFile(const juce::var& data);
  smarttuner::WearInput wearInput() const;

  std::function<bool()> mainTunerOpen;
  juce::File file;
  TunerDetector detector;
  smarttuner::TuningDrift drift;
  std::atomic<bool> enabled{true};
  bool loaded = false;

  // Settings (mirrors the file).
  smarttuner::WearLimits limits;
  juce::String tuningName = "standard";
  juce::String guitar;
  // String stats as last read from the file, plus what this instance added
  // since (merged in on flush).
  juce::String changedAt;  // ISO 8601, empty when never set
  double fileSeconds = 0, pendingSeconds = 0;
  int fileAlerts = 0, pendingAlerts = 0;
  int fileSettledAlerts = 0, pendingSettledAlerts = 0;
  int fileTuneUps = 0, pendingTuneUps = 0;
  juce::String lastStringsNotice;  // ISO date of the last string toast

  double lastTickMs = 0;
  double lastFlushMs = 0;
  bool tunerWasOpen = false;
  juce::String lastSignature;
  double lastAlertMs = -1.0e12;
  int nextAlertId = 1;
  std::deque<juce::var> alerts;
};
