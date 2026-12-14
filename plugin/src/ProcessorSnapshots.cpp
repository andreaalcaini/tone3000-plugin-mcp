#include "Processor.h"

// #############################
// QUICK SNAPSHOTS
// #############################
//
// Four per-instance slots for the sounds a player flips between mid-song
// (clean, crunch, lead, ambient). A slot holds the same tree a preset file
// does (capturePresetTree: chain snapshot with embedded model bytes + the
// preset-managed faceplate parameters), so a recall is exactly a preset
// load: the gapless staged switch, one undo step, offline-safe. What differs
// is where they live: in the plugin state (the DAW project, the standalone
// autosave), not in the shared presets folder, so every song/project keeps
// its own four.
//
// The preset pill keeps naming the preset a snapshot was taken from (its id
// and name ride the slot), so recalling "Lead" doesn't pretend to be a
// different preset.

namespace {

constexpr const char* kSnapshotsTag = "Snapshots";
constexpr const char* kSnapshotTag = "Snapshot";

bool validSlot(int slot) { return slot >= 0 && slot < TONE3000Processor::kNumSnapshots; }

}  // namespace

juce::String TONE3000Processor::defaultSnapshotName(int slot) {
  static const char* names[kNumSnapshots] = {"Clean", "Crunch", "Lead", "Ambient"};
  return validSlot(slot) ? juce::String(names[slot]) : juce::String();
}

juce::var TONE3000Processor::getSnapshots() const {
  juce::ScopedLock lock(chainMutex);
  juce::Array<juce::var> slots;
  for (int i = 0; i < kNumSnapshots; ++i) {
    const auto& s = snapshotSlots[static_cast<size_t>(i)];
    juce::DynamicObject::Ptr obj = new juce::DynamicObject();
    obj->setProperty("slot", i);
    obj->setProperty("name", s.name.isNotEmpty() ? s.name : defaultSnapshotName(i));
    obj->setProperty("filled", s.preset.isValid());
    if (s.preset.isValid()) {
      obj->setProperty("savedAt", juce::Time(s.savedAt).toISO8601(true));
      const juce::String source = s.preset.getProperty("name").toString();
      if (source.isNotEmpty())
        obj->setProperty("fromPreset", source);
    }
    slots.add(juce::var(obj.get()));
  }
  juce::DynamicObject::Ptr root = new juce::DynamicObject();
  root->setProperty("active", activeSnapshot);
  root->setProperty("slots", slots);
  return root.get();
}

bool TONE3000Processor::saveSnapshot(int slot, const juce::String& rawName) {
  if (!validSlot(slot))
    return false;
  juce::ValueTree preset = capturePresetTree();
  {
    juce::ScopedLock lock(chainMutex);
    // The preset the rig came from, so a recall shows it in the preset pill
    // again (applyPreset reads "name"; the id is the slot's own property).
    preset.setProperty("name", activePresetName, nullptr);
    preset.setProperty("sourcePresetId", activePresetId, nullptr);
    auto& s = snapshotSlots[static_cast<size_t>(slot)];
    s.preset = preset;
    s.savedAt = juce::Time::currentTimeMillis();
    if (rawName.trim().isNotEmpty())
      s.name = rawName.trim();
    activeSnapshot = slot;
    bumpChainRevision();
  }
  juce::Logger::writeToLog("[Snapshots] Saved slot " + juce::String(slot + 1));
  return true;
}

bool TONE3000Processor::recallSnapshot(int slot) {
  if (!validSlot(slot))
    return false;
  juce::ValueTree preset;
  {
    juce::ScopedLock lock(chainMutex);
    preset = snapshotSlots[static_cast<size_t>(slot)].preset;
  }
  if (!preset.isValid())
    return false;
  const juce::String sourceId = preset.getProperty("sourcePresetId").toString();
  if (!loadPresetTree(sourceId, preset))
    return false;
  {
    juce::ScopedLock lock(chainMutex);
    activeSnapshot = slot;
    bumpChainRevision();
  }
  juce::Logger::writeToLog("[Snapshots] Recalled slot " + juce::String(slot + 1));
  return true;
}

bool TONE3000Processor::clearSnapshot(int slot) {
  if (!validSlot(slot))
    return false;
  juce::ScopedLock lock(chainMutex);
  auto& s = snapshotSlots[static_cast<size_t>(slot)];
  if (!s.preset.isValid())
    return false;
  s.preset = {};
  s.savedAt = 0;
  if (activeSnapshot == slot)
    activeSnapshot = -1;
  bumpChainRevision();
  return true;
}

bool TONE3000Processor::renameSnapshot(int slot, const juce::String& rawName) {
  const juce::String name = rawName.trim().substring(0, 40);
  if (!validSlot(slot) || name.isEmpty())
    return false;
  juce::ScopedLock lock(chainMutex);
  snapshotSlots[static_cast<size_t>(slot)].name = name;
  bumpChainRevision();
  return true;
}

// Called with chainMutex held (getStateInformation).
void TONE3000Processor::writeSnapshotsToState(juce::ValueTree& state) const {
  juce::ValueTree snapshots(kSnapshotsTag);
  snapshots.setProperty("active", activeSnapshot, nullptr);
  for (int i = 0; i < kNumSnapshots; ++i) {
    const auto& s = snapshotSlots[static_cast<size_t>(i)];
    if (s.name.isEmpty() && !s.preset.isValid())
      continue;
    juce::ValueTree entry(kSnapshotTag);
    entry.setProperty("slot", i, nullptr);
    if (s.name.isNotEmpty())
      entry.setProperty("name", s.name, nullptr);
    if (s.preset.isValid()) {
      entry.setProperty("savedAt", s.savedAt, nullptr);
      entry.appendChild(s.preset.createCopy(), nullptr);
    }
    snapshots.appendChild(entry, nullptr);
  }
  state.appendChild(snapshots, nullptr);
}

// Called with chainMutex held (setStateInformation). A state without
// snapshots (older project, other instance) clears every slot: a project
// must not inherit the previous session's.
void TONE3000Processor::readSnapshotsFromState(const juce::ValueTree& state) {
  for (auto& s : snapshotSlots)
    s = {};
  const juce::ValueTree snapshots = state.getChildWithName(kSnapshotsTag);
  for (const auto& entry : snapshots) {
    if (!entry.hasType(kSnapshotTag))
      continue;
    const int slot = entry.getProperty("slot", -1);
    if (!validSlot(slot))
      continue;
    auto& s = snapshotSlots[static_cast<size_t>(slot)];
    s.name = entry.getProperty("name").toString();
    const juce::ValueTree preset = entry.getChildWithName(PresetManager::kPresetTag);
    if (preset.getChildWithName("ChainSnapshot").isValid()) {
      s.preset = preset.createCopy();
      s.savedAt = static_cast<juce::int64>(entry.getProperty("savedAt", 0));
    }
  }
  const int active = snapshots.getProperty("active", -1);
  activeSnapshot = validSlot(active) && snapshotSlots[static_cast<size_t>(active)].preset.isValid() ? active : -1;
}
