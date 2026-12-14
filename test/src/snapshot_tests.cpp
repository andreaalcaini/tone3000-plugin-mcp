// Quick snapshot tests (ProcessorSnapshots.cpp).
//
//   - save / recall restores the chain and the faceplate parameters,
//   - recall shows the source preset again and marks the slot active,
//   - empty slots refuse recall/clear; rename and clear work,
//   - snapshots travel with the plugin state (DAW project), and a state
//     without them clears every slot,
//   - a preset load or reset drops the active-slot mark,
//   - the chain state the UI polls carries the slots.
#include "Processor.h"
#include "chain_test_helpers.h"

#include <gtest/gtest.h>
#include <juce_events/juce_events.h>

namespace {

void pump(int ms = 20) { juce::MessageManager::getInstance()->runDispatchLoopUntil(ms); }

struct TempPresetDir {
  TempPresetDir()
      : dir(juce::File::getSpecialLocation(juce::File::tempDirectory)
                .getChildFile("t3k-snapshot-tests-" + juce::Uuid().toString())) {
    dir.createDirectory();
  }
  ~TempPresetDir() { dir.deleteRecursively(); }
  juce::File dir;
};

float bass(TONE3000Processor& proc) { return proc.parameters.getRawParameterValue("toneBass")->load(); }

void setBass(TONE3000Processor& proc, float value) {
  auto* p = proc.parameters.getParameter("toneBass");
  p->setValueNotifyingHost(p->convertTo0to1(value));
}

int toneBlocks(TONE3000Processor& proc) {
  int n = 0;
  const juce::var state = proc.getChainState(-1);  // owns the array below
  if (auto* chain = state["chain"].getArray())
    for (const auto& item : *chain)
      if (item["kind"].toString() == "tone") ++n;
  return n;
}

void loadAmp(ChainTestProcessor& proc) {
  juce::ValueTree state("ChainSnapshot");
  juce::ValueTree lane("ChainBlocks");
  lane.appendChild(makeNamBlockTree("amp-1", 11, 1100), nullptr);
  state.appendChild(lane, nullptr);
  proc.restoreFromTree(state);
  ASSERT_TRUE(waitForChainLoaded(proc));
}

}  // namespace

TEST(SnapshotTest, DefaultNamesAndEmptySlots) {
  TONE3000Processor proc;
  const auto snaps = proc.getSnapshots();
  EXPECT_EQ(static_cast<int>(snaps["active"]), -1);
  ASSERT_EQ(snaps["slots"].size(), TONE3000Processor::kNumSnapshots);
  EXPECT_EQ(snaps["slots"][0]["name"].toString(), juce::String("Clean"));
  EXPECT_EQ(snaps["slots"][3]["name"].toString(), juce::String("Ambient"));
  EXPECT_FALSE(static_cast<bool>(snaps["slots"][1]["filled"]));
  EXPECT_FALSE(proc.recallSnapshot(0));
  EXPECT_FALSE(proc.clearSnapshot(0));
  EXPECT_FALSE(proc.saveSnapshot(4));
  EXPECT_FALSE(proc.recallSnapshot(-1));
}

TEST(SnapshotTest, RecallRestoresChainAndFaceplate) {
  TempPresetDir tmp;
  ChainTestProcessor proc;
  proc.setPresetStoreForTesting(tmp.dir);

  loadAmp(proc);
  setBass(proc, 7.0f);
  proc.savePreset("Plexi");
  ASSERT_TRUE(proc.saveSnapshot(2, "Lead"));

  proc.resetToDefault();
  pump();
  EXPECT_EQ(toneBlocks(proc), 0);
  EXPECT_EQ(static_cast<int>(proc.getSnapshots()["active"]), -1);

  ASSERT_TRUE(proc.recallSnapshot(2));
  for (int i = 0; i < 200 && toneBlocks(proc) == 0; ++i) pump();
  ASSERT_TRUE(waitForChainLoaded(proc));
  EXPECT_EQ(toneBlocks(proc), 1);
  EXPECT_NEAR(bass(proc), 7.0f, 1e-3f);

  const auto state = proc.getChainState(-1);
  EXPECT_EQ(state["preset"]["name"].toString(), juce::String("Plexi"));
  EXPECT_EQ(static_cast<int>(state["snapshots"]["active"]), 2);
  EXPECT_EQ(state["snapshots"]["slots"][2]["name"].toString(), juce::String("Lead"));
  EXPECT_EQ(state["snapshots"]["slots"][2]["fromPreset"].toString(), juce::String("Plexi"));
  EXPECT_TRUE(proc.undoChain());  // a recall is one undo step
}

TEST(SnapshotTest, RenameClearAndRevisionBumps) {
  TONE3000Processor proc;
  const int rev0 = proc.getChainState(-1)["revision"];
  ASSERT_TRUE(proc.saveSnapshot(0));
  const int rev1 = proc.getChainState(-1)["revision"];
  EXPECT_GT(rev1, rev0);
  EXPECT_TRUE(proc.renameSnapshot(0, "  Verse  "));
  EXPECT_FALSE(proc.renameSnapshot(0, "   "));
  EXPECT_EQ(proc.getSnapshots()["slots"][0]["name"].toString(), juce::String("Verse"));
  EXPECT_TRUE(proc.clearSnapshot(0));
  EXPECT_FALSE(static_cast<bool>(proc.getSnapshots()["slots"][0]["filled"]));
  EXPECT_EQ(static_cast<int>(proc.getSnapshots()["active"]), -1);
  // The name outlives the clear: a slot keeps its label.
  EXPECT_EQ(proc.getSnapshots()["slots"][0]["name"].toString(), juce::String("Verse"));
}

TEST(SnapshotTest, SnapshotsTravelWithPluginState) {
  ChainTestProcessor source;
  loadAmp(source);
  setBass(source, 3.0f);
  ASSERT_TRUE(source.saveSnapshot(1, "Riff"));
  juce::MemoryBlock blob;
  source.getStateInformation(blob);

  TONE3000Processor restored;
  restored.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
  const auto snaps = restored.getSnapshots();
  EXPECT_TRUE(static_cast<bool>(snaps["slots"][1]["filled"]));
  EXPECT_EQ(snaps["slots"][1]["name"].toString(), juce::String("Riff"));
  EXPECT_EQ(static_cast<int>(snaps["active"]), 1);

  // A project saved without snapshots clears them.
  TONE3000Processor empty;
  juce::MemoryBlock emptyBlob;
  empty.getStateInformation(emptyBlob);
  restored.setStateInformation(emptyBlob.getData(), static_cast<int>(emptyBlob.getSize()));
  EXPECT_FALSE(static_cast<bool>(restored.getSnapshots()["slots"][1]["filled"]));
  EXPECT_EQ(restored.getSnapshots()["slots"][1]["name"].toString(), juce::String("Crunch"));
}

TEST(SnapshotTest, PresetLoadDropsActiveMark) {
  TempPresetDir tmp;
  TONE3000Processor proc;
  proc.setPresetStoreForTesting(tmp.dir);
  const auto id = proc.savePreset("Any")["id"].toString();
  ASSERT_TRUE(proc.saveSnapshot(3));
  EXPECT_EQ(static_cast<int>(proc.getSnapshots()["active"]), 3);
  ASSERT_TRUE(proc.loadPreset(id));
  pump();
  EXPECT_EQ(static_cast<int>(proc.getSnapshots()["active"]), -1);
}
