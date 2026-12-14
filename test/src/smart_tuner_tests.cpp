// Smart tuner: drift detection from detector readings, string-wear advice,
// and the bridge endpoints with their settings file.
#include "SmartTuner.h"

#include <gtest/gtest.h>
#include <juce_core/juce_core.h>

#include <cmath>
#include <functional>

using namespace smarttuner;

namespace {

constexpr double kTick = 50.0;  // SmartTuner's timer period

double hz(int midi, double cents, double ref = 440.0) {
  return ref * std::pow(2.0, (midi - 69 + cents / 100.0) / 12.0);
}

// One plucked note: readings every 50 ms for `ms`, then a silent reading
// that ends it. Returns the time after the note.
double note(TuningDrift& d, double t, int midi, double ms, const std::function<double(double)>& cents) {
  for (double x = 0; x < ms; x += kTick) d.addReading(hz(midi, cents(x)), 0.95, t + x);
  d.addReading(0.0, 0.0, t + ms);
  return t + ms + 200.0;
}

double steady(TuningDrift& d, double t, int midi, double cents, double ms = 800.0) {
  return note(d, t, midi, ms, [cents](double) { return cents; });
}

}  // namespace

TEST(SmartTunerNotes, ParsesNamesAndPresets) {
  EXPECT_EQ(parseNoteName("E2"), 40);
  EXPECT_EQ(parseNoteName("A4"), 69);
  EXPECT_EQ(parseNoteName("F#3"), 54);
  EXPECT_EQ(parseNoteName("Bb1"), 34);
  EXPECT_EQ(parseNoteName("eb2"), 39);
  EXPECT_EQ(parseNoteName("H2"), -1);
  EXPECT_EQ(parseNoteName("E"), -1);
  EXPECT_EQ(noteName(64), "E4");
  EXPECT_EQ(noteName(58), "Bb3");
  EXPECT_EQ(tuningPreset("standard"), (std::vector<int>{40, 45, 50, 55, 59, 64}));
  EXPECT_EQ(tuningPreset("Drop D"), (std::vector<int>{38, 45, 50, 55, 59, 64}));
  EXPECT_TRUE(tuningPreset("nonsense").empty());
}

TEST(SmartTunerDrift, InTuneGuitarRaisesNothing) {
  TuningDrift d;
  double t = 0;
  for (int round = 0; round < 3; ++round)
    for (int midi : {40, 45, 50, 55, 59, 64}) t = steady(d, t, midi, (midi % 3) - 1.0);
  const auto snap = d.snapshot(t);
  EXPECT_EQ(snap.notes, 18u);
  ASSERT_TRUE(snap.overallCents.has_value());
  EXPECT_LT(std::abs(*snap.overallCents), 2.0);
  EXPECT_FALSE(snap.anyOut());
}

TEST(SmartTunerDrift, FlagsOneFlatString) {
  TuningDrift d;
  double t = 0;
  for (int round = 0; round < 3; ++round)
    for (int midi : {40, 45, 50, 55, 59, 64}) t = steady(d, t, midi, midi == 59 ? -14.0 : 1.0);
  const auto snap = d.snapshot(t);
  EXPECT_FALSE(snap.overallOut);  // one string doesn't move the median
  ASSERT_EQ(snap.strings.size(), 6u);
  for (const auto& s : snap.strings) {
    EXPECT_EQ(s.outOfTune, s.midi == 59) << "string " << s.midi;
    if (s.midi == 59) EXPECT_NEAR(s.cents, -14.0, 0.5);
  }
}

TEST(SmartTunerDrift, NeedsSeveralNotesBeforeFlagging) {
  TuningDrift d;
  double t = steady(d, 0, 59, -20.0);
  t = steady(d, t, 59, -20.0);
  EXPECT_FALSE(d.snapshot(t).anyOut());  // two notes are not enough
  t = steady(d, t, 59, -20.0);
  EXPECT_TRUE(d.snapshot(t).anyOut());
}

TEST(SmartTunerDrift, OverallDriftAcrossFrettedNotes) {
  TuningDrift d;
  double t = 0;
  for (int midi = 41; midi < 41 + 10; ++midi) t = steady(d, t, midi, 12.0);
  const auto snap = d.snapshot(t);
  ASSERT_TRUE(snap.overallCents.has_value());
  EXPECT_NEAR(*snap.overallCents, 12.0, 0.5);
  EXPECT_TRUE(snap.overallOut);
}

TEST(SmartTunerDrift, IgnoresBendsVibratoAndShortNotes) {
  TuningDrift d;
  double t = 0;
  // A bend gliding up 40 cents (stays within the same semitone bucket at first).
  for (int i = 0; i < 5; ++i) t = note(d, t, 59, 800, [](double x) { return -20.0 + x / 20.0; });
  // Wide vibrato.
  for (int i = 0; i < 5; ++i) t = note(d, t, 55, 800, [](double x) { return 10.0 * std::sin(x / 60.0); });
  // Staccato notes, too short to settle.
  for (int i = 0; i < 5; ++i) t = steady(d, t, 50, -30.0, 250.0);
  EXPECT_EQ(d.snapshot(t).notes, 0u);
}

TEST(SmartTunerDrift, SkipsTheAttackTransient) {
  TuningDrift d;
  double t = 0;
  // Each pluck starts 25 cents sharp for 100 ms, then settles in tune.
  for (int i = 0; i < 3; ++i) t = note(d, t, 64, 800, [](double x) { return x < 100 ? 25.0 : 0.5; });
  const auto snap = d.snapshot(t);
  EXPECT_EQ(snap.notes, 3u);
  EXPECT_FALSE(snap.anyOut());
}

TEST(SmartTunerDrift, OldNotesExpireAndReferencePitchCounts) {
  TuningDrift d;
  DriftSettings s;
  s.referenceHz = 432.0;
  d.setSettings(s);
  double t = 0;
  for (int i = 0; i < 3; ++i)
    t = note(d, t, 59, 800, [](double) { return 0.0; });  // cents vs 440 below; pitch via hz() at 440
  // Readings were generated at A440, so against A432 they read ~+32 cents.
  EXPECT_TRUE(d.snapshot(t).anyOut());
  EXPECT_EQ(d.snapshot(t + TuningDrift::kMaxAgeMs + 1000).notes, 0u);
}

TEST(SmartTunerWear, Advice) {
  WearLimits limits;  // 100 h / 90 days
  WearInput in;
  EXPECT_EQ(adviseStrings(in, limits).status, "unknown");

  in.changeKnown = true;
  in.playedHours = 1.0;
  EXPECT_EQ(adviseStrings(in, limits).status, "new");
  in.daysSinceChange = 30;  // a backdated change: not new any more
  EXPECT_EQ(adviseStrings(in, limits).status, "good");

  in.playedHours = 30;
  in.daysSinceChange = 20;
  const auto good = adviseStrings(in, limits);
  EXPECT_EQ(good.status, "good");
  ASSERT_TRUE(good.hoursLeft.has_value());
  EXPECT_NEAR(*good.hoursLeft, 70.0, 0.01);

  in.settledAlerts = 20;  // 20 alerts in 28 settled hours: going dead
  EXPECT_EQ(adviseStrings(in, limits).status, "change_soon");

  in.settledAlerts = 0;
  in.playedHours = 85;
  EXPECT_EQ(adviseStrings(in, limits).status, "change_soon");
  in.playedHours = 30;
  in.daysSinceChange = 120;
  EXPECT_EQ(adviseStrings(in, limits).status, "change_now");
}

class SmartTunerEndToEnd : public ::testing::Test {
protected:
  void SetUp() override { file.getParentDirectory().createDirectory(); }
  void TearDown() override { file.getParentDirectory().deleteRecursively(); }

  // Plays one steady note through the full SmartTuner step path.
  double play(SmartTuner& st, double t, int midi, double cents) {
    for (double x = 0; x < 800; x += kTick) st.stepForTesting(hz(midi, cents), 0.95, -20.0, t + x);
    st.stepForTesting(0.0, 0.0, -90.0, t + 800);
    return t + 1000;
  }

  juce::File file = juce::File::getSpecialLocation(juce::File::tempDirectory)
                        .getChildFile("t3k-smart-tuner-" + juce::Uuid().toString())
                        .getChildFile("smart-tuner.json");
  bool tunerOpen = false;
};

TEST_F(SmartTunerEndToEnd, AlertsOnFlatStringAndTracksPlayTime) {
  SmartTuner st([this] { return tunerOpen; }, file);
  double t = 1000;
  for (int round = 0; round < 3; ++round)
    for (int midi : {40, 45, 50, 55, 59, 64}) t = play(st, t, midi, midi == 59 ? -15.0 : 0.0);

  const auto alert = st.latestAlert();
  ASSERT_TRUE(alert.isObject());
  EXPECT_EQ(alert["kind"].toString(), "drift");
  EXPECT_TRUE(alert["message"].toString().startsWith("B string 15 cents flat")) << alert["message"].toString();

  const auto status = st.statusForTesting(t);
  EXPECT_EQ(status["drift"]["verdict"].toString(), "out_of_tune");
  auto* strings = status["drift"]["strings"].getArray();
  ASSERT_NE(strings, nullptr);
  ASSERT_EQ(strings->size(), 6);
  EXPECT_EQ((*strings)[4]["string"].toString(), "2");
  EXPECT_TRUE(static_cast<bool>((*strings)[4]["out_of_tune"]));
  EXPECT_EQ((*strings)[0]["name"].toString(), "low E");
  EXPECT_EQ((*strings)[5]["name"].toString(), "high E");

  // 18 notes, each ~0.95 s above the playing level (the gap before a note
  // counts as the time up to its first reading).
  st.flushForTesting();
  const auto saved = juce::JSON::parse(file.loadFileAsString());
  const double secs = saved["strings"]["played_seconds"];
  EXPECT_NEAR(secs, 17.0, 1.0);
  EXPECT_EQ(static_cast<int>(saved["strings"]["drift_alerts"]), 1);

  // The same problem doesn't alert again right away.
  const int id = alert["id"];
  t = play(st, t, 59, -15.0);
  EXPECT_EQ(static_cast<int>(st.latestAlert()["id"]), id);
}

TEST_F(SmartTunerEndToEnd, TunerScreenAndResetStartOver) {
  SmartTuner st([this] { return tunerOpen; }, file);
  double t = 0;
  for (int i = 0; i < 3; ++i) t = play(st, t, 59, -15.0);
  EXPECT_EQ(st.statusForTesting(t)["drift"]["verdict"].toString(), "out_of_tune");
  const auto r = st.handleRequest("POST", "/smart-tuner/reset", {});
  EXPECT_EQ(r.status, 200);
  EXPECT_EQ(r.body["drift"]["verdict"].toString(), "not_enough_notes");
  EXPECT_EQ(static_cast<int>(r.body["strings"]["tune_ups"]), 1);
}

TEST_F(SmartTunerEndToEnd, ConfigureAndStringsChanged) {
  SmartTuner st([this] { return tunerOpen; }, file);

  auto bad = st.handleRequest("POST", "/smart-tuner", juce::JSON::parse(R"({"tuning":"weird"})"));
  EXPECT_EQ(bad.status, 400);
  bad = st.handleRequest("POST", "/smart-tuner", juce::JSON::parse(R"({"threshold_cents":1})"));
  EXPECT_EQ(bad.status, 400);

  auto ok = st.handleRequest("POST", "/smart-tuner",
                             juce::JSON::parse(R"({"tuning":"drop-d","threshold_cents":8,"guitar":"Strat HSS"})"));
  ASSERT_EQ(ok.status, 200);
  EXPECT_EQ(ok.body["settings"]["tuning"][0].toString(), "D2");
  EXPECT_EQ(static_cast<double>(ok.body["settings"]["threshold_cents"]), 8.0);

  ok = st.handleRequest("POST", "/smart-tuner", juce::JSON::parse(R"({"tuning":["B1","E2","A2","D3","G3","B3","E4"]})"));
  ASSERT_EQ(ok.status, 200);
  EXPECT_EQ(ok.body["settings"]["tuning_name"].toString(), "custom");
  EXPECT_EQ(ok.body["drift"]["strings"].size(), 7);

  // A second instance sharing the file sees the settings.
  SmartTuner other([] { return false; }, file);
  const auto seen = other.handleRequest("GET", "/smart-tuner", {});
  EXPECT_EQ(seen.body["settings"]["guitar"].toString(), "Strat HSS");
  EXPECT_EQ(seen.body["strings"]["status"].toString(), "unknown");

  double t = 0;
  for (int i = 0; i < 4; ++i) t = play(st, t, 52, 0.0);
  st.flushForTesting();

  EXPECT_EQ(st.handleRequest("POST", "/smart-tuner/strings-changed",
                             juce::JSON::parse(R"({"date":"2999-01-01"})")).status, 400);
  const auto changed = st.handleRequest("POST", "/smart-tuner/strings-changed",
                                        juce::JSON::parse(R"({"date":"2026-12-01"})"));
  ASSERT_EQ(changed.status, 200);
  EXPECT_TRUE(changed.body["strings"]["changed_at"].toString().startsWith("2026-12-01"));
  EXPECT_EQ(static_cast<double>(changed.body["strings"]["played_hours"]), 0.0);
  EXPECT_EQ(changed.body["strings"]["history"].size(), 1);
  EXPECT_EQ(st.handleRequest("GET", "/nope", {}).status, 404);
}
