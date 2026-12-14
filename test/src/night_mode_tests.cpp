// Night mode (NightMode.h): the headphone output stage holds a hard ceiling,
// leaves the signal alone while off, and costs nothing while off.
#include "chain_test_helpers.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr int kBlock = 512;

float peakOf(const std::vector<float>& v, size_t skip = 0) {
  float m = 0.0f;
  for (size_t i = skip; i < v.size(); ++i) m = std::max(m, std::abs(v[i]));
  return m;
}

void setPlain(TONE3000Processor& proc, const char* id, float value) {
  auto* p = proc.parameters.getParameter(id);
  ASSERT_NE(p, nullptr) << id;
  p->setValueNotifyingHost(p->convertTo0to1(value));
}

class NightModeTest : public ::testing::Test {
protected:
  void SetUp() override {
    proc.setPlayConfigDetails(2, 2, kFs, kBlock);
    proc.prepareToPlay(kFs, kBlock);
  }
  ChainTestProcessor proc;
};

}  // namespace

TEST(NightModeDsp, OutputNeverExceedsCeiling) {
  NightMode night;
  night.prepare(kFs, kBlock);
  night.setParams({-24.0f, 0.0f, false});
  night.setEnabled(true);
  // Let the 30 ms power-on fade land on a quiet signal first.
  std::vector<float> quiet(4 * kBlock, 0.0f);
  night.process(quiet.data(), nullptr, static_cast<int>(quiet.size()));

  auto loud = makeNoise(48000, 99, 0.9f);
  night.process(loud.data(), nullptr, static_cast<int>(loud.size()));
  const float ceiling = juce::Decibels::decibelsToGain(-24.0f);
  EXPECT_LE(peakOf(loud), ceiling + 1e-6f);
  EXPECT_GT(peakOf(loud), ceiling * 0.5f) << "the limiter should not over-squash";
  EXPECT_GT(night.lastGainReductionDb(), 10.0f);
}

TEST(NightModeDsp, OffIsBitExactPassthrough) {
  NightMode night;
  night.prepare(kFs, kBlock);
  const auto in = makeNoise(4096, 5, 0.9f);
  auto out = in;
  night.process(out.data(), nullptr, static_cast<int>(out.size()));
  EXPECT_EQ(out, in);
  EXPECT_FALSE(night.isRunning());
}

TEST(NightModeDsp, PowerOffFadesBackToPassthrough) {
  NightMode night;
  night.prepare(kFs, kBlock);
  night.setParams({-30.0f, 0.5f, true});
  night.setEnabled(true);
  auto warm = makeNoise(8192, 3, 0.9f);
  night.process(warm.data(), warm.data(), 8192);  // aliasing L/R is fine: mono path
  night.setEnabled(false);
  auto fade = makeNoise(8192, 4, 0.9f);
  night.process(fade.data(), nullptr, 8192);
  EXPECT_FALSE(night.isRunning());
  const auto in = makeNoise(4096, 8, 0.9f);
  auto out = in;
  night.process(out.data(), nullptr, 4096);
  EXPECT_EQ(out, in);
}

TEST(NightModeDsp, CrossfeedLeavesMonoUntouchedButNarrowsStereo) {
  NightMode night;
  night.prepare(kFs, kBlock);
  // A ceiling far above the signal and no squash: only the voicing acts.
  night.setParams({-6.0f, 0.0f, true});
  night.setEnabled(true);
  // Hard-panned low tone: left only.
  std::vector<float> l(48000), r(48000, 0.0f);
  for (size_t i = 0; i < l.size(); ++i)
    l[i] = 0.05f * std::sin(2.0f * juce::MathConstants<float>::pi * 150.0f * static_cast<float>(i) / 48000.0f);
  night.process(l.data(), r.data(), static_cast<int>(l.size()));
  EXPECT_GT(peakOf(r, 24000), 0.005f) << "some of the left low end should reach the right ear";

  NightMode mono;
  mono.prepare(kFs, kBlock);
  mono.setParams({-6.0f, 0.0f, true});
  mono.setEnabled(true);
  std::vector<float> a(48000), b(48000);
  for (size_t i = 0; i < a.size(); ++i)
    a[i] = b[i] = 0.05f * std::sin(2.0f * juce::MathConstants<float>::pi * 150.0f * static_cast<float>(i) / 48000.0f);
  mono.process(a.data(), b.data(), static_cast<int>(a.size()));
  for (size_t i = 0; i < a.size(); ++i) ASSERT_FLOAT_EQ(a[i], b[i]);
}

TEST_F(NightModeTest, ProcessorHoldsTheCeilingEvenWithOutputCranked) {
  proc.parameters.getParameter("outputLevel")->setValueNotifyingHost(1.0f);  // +24 dB
  setPlain(proc, "nightCeiling", -20.0f);
  setPlain(proc, "nightEnabled", 1.0f);
  processStereo(proc, makeNoise(8 * kBlock, 1, 0.5f));
  const auto out = processStereo(proc, makeNoise(32 * kBlock, 2, 0.5f));
  const float ceiling = juce::Decibels::decibelsToGain(-20.0f);
  EXPECT_LE(peakOf(out.first), ceiling + 1e-6f);
  EXPECT_LE(peakOf(out.second), ceiling + 1e-6f);
  EXPECT_GT(proc.getNightModeReductionDb(), 0.0f);
}

TEST_F(NightModeTest, DefaultsOff) {
  EXPECT_LT(proc.parameters.getParameter("nightEnabled")->getValue(), 0.5f);
  EXPECT_FLOAT_EQ(proc.getNightModeReductionDb(), 0.0f);
}
