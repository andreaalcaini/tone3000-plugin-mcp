// Take recorder (record and listen back): the rolling dry/wet capture, the
// save path (newest N seconds, silence trim, WAV + sidecar files) and the
// processor taps.
#include "chain_test_helpers.h"
#include "TakeRecorder.h"

#include <cmath>
#include <cstdlib>

namespace {

constexpr int kBlock = 480;  // 10 ms at 48 kHz

void setTakesDir(const juce::File& dir) {
#if JUCE_WINDOWS
  _putenv_s("T3K_TAKES_DIR", dir.getFullPathName().toRawUTF8());
#else
  setenv("T3K_TAKES_DIR", dir.getFullPathName().toRawUTF8(), 1);
#endif
}

// Pushes `seconds` of a ramp whose sample i (counted from `startIndex`) is
// i / 1e7, so a saved take tells exactly which samples it holds.
juce::int64 pushRamp(TakeRecorder& rec, double seconds, juce::int64 startIndex) {
  const int total = static_cast<int>(seconds * kFs);
  std::vector<float> block(kBlock);
  for (int done = 0; done < total; done += kBlock) {
    const int n = std::min(kBlock, total - done);
    for (int i = 0; i < n; ++i) block[static_cast<size_t>(i)] = 0.01f + static_cast<float>(startIndex + done + i) * 1.0e-7f;
    rec.pushDry(block.data(), n);
    rec.pushWet(block.data(), block.data(), n);
  }
  return startIndex + total;
}

juce::AudioBuffer<float> readWav(const juce::String& path, double* rate = nullptr) {
  juce::WavAudioFormat wav;
  std::unique_ptr<juce::AudioFormatReader> reader(
      wav.createReaderFor(new juce::FileInputStream(juce::File(path)), true));
  if (reader == nullptr) return {};
  juce::AudioBuffer<float> out(static_cast<int>(reader->numChannels), static_cast<int>(reader->lengthInSamples));
  reader->read(&out, 0, out.getNumSamples(), 0, true, true);
  if (rate != nullptr) *rate = reader->sampleRate;
  return out;
}

class TakeRecorderTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
              .getChildFile("t3k-takes-" + juce::Uuid().toString());
    setTakesDir(dir);
  }
  void TearDown() override { dir.deleteRecursively(); }
  juce::File dir;
};

TEST_F(TakeRecorderTest, OffByDefaultAndRefusesToSave) {
  TakeRecorder rec;
  rec.prepare(kFs);
  EXPECT_FALSE(rec.isEnabled());
  const auto result = rec.save({});
  EXPECT_FALSE(static_cast<bool>(result["ok"]));
}

TEST_F(TakeRecorderTest, SavesTheNewestSecondsAcrossTheWrap) {
  TakeRecorder rec;
  rec.setLengthSeconds(TakeRecorder::kMinSeconds);  // 10 s (+2 s slack) ring
  rec.setEnabled(true);
  rec.prepare(kFs);
  // 25 s through a 12 s ring: wraps twice.
  const auto end = pushRamp(rec, 25.0, 0);
  EXPECT_NEAR(rec.bufferedSeconds(), TakeRecorder::kMinSeconds, 1e-9);

  TakeRecorder::SaveRequest req;
  req.seconds = 4.0;
  req.name = "riff/idea";  // the slash must not escape the folder
  const auto result = rec.save(req);
  ASSERT_TRUE(static_cast<bool>(result["ok"])) << result["error"].toString();
  EXPECT_NEAR(static_cast<double>(result["seconds"]), 4.0, 0.01);
  EXPECT_TRUE(juce::File(result["wav"].toString()).getParentDirectory() == dir);

  double rate = 0.0;
  const auto wet = readWav(result["wav"].toString(), &rate);
  const auto dry = readWav(result["di_wav"].toString());
  EXPECT_EQ(rate, kFs);
  ASSERT_EQ(wet.getNumChannels(), 2);
  ASSERT_EQ(dry.getNumChannels(), 1);
  ASSERT_EQ(wet.getNumSamples(), static_cast<int>(4.0 * kFs));
  // Last sample of the take is the last sample pushed (24-bit quantised).
  const float expectedLast = 0.01f + static_cast<float>(end - 1) * 1.0e-7f;
  const float expectedFirst = 0.01f + static_cast<float>(end - wet.getNumSamples()) * 1.0e-7f;
  EXPECT_NEAR(wet.getSample(0, wet.getNumSamples() - 1), expectedLast, 1e-6f);
  EXPECT_NEAR(wet.getSample(1, 0), expectedFirst, 1e-6f);
  EXPECT_NEAR(dry.getSample(0, 0), expectedFirst, 1e-6f);

  const auto meta = juce::JSON::parse(juce::File(result["json"].toString()));
  EXPECT_EQ(meta["id"].toString(), result["id"].toString());
  EXPECT_TRUE(meta["name"].toString().contains("riff"));
}

TEST_F(TakeRecorderTest, ClampsToWhatIsBufferedAndTrimsSilence) {
  TakeRecorder rec;
  rec.setEnabled(true);
  rec.prepare(kFs);
  // 5 s of silence, 2 s of playing, 4 s of silence.
  std::vector<float> zeros(kBlock, 0.0f);
  for (int i = 0; i < 5 * 100; ++i) {
    rec.pushDry(zeros.data(), kBlock);
    rec.pushWet(zeros.data(), zeros.data(), kBlock);
  }
  pushRamp(rec, 2.0, 0);
  for (int i = 0; i < 4 * 100; ++i) {
    rec.pushDry(zeros.data(), kBlock);
    rec.pushWet(zeros.data(), zeros.data(), kBlock);
  }
  TakeRecorder::SaveRequest req;
  req.seconds = TakeRecorder::kMaxSeconds;
  const auto result = rec.save(req);
  ASSERT_TRUE(static_cast<bool>(result["ok"])) << result["error"].toString();
  // 0.5 s pre-roll + 2 s playing + 1.5 s tail.
  EXPECT_NEAR(static_cast<double>(result["seconds"]), 4.0, 0.02);
}

TEST_F(TakeRecorderTest, RefusesASilentTake) {
  TakeRecorder rec;
  rec.setEnabled(true);
  rec.prepare(kFs);
  std::vector<float> zeros(kBlock, 0.0f);
  for (int i = 0; i < 100; ++i) {
    rec.pushDry(zeros.data(), kBlock);
    rec.pushWet(zeros.data(), zeros.data(), kBlock);
  }
  const auto result = rec.save({});
  EXPECT_FALSE(static_cast<bool>(result["ok"]));
  EXPECT_TRUE(result["error"].toString().contains("silent"));
  EXPECT_FALSE(dir.exists() && dir.getNumberOfChildFiles(juce::File::findFiles) > 0);
}

TEST_F(TakeRecorderTest, ListsTakesNewestFirstWithoutTheDiFiles) {
  TakeRecorder rec;
  rec.setEnabled(true);
  rec.prepare(kFs);
  pushRamp(rec, 1.0, 0);
  TakeRecorder::SaveRequest a;
  a.seconds = 1.0;
  a.name = "first";
  ASSERT_TRUE(static_cast<bool>(rec.save(a)["ok"]));
  juce::Thread::sleep(1100);  // distinct modification times
  TakeRecorder::SaveRequest b = a;
  b.name = "second";
  ASSERT_TRUE(static_cast<bool>(rec.save(b)["ok"]));

  const auto list = TakeRecorder::listTakes();
  ASSERT_EQ(list.size(), 2);
  EXPECT_TRUE(list[0]["id"].toString().endsWith("second"));
  EXPECT_TRUE(list[1]["id"].toString().endsWith("first"));
  EXPECT_TRUE(list[0].hasProperty("di_wav"));
  EXPECT_TRUE(list[0]["meta"].isObject());
}

// The processor taps: dry is the raw input, wet the processed output.
TEST_F(TakeRecorderTest, ProcessorRecordsInputAndOutput) {
  ChainTestProcessor proc;
  proc.getTakeRecorder().setEnabled(true);
  proc.setPlayConfigDetails(2, 2, kFs, kBlock);
  proc.prepareToPlay(kFs, kBlock);
  const auto input = makeNoise(static_cast<int>(kFs), 777, 0.25f);
  const auto out = processStereo(proc, input, kBlock);

  TakeRecorder::SaveRequest req;
  req.seconds = 1.0;
  const auto rig = proc.takeRigSnapshot();
  ASSERT_TRUE(rig.isObject());
  EXPECT_TRUE(rig["faceplate"].isObject());
  auto* meta = new juce::DynamicObject();
  meta->setProperty("rig", rig);
  req.metadata = juce::var(meta);
  const auto result = proc.getTakeRecorder().save(req);
  ASSERT_TRUE(static_cast<bool>(result["ok"])) << result["error"].toString();
  const auto wet = readWav(result["wav"].toString());
  const auto dry = readWav(result["di_wav"].toString());
  ASSERT_EQ(dry.getNumSamples(), static_cast<int>(input.size()));
  ASSERT_EQ(wet.getNumSamples(), static_cast<int>(out.first.size()));
  for (int i = 0; i < dry.getNumSamples(); i += 997) {
    EXPECT_NEAR(dry.getSample(0, i), input[static_cast<size_t>(i)], 1e-6f);
    EXPECT_NEAR(wet.getSample(0, i), juce::jlimit(-1.0f, 1.0f, out.first[static_cast<size_t>(i)]), 1e-6f);
  }
}

}  // namespace
