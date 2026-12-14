#pragma once

#include <array>
#include <atomic>
#include <cstdint>

#include <juce_audio_basics/juce_audio_basics.h>

/**
 * Preset volume leveling: every preset plays at the same loudness, so
 * switching presets never jumps the volume in the headphones.
 *
 * Per-block normalization (NAM loudness metadata, IR unit energy) levels
 * single captures, but a whole rig still lands wherever its pedals, EQs, cab
 * pads, mixes and block gains put it. This stage measures what the rig
 * actually outputs while the user plays, and trims it to one target.
 *
 * Why it learns from the player and then locks (the Auto Balance approach,
 * not an AGC): NAM rigs are nonlinear, so a synthetic test signal says
 * little about how a rig sounds under a real pick attack; and a continuous
 * leveler would chase the player's dynamics (a swell, a palm-muted chug, a
 * solo boost the user dialled in on purpose). So a rig is measured once,
 * from a few seconds of real playing, and the trim it earns is then held
 * fixed: it travels with the chain snapshot (presets, undo, DAW sessions)
 * and is restored instantly on the next load.
 *
 * Measurement: ITU-R BS.1770 loudness (K-weighting, 400 ms momentary blocks
 * on a 100 ms hop, channel energies summed). Only blocks above an absolute
 * playing gate count, and the result is the gated mean over the blocks
 * within 10 LU of it (the BS.1770 relative gate), so silences between
 * phrases and amp hiss never dilute it. While learning, a provisional trim
 * follows the running estimate (gliding), and the trim locks after
 * kLearnSeconds of playing.
 *
 * Threading: the message thread posts commands (learn / lock / enable) by
 * writing their payload, then bumping an atomic sequence number; the audio
 * thread picks up the newest command at the top of process(). Status is
 * published back through atomics. Nothing allocates or locks.
 */
class PresetLevel {
public:
  static constexpr float kTargetLufs = -18.0f;
  static constexpr float kMaxTrimDb = 24.0f;
  static constexpr double kLearnSeconds = 6.0;
  // Blocks quieter than this (momentary LUFS) are silence / noise, not playing.
  static constexpr float kPlayingGateLufs = -50.0f;
  static constexpr float kRelativeGateLu = 10.0f;

  enum class State : int { Off = 0, Learning = 1, Locked = 2 };

  void prepare(double sampleRate);

  // Message thread. Disabled, the stage is a unity pass-through that neither
  // measures nor forgets: the rig's learn state (and a locked trim) comes
  // back as it was when it is enabled again. `snap` jumps straight to the trim instead of gliding
  // (restores run under a muted splice, so the jump is inaudible there).
  void setEnabled(bool enabled);
  void learn();
  void lock(float trimDb, bool snap);

  // Audio thread: measure (when `measure` is set and learning) and apply the
  // trim in place. `r` may be null (mono buffer).
  void process(float* l, float* r, int numSamples, bool measure) noexcept;

  // Any thread.
  // Off while disabled, whatever the rig's learn state is.
  State state() const noexcept {
    return enabled() ? static_cast<State>(state_.load(std::memory_order_acquire)) : State::Off;
  }
  bool enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
  // The trim currently aimed at (provisional while learning).
  float trimDb() const noexcept { return trimDb_.load(std::memory_order_relaxed); }
  // Share of kLearnSeconds of playing heard so far (1 once locked).
  float progress() const noexcept { return progress_.load(std::memory_order_relaxed); }
  // Bumped every time a learn completes and locks; lets the message thread
  // notice "a new trim was learned" without a callback from the audio thread.
  std::uint32_t learnedCount() const noexcept { return learnedCount_.load(std::memory_order_acquire); }

  // K-weighting filter coefficients at `sampleRate` (BS.1770 stage 1 high
  // shelf + stage 2 high pass, re-derived for any rate the way libebur128
  // does). Exposed for the tests.
  struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
  };
  static Biquad shelfFor(double sampleRate);
  static Biquad highPassFor(double sampleRate);

private:
  enum class Command : int { None = 0, Learn, Lock };

  struct FilterState {
    double s1 = 0, s2 = 0;
  };
  static double tick(const Biquad& c, FilterState& s, double x) noexcept;

  void applyCommand() noexcept;
  void resetMeasurement() noexcept;
  void endHop() noexcept;
  // Gated integrated loudness of what was heard so far (LUFS), or NaN.
  double integratedLufs() const noexcept;
  void aimAt(float trimDb, bool snap) noexcept;

  // Commands (message thread -> audio thread).
  std::atomic<std::uint32_t> commandSeq_{0};
  std::atomic<int> commandType_{0};
  std::atomic<float> commandTrimDb_{0.0f};
  std::atomic<bool> commandSnap_{false};
  std::uint32_t seenSeq_ = 0;

  // Status (audio thread -> anyone).
  std::atomic<int> state_{static_cast<int>(State::Learning)};
  std::atomic<bool> enabled_{false};
  std::atomic<float> trimDb_{0.0f};
  std::atomic<float> progress_{0.0f};
  std::atomic<std::uint32_t> learnedCount_{0};

  // Audio-thread state.
  double sampleRate_ = 48000.0;
  Biquad shelf_, highPass_;
  std::array<FilterState, 2> shelfState_{}, highPassState_{};
  int hopLength_ = 4800;
  int hopFill_ = 0;
  double hopEnergy_ = 0.0;
  std::array<double, 4> hopRing_{};  // last four 100 ms hops = one 400 ms block
  int hopsSeen_ = 0;
  // Momentary-block energies that passed the playing gate.
  static constexpr int kMaxBlocks = 128;
  std::array<double, kMaxBlocks> blocks_{};
  int blockCount_ = 0;
  int lastProvisionalAt_ = 0;
  juce::SmoothedValue<float, juce::ValueSmoothingTypes::Multiplicative> gain_;
};
