// Playing-time meter for the practice diary (PracticeLog.h, mcp-server's
// practice tools).
//
// Fed once per processBlock with the raw input peak. Time counts as "played"
// while the input rose above a noise floor within the last kHoldSeconds, so
// the short gaps between notes and phrases still count but a guitar left
// plugged in with nobody playing does not. Audio-thread safe: no locks, no
// allocation; the total is a relaxed atomic the message thread reads.
#pragma once

#include <atomic>
#include <cstdint>

class PracticeMeter {
public:
  // Raw input peak (linear, before the input-level knob) that counts as
  // playing: -50 dBFS. A quiet interface with a guitar plugged in idles well
  // below it; the softest picked note lands well above.
  static constexpr float kThreshold = 0.00316f;
  static constexpr double kHoldSeconds = 2.0;

  // Audio thread.
  void process(float inputPeak, int numSamples, double sampleRate) noexcept {
    if (numSamples <= 0 || sampleRate <= 0.0) return;
    if (inputPeak >= kThreshold) holdSamples = static_cast<int64_t>(kHoldSeconds * sampleRate);
    if (holdSamples <= 0) return;
    holdSamples -= numSamples;
    playedMicros.fetch_add(static_cast<int64_t>(numSamples * 1.0e6 / sampleRate), std::memory_order_relaxed);
  }

  // Any thread: total played time since the meter was created.
  double playedSeconds() const noexcept {
    return static_cast<double>(playedMicros.load(std::memory_order_relaxed)) / 1.0e6;
  }

private:
  std::atomic<int64_t> playedMicros{0};
  int64_t holdSamples = 0;  // audio thread only
};
