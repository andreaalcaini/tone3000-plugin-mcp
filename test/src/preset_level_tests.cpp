// Preset volume leveling (PresetLevel.h, ProcessorLevel.cpp).
//
// The stage learns a rig's loudness from a few seconds of playing, then holds
// a trim that brings it to one target, carried by the chain snapshot and a
// per-preset store. These pin:
//   - the BS.1770 measurement (a known sine lands on its known loudness),
//   - the playing gate (silence and hiss never count),
//   - lock / disable behaviour of the DSP stage,
//   - through the real processor: two very different rigs end up equally
//     loud, and the trim survives a DAW state round trip and a preset
//     saved before its rig was learned.
#include "chain_test_helpers.h"
#include "PresetLevel.h"

#include <cmath>
#include <vector>

namespace {

constexpr int kBlock = 512;

struct TempPresetDir {
  TempPresetDir()
      : dir(juce::File::getSpecialLocation(juce::File::tempDirectory)
                .getChildFile("t3k-preset-level-tests-" + juce::Uuid().toString())) {
    dir.createDirectory();
  }
  ~TempPresetDir() { dir.deleteRecursively(); }
  juce::File dir;
};

// Runs `seconds` of a mono sine through the stage in host-sized blocks;
// returns the output.
std::vector<float> runStage(PresetLevel& level, double seconds, float amplitude,
                            double freq = 997.0, bool measure = true) {
  const int frames = static_cast<int>(seconds * kFs);
  auto x = makeSine(frames, freq, amplitude);
  for (int off = 0; off < frames; off += kBlock)
    level.process(x.data() + off, nullptr, std::min(kBlock, frames - off), measure);
  return x;
}

// K-weighted loudness (BS.1770, ungated) of a stereo signal, over `[skip, end)`.
double lufsOf(const std::vector<float>& l, const std::vector<float>& r, size_t skip) {
  const auto shelf = PresetLevel::shelfFor(kFs);
  const auto hp = PresetLevel::highPassFor(kFs);
  auto filter = [&](const std::vector<float>& x) {
    double s1a = 0, s2a = 0, s1b = 0, s2b = 0, energy = 0;
    for (size_t i = 0; i < x.size(); ++i) {
      double y = shelf.b0 * x[i] + s1a;
      s1a = shelf.b1 * x[i] - shelf.a1 * y + s2a;
      s2a = shelf.b2 * x[i] - shelf.a2 * y;
      const double z = hp.b0 * y + s1b;
      s1b = hp.b1 * y - hp.a1 * z + s2b;
      s2b = hp.b2 * y - hp.a2 * z;
      if (i >= skip)
        energy += z * z;
    }
    return energy / static_cast<double>(x.size() - skip);
  };
  return -0.691 + 10.0 * std::log10(filter(l) + filter(r));
}

TEST(PresetLevelTest, LearnsASineToTheTarget) {
  PresetLevel level;
  level.setEnabled(true);
  level.prepare(kFs);
  level.learn();
  // A 997 Hz sine at amplitude A in one channel reads 20log10(A) - 3.01 LUFS.
  const float amplitude = 0.1f;
  const double expectedLufs = 20.0 * std::log10(amplitude) - 3.01;
  runStage(level, PresetLevel::kLearnSeconds + 1.0, amplitude);
  ASSERT_EQ(level.state(), PresetLevel::State::Locked);
  EXPECT_EQ(level.learnedCount(), 1u);
  EXPECT_NEAR(level.trimDb(), PresetLevel::kTargetLufs - expectedLufs, 0.2);

  // Locked: the trim is applied, and more playing doesn't move it.
  const float trim = level.trimDb();
  const auto out = runStage(level, 2.0, amplitude);
  const float peak = *std::max_element(out.begin() + 48000, out.end());
  EXPECT_NEAR(juce::Decibels::gainToDecibels(peak / amplitude), trim, 0.1);
  runStage(level, 3.0, amplitude * 4.0f);
  EXPECT_FLOAT_EQ(level.trimDb(), trim);
}

TEST(PresetLevelTest, SilenceAndHissNeverCount) {
  PresetLevel level;
  level.setEnabled(true);
  level.prepare(kFs);
  level.learn();
  runStage(level, 10.0, 0.001f);  // -63 LUFS: below the playing gate
  EXPECT_EQ(level.state(), PresetLevel::State::Learning);
  EXPECT_FLOAT_EQ(level.progress(), 0.0f);
  // Unmeasured blocks (tuner open, a splice) don't count either.
  runStage(level, 10.0, 0.1f, 997.0, false);
  EXPECT_EQ(level.state(), PresetLevel::State::Learning);
}

TEST(PresetLevelTest, LockSnapsAndDisableIsUnity) {
  PresetLevel level;
  level.setEnabled(true);
  level.prepare(kFs);
  level.lock(-6.0f, true);
  auto out = runStage(level, 0.1, 0.5f);
  EXPECT_NEAR(*std::max_element(out.begin(), out.end()), 0.5f * 0.501f, 0.002f);
  EXPECT_EQ(level.state(), PresetLevel::State::Locked);

  level.setEnabled(false);
  EXPECT_EQ(level.state(), PresetLevel::State::Off);
  runStage(level, 1.0, 0.5f);  // glide back to unity
  out = runStage(level, 0.1, 0.5f);
  EXPECT_NEAR(*std::max_element(out.begin(), out.end()), 0.5f, 0.002f);
  // Off forgets nothing: the trim comes back with it.
  level.setEnabled(true);
  EXPECT_FLOAT_EQ(level.trimDb(), -6.0f);
}

// --- Through the processor -------------------------------------------------

juce::ValueTree ampOnlyRig() {
  juce::ValueTree state("ChainSnapshot");
  juce::ValueTree lane("ChainBlocks");
  lane.appendChild(makeNamBlockTree("amp-a", 11, 1100), nullptr);
  state.appendChild(lane, nullptr);
  return state;
}

// Amp into a cab IR with its block output pulled down ~5 dB: a rig far
// quieter than the bare amp.
juce::ValueTree quietCabRig() {
  juce::ValueTree state("ChainSnapshot");
  juce::ValueTree lane("ChainBlocks");
  lane.appendChild(makeNamBlockTree("amp-b", 22, 2200, "a2-amp-cab-test.nam"), nullptr);
  auto cab = makeIrBlockTree("cab-b", 23, 2300);
  cab.setProperty("outputGain", 0.4f, nullptr);
  lane.appendChild(cab, nullptr);
  state.appendChild(lane, nullptr);
  return state;
}

std::unique_ptr<ChainTestProcessor> makeProcessor(const juce::File& presetDir) {
  auto proc = std::make_unique<ChainTestProcessor>();
  proc->setPresetStoreForTesting(presetDir);
  proc->setPresetLevelEnabled(true, false);
  proc->setPlayConfigDetails(2, 2, kFs, kBlock);
  proc->prepareToPlay(kFs, kBlock);
  return proc;
}

// Plays a guitar-ish signal (a decaying 110 Hz pluck train) through the
// processor, ticking the leveler's housekeeping like its timer would.
std::pair<std::vector<float>, std::vector<float>> play(ChainTestProcessor& proc, double seconds) {
  const int frames = static_cast<int>(seconds * kFs);
  std::vector<float> in(static_cast<size_t>(frames));
  for (int i = 0; i < frames; ++i) {
    const double t = static_cast<double>(i % 24000) / kFs;  // a pluck every 0.5 s
    in[static_cast<size_t>(i)] =
        static_cast<float>(0.2 * std::exp(-3.0 * t) *
                           (std::sin(2 * kPi * 110.0 * i / kFs) + 0.5 * std::sin(2 * kPi * 220.0 * i / kFs)));
  }
  std::vector<float> outL, outR;
  const int chunk = kBlock * 20;
  for (int off = 0; off + chunk <= frames; off += chunk) {
    std::vector<float> part(in.begin() + off, in.begin() + off + chunk);
    auto [l, r] = processStereo(proc, part, kBlock);
    outL.insert(outL.end(), l.begin(), l.end());
    outR.insert(outR.end(), r.begin(), r.end());
    proc.presetLevelTick();
  }
  return {outL, outR};
}

double learnAndMeasure(ChainTestProcessor& proc, const juce::ValueTree& rig) {
  proc.restoreFromTree(rig);
  EXPECT_TRUE(waitForChainLoaded(proc));
  letAudioGoIdle();
  proc.presetLevelTick();
  play(proc, PresetLevel::kLearnSeconds + 2.0);
  EXPECT_EQ(proc.getPresetLevelStatus()["state"].toString(), juce::String("locked"));
  auto [l, r] = play(proc, 3.0);
  return lufsOf(l, r, 24000);
}

TEST(PresetLevelProcessorTest, DifferentRigsEndUpEquallyLoud) {
  TempPresetDir tmp;
  auto proc = makeProcessor(tmp.dir);
  const double loudA = learnAndMeasure(*proc, ampOnlyRig());
  const float trimA = static_cast<float>(proc->getPresetLevelStatus()["trimDb"]);
  const double loudB = learnAndMeasure(*proc, quietCabRig());
  const float trimB = static_cast<float>(proc->getPresetLevelStatus()["trimDb"]);
  // The rigs differ by many dB, and the trims say so ...
  EXPECT_GT(std::abs(trimA - trimB), 6.0f) << "trimA " << trimA << " trimB " << trimB;
  // ... but what comes out is the same loudness (the output knob is centred).
  EXPECT_NEAR(loudA, loudB, 1.0) << "trimA " << trimA << " trimB " << trimB;
}

TEST(PresetLevelProcessorTest, StateRoundTripRestoresTheTrimWithoutRelearning) {
  TempPresetDir tmp;
  auto proc = makeProcessor(tmp.dir);
  learnAndMeasure(*proc, quietCabRig());
  const float trim = static_cast<float>(proc->getPresetLevelStatus()["trimDb"]);

  juce::MemoryBlock state;
  proc->getStateInformation(state);
  auto fresh = makeProcessor(tmp.dir);
  fresh->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
  EXPECT_EQ(fresh->getPresetLevelStatus()["state"].toString(), juce::String("locked"));
  EXPECT_NEAR(static_cast<float>(fresh->getPresetLevelStatus()["trimDb"]), trim, 0.01f);
}

TEST(PresetLevelProcessorTest, PresetSavedBeforeLearningGetsItsTrimFromTheStore) {
  TempPresetDir tmp;
  auto proc = makeProcessor(tmp.dir);
  proc->restoreFromTree(quietCabRig());
  ASSERT_TRUE(waitForChainLoaded(*proc));
  letAudioGoIdle();
  proc->presetLevelTick();
  ASSERT_EQ(proc->getPresetLevelStatus()["state"].toString(), juce::String("learning"));
  const juce::String id = proc->savePreset("Quiet")["id"].toString();
  ASSERT_TRUE(id.isNotEmpty());

  play(*proc, PresetLevel::kLearnSeconds + 2.0);
  const float trim = static_cast<float>(proc->getPresetLevelStatus()["trimDb"]);
  ASSERT_EQ(proc->getPresetLevelStatus()["state"].toString(), juce::String("locked"));
  ASSERT_TRUE(proc->presetLevelStoreFile().existsAsFile());

  // A different rig, then the preset again: locked at once, from the store.
  learnAndMeasure(*proc, ampOnlyRig());
  letAudioGoIdle();
  ASSERT_TRUE(proc->loadPreset(id));
  ASSERT_TRUE(waitForChainLoaded(*proc));
  EXPECT_EQ(proc->getPresetLevelStatus()["state"].toString(), juce::String("locked"));
  EXPECT_NEAR(static_cast<float>(proc->getPresetLevelStatus()["trimDb"]), trim, 0.01f);
}

TEST(PresetLevelProcessorTest, ToneChangeRelearnsButAKnobTweakDoesNot) {
  TempPresetDir tmp;
  auto proc = makeProcessor(tmp.dir);
  learnAndMeasure(*proc, quietCabRig());
  letAudioGoIdle();
  // A gain change is the player's choice: the trim holds.
  ASSERT_TRUE(proc->setBlockParam("cab-b", "outputGain", 0.6));
  proc->presetLevelTick();
  EXPECT_EQ(proc->getPresetLevelStatus()["state"].toString(), juce::String("locked"));
  // Removing the cab changes what plays: learn again.
  ASSERT_TRUE(proc->removeChainBlock("cab-b"));
  proc->presetLevelTick();
  EXPECT_EQ(proc->getPresetLevelStatus()["state"].toString(), juce::String("learning"));
}

}  // namespace
