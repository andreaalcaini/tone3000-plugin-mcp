#include "Processor.h"

#include <atomic>

// #############################
// PRESET VOLUME LEVELING
// #############################
//
// The DSP lives in PresetLevel (learn from playing, then hold a trim). This
// file is the processor's share: which trim belongs to which rig, and where
// it is kept.
//
//  - The chain snapshot carries the trim ("levelTrimDb"), so presets saved
//    after a learn, undo steps and DAW sessions restore it instantly.
//  - Presets saved before their rig was learned get it from a small store
//    in the presets folder (preset-levels.json, preset id -> trim dB), written
//    when a learn finishes on a preset that was loaded (or saved) and not
//    re-toned since. The store wins over the file: it is always the newer.
//  - Anything else that changes which models play (a tone load, swap,
//    model switch, removal, stereo mode) is noticed by the tick and
//    relearned, unless this session already learned that exact rig.

namespace {

constexpr auto kPresetLevelEnabledKey = "presetLevelEnabled";
constexpr auto kSnapshotTrimKey = "levelTrimDb";

// Process-wide test switch (see disablePresetLevelForTesting).
std::atomic<bool> presetLevelDefaultOn{true};

juce::PropertiesFile openSettings() {
  return juce::PropertiesFile(TONE3000Processor::getSettingsFile(), juce::PropertiesFile::Options{});
}

juce::var readStore(const juce::File& file) {
  if (!file.existsAsFile())
    return juce::var(new juce::DynamicObject());
  auto parsed = juce::JSON::parse(file.loadFileAsString());
  if (parsed.getDynamicObject() == nullptr)
    return juce::var(new juce::DynamicObject());
  return parsed;
}

void writeStore(const juce::File& file, const juce::var& store) {
  if (!TONE3000Processor::ensureWritableDir(file.getParentDirectory()))
    return;
  if (!file.replaceWithText(juce::JSON::toString(store)))
    juce::Logger::writeToLog("[PresetLevel] Couldn't write " + file.getFullPathName());
}

void storeSet(const juce::File& file, const juce::String& presetId, std::optional<float> trimDb) {
  if (presetId.isEmpty())
    return;
  auto store = readStore(file);
  auto* obj = store.getDynamicObject();
  if (trimDb.has_value())
    obj->setProperty(presetId, juce::roundToInt(*trimDb * 100.0f) / 100.0);
  else if (obj->hasProperty(presetId))
    obj->removeProperty(presetId);
  else
    return;
  writeStore(file, store);
}

std::optional<float> storeGet(const juce::File& file, const juce::String& presetId) {
  if (presetId.isEmpty())
    return std::nullopt;
  const auto value = readStore(file).getProperty(presetId, juce::var());
  if (!value.isDouble() && !value.isInt() && !value.isInt64())
    return std::nullopt;
  const auto trim = static_cast<float>(static_cast<double>(value));
  if (!std::isfinite(trim))
    return std::nullopt;
  return trim;
}

class PresetLevelTimer : public juce::Timer {
public:
  explicit PresetLevelTimer(TONE3000Processor& p) : processor(p) {}
  void timerCallback() override { processor.presetLevelTick(); }

private:
  TONE3000Processor& processor;
};

}  // namespace

juce::File TONE3000Processor::presetLevelStoreFile() const {
  // Beside the preset files (the *.t3kpreset scan never picks it up), so it
  // follows the preset store wherever it is rooted (tests use a temp dir).
  return presetManager.userPresetsDir().getChildFile("preset-levels.json");
}

void TONE3000Processor::disablePresetLevelForTesting() { presetLevelDefaultOn.store(false); }

void TONE3000Processor::initPresetLevel() {
  // An empty rig holds unity until something is loaded.
  presetLevel.lock(0.0f, true);
  presetLevel.setEnabled(presetLevelDefaultOn.load() &&
                         openSettings().getBoolValue(kPresetLevelEnabledKey, true));
  if (juce::MessageManager::getInstanceWithoutCreating() != nullptr) {
    presetLevelTimer = std::make_unique<PresetLevelTimer>(*this);
    presetLevelTimer->startTimerHz(4);
  }
}

void TONE3000Processor::setPresetLevelEnabled(bool enabled, bool persist) {
  if (presetLevel.enabled() == enabled)
    return;
  presetLevel.setEnabled(enabled);
  if (persist) {
    auto settings = openSettings();
    settings.setValue(kPresetLevelEnabledKey, enabled);
    if (!settings.saveIfNeeded())
      juce::Logger::writeToLog("[PresetLevel] Couldn't write the settings file");
  }
  juce::Logger::writeToLog(juce::String("[PresetLevel] Preset volume leveling ") +
                           (enabled ? "enabled" : "disabled"));
  // Changes made while it was off were not tracked: catch up now.
  if (enabled)
    presetLevelTick();
  bumpChainRevision();
}

void TONE3000Processor::relearnPresetLevel() {
  juce::ScopedLock lock(chainMutex);
  presetLevelCache.erase(presetLevelSignature);
  if (presetLevelSignature.isEmpty()) {
    presetLevel.lock(0.0f, false);
    return;
  }
  presetLevel.learn();
  juce::Logger::writeToLog("[PresetLevel] Relearning the rig's level");
}

juce::var TONE3000Processor::getPresetLevelStatus() const {
  juce::DynamicObject::Ptr obj = new juce::DynamicObject();
  const auto state = presetLevel.state();
  obj->setProperty("enabled", presetLevel.enabled());
  obj->setProperty("state", state == PresetLevel::State::Off        ? "off"
                            : state == PresetLevel::State::Learning ? "learning"
                                                                    : "locked");
  obj->setProperty("trimDb", static_cast<double>(presetLevel.trimDb()));
  obj->setProperty("progress", static_cast<double>(presetLevel.progress()));
  obj->setProperty("targetLufs", static_cast<double>(PresetLevel::kTargetLufs));
  return juce::var(obj.get());
}

juce::String TONE3000Processor::presetLevelChainSignature() const {
  // Which models play, where: the lanes that are live, in signal order.
  // Power, gains, EQ and mix are left out on purpose (see Processor.h).
  juce::StringArray parts;
  const bool stereo = stereoEnabled.load();
  for (const ChainSide side : kChainSides) {
    if ((side == ChainSide::Head && !chainBranch.active) ||
        (side == ChainSide::Tail && !chainMerge.active) || (side == ChainSide::Right && !stereo))
      continue;
    juce::StringArray blocks;
    for (const auto& block : lane(side))
      if (block != nullptr && block->type != ChainBlockType::INSERT)
        blocks.add(chainBlockTypeToString(block->type) + ":" + juce::String(block->toneId) + ":" +
                   juce::String(block->activeModelId));
    if (!blocks.isEmpty())
      parts.add(juce::String(chainSideName(side)) + "=" + blocks.joinIntoString(","));
  }
  return parts.joinIntoString("|");
}

void TONE3000Processor::writePresetLevel(juce::ValueTree& snapshot) const {
  // Only a trim that belongs to the chain being captured: right after a tone
  // edit the leveler still holds the previous rig's trim until the tick
  // notices, and that must not be written into the new rig's snapshot.
  if (presetLevel.state() != PresetLevel::State::Locked)
    return;
  if (presetLevelChainSignature() != presetLevelSignature || presetLevelSignature.isEmpty())
    return;
  snapshot.setProperty(kSnapshotTrimKey, juce::roundToInt(presetLevel.trimDb() * 100.0f) / 100.0,
                       nullptr);
}

void TONE3000Processor::presetLevelRestored(const juce::ValueTree& snapshot) {
  presetLevelSignature = presetLevelChainSignature();
  presetLevelPresetId.clear();
  presetLevelSeenLearned = presetLevel.learnedCount();
  if (presetLevelSignature.isEmpty()) {
    presetLevel.lock(0.0f, true);
    return;
  }
  if (snapshot.hasProperty(kSnapshotTrimKey)) {
    const auto trim = static_cast<float>(static_cast<double>(snapshot.getProperty(kSnapshotTrimKey)));
    if (std::isfinite(trim)) {
      presetLevel.lock(trim, true);
      presetLevelCache[presetLevelSignature] = trim;
      return;
    }
  }
  presetLevel.learn();
}

void TONE3000Processor::presetLevelPresetApplied(const juce::String& presetId) {
  if (presetLevelSignature.isEmpty())
    return;
  presetLevelPresetId = presetId;
  if (const auto trim = storeGet(presetLevelStoreFile(), presetId)) {
    presetLevel.lock(*trim, true);
    presetLevelCache[presetLevelSignature] = *trim;
  }
}

void TONE3000Processor::presetLevelPresetSaved(const juce::String& presetId) {
  std::optional<float> trim;
  {
    juce::ScopedLock lock(chainMutex);
    if (presetLevelChainSignature() != presetLevelSignature)
      presetLevelTick();  // a tone edit the tick hasn't seen yet: adopt it first
    presetLevelPresetId = presetId;
    if (presetLevel.state() == PresetLevel::State::Locked && !presetLevelSignature.isEmpty())
      trim = presetLevel.trimDb();
  }
  // The file now carries the trim (or doesn't); the store must not shadow it
  // with an older one.
  storeSet(presetLevelStoreFile(), presetId, trim);
}

void TONE3000Processor::presetLevelTick() {
  juce::String recordUnder;
  float learnedTrim = 0.0f;
  {
    juce::ScopedLock lock(chainMutex);

    // A finished learn first: it belongs to the signature it was started
    // for, even when a tone edit landed in the same tick.
    const auto learned = presetLevel.learnedCount();
    if (learned != presetLevelSeenLearned) {
      presetLevelSeenLearned = learned;
      learnedTrim = presetLevel.trimDb();
      if (!presetLevelSignature.isEmpty())
        presetLevelCache[presetLevelSignature] = learnedTrim;
      recordUnder = presetLevelPresetId;
      juce::Logger::writeToLog("[PresetLevel] Learned the rig's level: trim " +
                               juce::String(learnedTrim, 1) + " dB");
    }

    if (presetLevel.enabled()) {
      const auto signature = presetLevelChainSignature();
      if (signature != presetLevelSignature) {
        presetLevelSignature = signature;
        // Re-toned: whatever is learned now is not the preset's sound.
        presetLevelPresetId.clear();
        if (signature.isEmpty())
          presetLevel.lock(0.0f, false);
        else if (const auto it = presetLevelCache.find(signature); it != presetLevelCache.end())
          presetLevel.lock(it->second, false);
        else
          presetLevel.learn();
      }
    }
  }
  if (recordUnder.isNotEmpty())
    storeSet(presetLevelStoreFile(), recordUnder, learnedTrim);
}
