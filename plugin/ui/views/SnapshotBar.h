// Top-bar quick snapshots: four numbered slots (default names Clean, Crunch,
// Lead, Ambient) between the logo and the preset bar. Click a stored slot to
// recall it, click an empty one to store the current rig there; right-click
// (touch: hold) for Save here / Clear. The slot last saved or recalled is
// lit. Pure view over ChainStore: the slots ride the chain state
// (Processor::getSnapshots), so saves from the MCP bridge or a MIDI recall
// show up on the next poll.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <array>
#include <memory>

#include "services/Services.h"
#include "widgets/AccessibleGroup.h"

namespace t3k::ui {

class ContextMenu;

class SnapshotBar : public juce::Component, private ChainStore::Listener {
public:
  std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override { return a11y::groupHandler(*this); }
  static constexpr int kSlots = 4;
  static constexpr int kSlotSize = 26;
  static constexpr int kGap = 4;
  static constexpr int kWidth = kSlots * kSlotSize + (kSlots - 1) * kGap;
  static constexpr int kHeight = kSlotSize;
  // 2x2 grid used when the header has no room for the row.
  static constexpr int kCompactSlot = 22;
  static constexpr int kCompactGap = 3;
  static constexpr int kCompactSize = 2 * kCompactSlot + kCompactGap;

  explicit SnapshotBar(Services& services);
  ~SnapshotBar() override;

  // Recall leaves the tuner / any takeover first (wired by the owner, like
  // PresetBar::beforeLoad).
  std::function<void()> beforeRecall;

  void resized() override;

private:
  class Slot;

  void chainChanged(const ChainState& state) override;
  void press(int slot);
  void openMenu(int slot, juce::Point<int> point);
  void save(int slot);

  Services& services_;
  std::array<std::unique_ptr<Slot>, kSlots> slots_;
  std::unique_ptr<ContextMenu> menu_;
};

}  // namespace t3k::ui
