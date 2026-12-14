// Night mode: the last stage of the output, for playing on headphones at low
// volume (late at night, a sleeping house). Three parts, in order:
//
//  1. Headphone voicing (optional): a crossfeed that narrows the stereo
//     image only in the low/mid band, where hard-panned or very wide signals
//     tire the ears on headphones (l += k * LP(r - l), so a mono signal, L ==
//     R, passes untouched), plus a gentle -3 dB high shelf at 6 kHz against
//     fizz and pick click at close range.
//  2. Soft compressor: linked stereo detector, soft knee, slow-ish release.
//     "Squash" (0..1) moves the threshold down and the ratio up together, so
//     pick attacks stop jumping out over sustained notes.
//  3. Peak limiter with a hard ceiling (dBFS). Instant attack (the gain
//     drops to ceiling / peak on the sample that would cross it), smooth
//     release, no look-ahead, so it adds no latency. The output never
//     exceeds the ceiling once the stage has faded in.
//
// Power on/off cross-fades the processed and dry signals over 30 ms, and once
// the fade-out lands the stage is a bit-exact passthrough that costs one
// branch. Real-time safe: no allocation after prepare().
#pragma once

#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <atomic>
#include <cmath>

class NightMode {
public:
  static constexpr float kCeilingMinDb = -40.0f;
  static constexpr float kCeilingMaxDb = -6.0f;
  static constexpr float kCeilingDefaultDb = -18.0f;
  static constexpr float kSquashDefault = 0.5f;

  struct Params {
    float ceilingDb = kCeilingDefaultDb;
    float squash = kSquashDefault;  // 0 = limiter only, 1 = heavy compression
    bool headphone = true;          // crossfeed + treble softening
  };

  void prepare(double sampleRate, int /*maxBlock*/) {
    sr = sampleRate > 0.0 ? sampleRate : 48000.0;
    mix.reset(sr, 0.03);
    mix.setCurrentAndTargetValue(enabled ? 1.0f : 0.0f);
    crossfeedCoef = onePoleCoef(700.0);
    compAttack = timeCoef(0.010);
    compRelease = timeCoef(0.200);
    limiterRelease = timeCoef(0.080);
    const auto shelf = juce::dsp::IIR::Coefficients<float>::makeHighShelf(
        sr, 6000.0f, 0.707f, juce::Decibels::decibelsToGain(-3.0f));
    for (auto& f : shelfFilter) {
      f.coefficients = shelf;
      f.reset();
    }
    resetState();
  }

  void setEnabled(bool on) {
    if (on && !enabled && !isRunning()) resetState();  // fresh detector on power-up
    enabled = on;
    mix.setTargetValue(on ? 1.0f : 0.0f);
  }
  bool isEnabled() const { return enabled; }
  // Processing (powered, or fading out).
  bool isRunning() const { return enabled || mix.getCurrentValue() > 0.0f || mix.isSmoothing(); }

  void setParams(const Params& p) { params = p; }

  // Deepest gain reduction (dB, >= 0) over the last processed block: what the
  // compressor and limiter together took off the loudest sample.
  float lastGainReductionDb() const { return reductionDb.load(std::memory_order_relaxed); }

  // `right` may be null (mono buffer). In place.
  void process(float* left, float* right, int numSamples) {
    if (!isRunning()) {
      reductionDb.store(0.0f, std::memory_order_relaxed);
      return;
    }
    const float ceiling = juce::Decibels::decibelsToGain(
        juce::jlimit(kCeilingMinDb, kCeilingMaxDb, params.ceilingDb));
    const float squash = juce::jlimit(0.0f, 1.0f, params.squash);
    const float thresholdDb = juce::jlimit(kCeilingMinDb, kCeilingMaxDb, params.ceilingDb) - 4.0f - 14.0f * squash;
    const float ratio = 1.5f + 4.5f * squash;
    const float slope = 1.0f - 1.0f / ratio;
    constexpr float kneeDb = 6.0f;
    const bool stereo = right != nullptr;

    float minGain = 1.0f;
    for (int i = 0; i < numSamples; ++i) {
      const float dryL = left[i];
      const float dryR = stereo ? right[i] : dryL;
      float l = dryL, r = dryR;

      if (params.headphone) {
        if (stereo) {
          // Low-passed difference fed across: narrows only what differs.
          lpDiff += crossfeedCoef * ((r - l) - lpDiff);
          l += kCrossfeed * lpDiff;
          r -= kCrossfeed * lpDiff;
        }
        l = shelfFilter[0].processSample(l);
        r = stereo ? shelfFilter[1].processSample(r) : l;
      }

      // Compressor (linked, level in dB, soft knee).
      const float peak = std::max(std::abs(l), std::abs(r));
      const float levelDb = juce::Decibels::gainToDecibels(peak, -120.0f);
      const float over = levelDb - thresholdDb;
      float reduction = 0.0f;
      if (over >= kneeDb * 0.5f)
        reduction = slope * over;
      else if (over > -kneeDb * 0.5f) {
        const float x = over + kneeDb * 0.5f;
        reduction = slope * x * x / (2.0f * kneeDb);
      }
      compEnvDb += (reduction > compEnvDb ? compAttack : compRelease) * (reduction - compEnvDb);
      const float compGain = juce::Decibels::decibelsToGain(-compEnvDb);
      l *= compGain;
      r *= compGain;

      // Limiter: instant attack, smooth release, hard ceiling.
      const float post = std::max(std::abs(l), std::abs(r));
      const float target = post > ceiling ? ceiling / post : 1.0f;
      if (target < limiterGain)
        limiterGain = target;
      else
        limiterGain += limiterRelease * (target - limiterGain);
      l = juce::jlimit(-ceiling, ceiling, l * limiterGain);
      r = juce::jlimit(-ceiling, ceiling, r * limiterGain);

      minGain = std::min(minGain, compGain * limiterGain);

      const float m = mix.getNextValue();
      left[i] = dryL + m * (l - dryL);
      if (stereo) right[i] = dryR + m * (r - dryR);
    }
    reductionDb.store(-juce::Decibels::gainToDecibels(minGain, -120.0f), std::memory_order_relaxed);
    if (!enabled && !mix.isSmoothing()) resetState();
  }

private:
  static constexpr float kCrossfeed = 0.35f;

  float onePoleCoef(double hz) const {
    return static_cast<float>(1.0 - std::exp(-2.0 * juce::MathConstants<double>::pi * hz / sr));
  }
  float timeCoef(double seconds) const { return static_cast<float>(1.0 - std::exp(-1.0 / (seconds * sr))); }

  void resetState() {
    lpDiff = 0.0f;
    compEnvDb = 0.0f;
    limiterGain = 1.0f;
    for (auto& f : shelfFilter) f.reset();
  }

  double sr = 48000.0;
  Params params;
  bool enabled = false;
  juce::SmoothedValue<float> mix{0.0f};

  float crossfeedCoef = 0.0f, compAttack = 0.0f, compRelease = 0.0f, limiterRelease = 0.0f;
  float lpDiff = 0.0f;
  float compEnvDb = 0.0f;
  float limiterGain = 1.0f;
  juce::dsp::IIR::Filter<float> shelfFilter[2];
  std::atomic<float> reductionDb{0.0f};
};
