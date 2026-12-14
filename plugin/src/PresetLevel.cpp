#include "PresetLevel.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr float kGlideSeconds = 0.5f;
constexpr int kHopsPerBlock = 4;  // 400 ms momentary block on a 100 ms hop
constexpr int kSettleHops = 5;    // ignored after a (re)start of a learn
// Blocks of gated playing before the first provisional trim, and between
// later ones.
constexpr int kFirstProvisionalBlocks = 15;
constexpr int kProvisionalEveryBlocks = 5;

int learnBlocks() { return static_cast<int>(PresetLevel::kLearnSeconds * 10.0 + 0.5); }

double energyToLufs(double meanSquare) {
  return meanSquare > 0.0 ? -0.691 + 10.0 * std::log10(meanSquare)
                          : -std::numeric_limits<double>::infinity();
}
}  // namespace

PresetLevel::Biquad PresetLevel::shelfFor(double fs) {
  // BS.1770 stage 1 (head-related high shelf), from its analog prototype.
  const double f0 = 1681.974450955533;
  const double gainDb = 3.999843853973347;
  const double q = 0.7071752369554196;
  const double k = std::tan(kPi * f0 / fs);
  const double vh = std::pow(10.0, gainDb / 20.0);
  const double vb = std::pow(vh, 0.4996667741545416);
  const double a0 = 1.0 + k / q + k * k;
  Biquad c;
  c.b0 = (vh + vb * k / q + k * k) / a0;
  c.b1 = 2.0 * (k * k - vh) / a0;
  c.b2 = (vh - vb * k / q + k * k) / a0;
  c.a1 = 2.0 * (k * k - 1.0) / a0;
  c.a2 = (1.0 - k / q + k * k) / a0;
  return c;
}

PresetLevel::Biquad PresetLevel::highPassFor(double fs) {
  // BS.1770 stage 2 (RLB high pass).
  const double f0 = 38.13547087602444;
  const double q = 0.5003270373238773;
  const double k = std::tan(kPi * f0 / fs);
  const double a0 = 1.0 + k / q + k * k;
  Biquad c;
  c.b0 = 1.0;
  c.b1 = -2.0;
  c.b2 = 1.0;
  c.a1 = 2.0 * (k * k - 1.0) / a0;
  c.a2 = (1.0 - k / q + k * k) / a0;
  return c;
}

double PresetLevel::tick(const Biquad& c, FilterState& s, double x) noexcept {
  // Transposed direct form II.
  const double y = c.b0 * x + s.s1;
  s.s1 = c.b1 * x - c.a1 * y + s.s2;
  s.s2 = c.b2 * x - c.a2 * y;
  return y;
}

void PresetLevel::prepare(double sampleRate) {
  sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
  shelf_ = shelfFor(sampleRate_);
  highPass_ = highPassFor(sampleRate_);
  hopLength_ = std::max(1, static_cast<int>(std::lround(sampleRate_ * 0.1)));
  // A re-prepare (rate / buffer change) keeps the trim and the learn state:
  // only the filters and the partial hop start over.
  shelfState_ = {};
  highPassState_ = {};
  hopFill_ = 0;
  hopEnergy_ = 0.0;
  hopRing_ = {};
  hopsSeen_ = 0;
  const float target = enabled() ? juce::Decibels::decibelsToGain(trimDb()) : 1.0f;
  gain_.reset(sampleRate_, kGlideSeconds);
  gain_.setCurrentAndTargetValue(target);
}

void PresetLevel::setEnabled(bool enabled) { enabled_.store(enabled, std::memory_order_release); }

void PresetLevel::learn() {
  commandType_.store(static_cast<int>(Command::Learn), std::memory_order_relaxed);
  commandSeq_.fetch_add(1, std::memory_order_release);
  // Published now, not at the next callback: status polls and snapshots
  // taken before audio runs again must already see the rig as unlearned.
  progress_.store(0.0f, std::memory_order_relaxed);
  state_.store(static_cast<int>(State::Learning), std::memory_order_release);
}

void PresetLevel::lock(float trimDb, bool snap) {
  commandTrimDb_.store(juce::jlimit(-kMaxTrimDb, kMaxTrimDb, trimDb), std::memory_order_relaxed);
  commandSnap_.store(snap, std::memory_order_relaxed);
  commandType_.store(static_cast<int>(Command::Lock), std::memory_order_relaxed);
  commandSeq_.fetch_add(1, std::memory_order_release);
  // Published now (the audio thread applies the gain at its next callback),
  // so the first poll and the next snapshot already see it, including
  // before any audio runs (a restore at launch).
  trimDb_.store(commandTrimDb_.load(std::memory_order_relaxed), std::memory_order_relaxed);
  progress_.store(1.0f, std::memory_order_relaxed);
  state_.store(static_cast<int>(State::Locked), std::memory_order_release);
}

void PresetLevel::resetMeasurement() noexcept {
  // A fresh 400 ms window, and a short settle before it counts: right after
  // a rig change the output still carries the old rig (hops already in the
  // window, a cab's tail, block fade-ins), which would bias a loud estimate.
  hopRing_ = {};
  hopsSeen_ = -kSettleHops;
  blockCount_ = 0;
  lastProvisionalAt_ = 0;
  progress_.store(0.0f, std::memory_order_relaxed);
}

void PresetLevel::aimAt(float trimDb, bool snap) noexcept {
  trimDb = juce::jlimit(-kMaxTrimDb, kMaxTrimDb, trimDb);
  trimDb_.store(trimDb, std::memory_order_relaxed);
  if (!enabled())
    return;  // the trim waits; process() glides to it once enabled
  const float g = juce::Decibels::decibelsToGain(trimDb);
  if (snap)
    gain_.setCurrentAndTargetValue(g);
  else
    gain_.setTargetValue(g);
}

void PresetLevel::applyCommand() noexcept {
  const std::uint32_t seq = commandSeq_.load(std::memory_order_acquire);
  if (seq == seenSeq_)
    return;
  seenSeq_ = seq;
  switch (static_cast<Command>(commandType_.load(std::memory_order_relaxed))) {
    case Command::Learn:
      // The current trim stays put until the first provisional estimate:
      // jumping to unity would be as arbitrary, and louder.
      resetMeasurement();
      state_.store(static_cast<int>(State::Learning), std::memory_order_release);
      break;
    case Command::Lock:
      resetMeasurement();
      progress_.store(1.0f, std::memory_order_relaxed);
      aimAt(commandTrimDb_.load(std::memory_order_relaxed),
            commandSnap_.load(std::memory_order_relaxed));
      state_.store(static_cast<int>(State::Locked), std::memory_order_release);
      break;
    case Command::None:
      break;
  }
}

double PresetLevel::integratedLufs() const noexcept {
  if (blockCount_ <= 0)
    return std::numeric_limits<double>::quiet_NaN();
  double sum = 0.0;
  for (int i = 0; i < blockCount_; ++i)
    sum += blocks_[static_cast<size_t>(i)];
  const double relativeGate = energyToLufs(sum / blockCount_) - kRelativeGateLu;
  double gatedSum = 0.0;
  int gated = 0;
  for (int i = 0; i < blockCount_; ++i) {
    const double e = blocks_[static_cast<size_t>(i)];
    if (energyToLufs(e) > relativeGate) {
      gatedSum += e;
      ++gated;
    }
  }
  if (gated == 0)
    return std::numeric_limits<double>::quiet_NaN();
  return energyToLufs(gatedSum / gated);
}

void PresetLevel::endHop() noexcept {
  const double hop = hopEnergy_ / hopLength_;
  hopEnergy_ = 0.0;
  hopFill_ = 0;
  if (hopsSeen_ < 0) {  // settling
    ++hopsSeen_;
    return;
  }
  hopRing_[static_cast<size_t>(hopsSeen_ % kHopsPerBlock)] = hop;
  ++hopsSeen_;
  if (hopsSeen_ < kHopsPerBlock || state_.load(std::memory_order_relaxed) != static_cast<int>(State::Learning))
    return;

  double block = 0.0;
  for (const double e : hopRing_)
    block += e;
  block /= kHopsPerBlock;
  if (energyToLufs(block) <= kPlayingGateLufs || blockCount_ >= kMaxBlocks)
    return;
  blocks_[static_cast<size_t>(blockCount_++)] = block;

  const int needed = learnBlocks();
  progress_.store(std::min(1.0f, static_cast<float>(blockCount_) / static_cast<float>(needed)),
                  std::memory_order_relaxed);

  const bool done = blockCount_ >= needed;
  const bool provisional = blockCount_ >= kFirstProvisionalBlocks &&
                           blockCount_ - lastProvisionalAt_ >= kProvisionalEveryBlocks;
  if (!done && !provisional)
    return;
  lastProvisionalAt_ = blockCount_;
  const double lufs = integratedLufs();
  if (std::isfinite(lufs))
    aimAt(static_cast<float>(kTargetLufs - lufs), false);
  if (done) {
    state_.store(static_cast<int>(State::Locked), std::memory_order_release);
    learnedCount_.fetch_add(1, std::memory_order_release);
  }
}

void PresetLevel::process(float* l, float* r, int numSamples, bool measure) noexcept {
  applyCommand();
  const bool on = enabled();
  gain_.setTargetValue(on ? juce::Decibels::decibelsToGain(trimDb()) : 1.0f);

  if (on && measure && state_.load(std::memory_order_relaxed) == static_cast<int>(State::Learning)) {
    for (int i = 0; i < numSamples; ++i) {
      const double kl = tick(highPass_, highPassState_[0], tick(shelf_, shelfState_[0], l[i]));
      double e = kl * kl;
      if (r != nullptr) {
        const double kr = tick(highPass_, highPassState_[1], tick(shelf_, shelfState_[1], r[i]));
        e += kr * kr;
      }
      hopEnergy_ += e;
      if (++hopFill_ >= hopLength_)
        endHop();
    }
  }

  if (!gain_.isSmoothing()) {
    const float g = gain_.getCurrentValue();
    if (g != 1.0f) {
      juce::FloatVectorOperations::multiply(l, g, numSamples);
      if (r != nullptr)
        juce::FloatVectorOperations::multiply(r, g, numSamples);
    }
    return;
  }
  for (int i = 0; i < numSamples; ++i) {
    const float g = gain_.getNextValue();
    l[i] *= g;
    if (r != nullptr)
      r[i] *= g;
  }
}
