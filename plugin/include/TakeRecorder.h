// Always-on take recorder ("record and listen back").
//
// While enabled, the audio thread keeps the last few minutes of playing in a
// ring buffer: the dry instrument (DI, mono, as it reaches the plugin, before
// input gain, gate and pitch shift) and the processed output (stereo, after
// the output level). Nothing touches disk until someone asks: the header's
// record button, or the MCP bridge (save_take). A save copies the newest N
// seconds out and writes them as a take:
//
//   <takes folder>/<stamp>[ name].wav      processed output, stereo, 24-bit
//   <takes folder>/<stamp>[ name] DI.wav   dry input, mono, 24-bit (re-amp it)
//   <takes folder>/<stamp>[ name].json     metadata (length, rate, rig, peaks)
//
// The takes folder is <Documents>/TONE3000/Takes (T3K_TAKES_DIR overrides).
//
// Threading:
//  - push() is real-time safe: no locks it can block on, no allocation. It
//    only try-locks the swap lock, which non-audio threads hold just long
//    enough to swap the buffer (enable/resize/prepare); a block that lands
//    in that instant is simply not recorded.
//  - Saving and reconfiguring run on any non-audio thread and serialise on
//    configLock, so a save never sees its buffer freed under it. A save
//    copies at most capacity - slack samples, so the audio thread (which
//    keeps writing during the copy) never laps the region being read.
#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_core/juce_core.h>

#include <atomic>
#include <functional>
#include <memory>

class TakeRecorder {
public:
  static constexpr double kDefaultSeconds = 180.0;
  static constexpr double kMinSeconds = 10.0;
  static constexpr double kMaxSeconds = 600.0;
  // Headroom kept unread behind the write head while a save copies.
  static constexpr double kSlackSeconds = 2.0;
  // Below this the capture counts as silence and is not saved (-80 dBFS).
  static constexpr float kSilencePeak = 1.0e-4f;

  TakeRecorder();
  ~TakeRecorder();

  // Non-audio threads. prepare() (re)allocates for the host rate when
  // enabled; setEnabled(false) frees the buffer.
  void prepare(double sampleRate);
  void setEnabled(bool enabled);
  void setLengthSeconds(double seconds);

  bool isEnabled() const { return enabled.load(); }
  double lengthSeconds() const { return lengthSec.load(); }
  double sampleRate() const { return rate.load(); }
  // How much playing is in the buffer right now (grows to lengthSeconds()).
  double bufferedSeconds() const;

  // Audio thread, once each per callback, in this order: pushDry() with one
  // channel of the raw input (before anything processes it), then pushWet()
  // with the processed output (the same pointer twice for a mono output),
  // which advances the write head.
  void pushDry(const float* dry, int numSamples) noexcept;
  void pushWet(const float* wetL, const float* wetR, int numSamples) noexcept;

  struct SaveRequest {
    double seconds = 60.0;   // newest N seconds; clamped to what is buffered
    juce::String name;       // optional label appended to the file names
    juce::var metadata;      // extra JSON stored in the sidecar (rig, ...)
  };
  // Any non-audio thread; blocks while it copies and writes (fractions of a
  // second for a few minutes). Returns { ok, id, wav, di_wav, json, seconds,
  // sample_rate, peak_db, di_peak_db } or { ok: false, error }.
  juce::var save(const SaveRequest& request);
  // Same, on the recorder's own worker thread; `done` runs on the message
  // thread unless the recorder was destroyed first.
  void saveAsync(SaveRequest request, std::function<void(juce::var)> done);

  // The folder takes are written to (created on first save).
  static juce::File takesDir();
  // Takes in the folder, newest first: { id, wav, di_wav?, json?, bytes,
  // modified, meta? }.
  static juce::var listTakes(int limit = 50);

  juce::var statusVar() const;

private:
  struct Storage {
    Storage(int capacitySamples);
    juce::AudioBuffer<float> planes;  // 0 = dry, 1 = wet L, 2 = wet R
    int capacity = 0;
  };

  void rebuild();  // configLock held
  void writePlane(int plane, const float* data, int numSamples) noexcept;  // swapLock held

  juce::CriticalSection configLock;
  juce::SpinLock swapLock;
  std::unique_ptr<Storage> storage;       // swapped under both locks
  std::atomic<juce::int64> written{0};    // samples pushed since (re)build
  std::atomic<bool> enabled{false};
  std::atomic<double> lengthSec{kDefaultSeconds};
  std::atomic<double> rate{0.0};

  juce::ThreadPool saver{1};
  std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
};
