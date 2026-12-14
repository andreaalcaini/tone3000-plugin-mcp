#include "SnapshotBar.h"

#include "core/Fonts.h"
#include "core/Help.h"
#include "core/Paint.h"
#include "core/Theme.h"
#include "widgets/Clickable.h"
#include "widgets/ContextMenu.h"

namespace t3k::ui {

class SnapshotBar::Slot : public Clickable {
public:
  explicit Slot(int index) : Clickable({}), index_(index) {
    setMouseCursor(juce::MouseCursor::PointingHandCursor);
  }

  std::function<void(juce::Point<int>)> onMenu;

  void set(const SnapshotSlot& slot, bool active) {
    name_ = slot.name;
    filled_ = slot.filled;
    active_ = active;
    const juce::String number(index_ + 1);
    setTitle("Snapshot " + number + ": " + name_ + (filled_ ? juce::String() : " (empty)"));
    const juce::String from = slot.fromPreset.isNotEmpty() ? " (from " + slot.fromPreset + ")" : juce::String();
    setHelpText(filled_ ? "Snapshot " + number + " · " + name_ + from +
                              ": click recalls. Right-click: save here, clear."
                        : "Snapshot " + number + " · " + name_ +
                              " (empty): click stores the current rig here.");
    repaint();
  }

  void mouseDown(const juce::MouseEvent& e) override {
    if (e.mods.isPopupMenu() && !e.source.isTouch()) {
      if (onMenu) onMenu(e.getPosition());
      return;
    }
    Clickable::mouseDown(e);
  }

  void paintButton(juce::Graphics& g, bool highlighted, bool down) override {
    const auto box = getLocalBounds().toFloat().reduced(0.5f);
    constexpr float corner = 6.0f;
    if (active_) {
      g.setColour(theme::kWhite);
      g.fillRoundedRectangle(box, corner);
    } else if (highlighted || down) {
      g.setColour(theme::kHighlight);
      g.fillRoundedRectangle(box, corner);
    }
    if (!active_) {
      g.setColour(filled_ ? theme::kMuted : theme::kBorder);
      g.drawRoundedRectangle(box, corner, 1.0f);
    }
    const juce::Colour ink = active_ ? theme::kBlack : filled_ ? theme::kWhite : theme::kGray;
    paint::text(g, juce::String(index_ + 1), getLocalBounds(), Fonts::sans(getHeight() < 24 ? 11 : 13, /*bold=*/filled_), ink,
                juce::Justification::centred);
  }

private:
  int index_;
  juce::String name_;
  bool filled_ = false;
  bool active_ = false;
};

SnapshotBar::SnapshotBar(Services& services) : services_(services) {
  a11y::makeGroup(*this, "Snapshots");
  for (int i = 0; i < kSlots; ++i) {
    auto& slot = slots_[static_cast<size_t>(i)];
    slot = std::make_unique<Slot>(i);
    slot->onClick = [this, i] { press(i); };
    slot->onMenu = [this, i](juce::Point<int> p) { openMenu(i, p); };
    slot->setExplicitFocusOrder(i + 1);
    addAndMakeVisible(*slot);
  }
  services_.chain.addListener(this);
  setSize(kWidth, kHeight);
  chainChanged(services_.chain.state());
}

SnapshotBar::~SnapshotBar() {
  services_.chain.removeListener(this);
  if (menu_) menu_->close();
}

void SnapshotBar::resized() {
  if (getWidth() >= kWidth) {
    for (int i = 0; i < kSlots; ++i)
      slots_[static_cast<size_t>(i)]->setBounds(i * (kSlotSize + kGap), 0, kSlotSize, kSlotSize);
    return;
  }
  // Compact 2x2 grid when the header is crowded (see PluginHeader::resized).
  const int size = juce::jmax(12, juce::jmin((getWidth() - kCompactGap) / 2, (getHeight() - kCompactGap) / 2));
  for (int i = 0; i < kSlots; ++i)
    slots_[static_cast<size_t>(i)]->setBounds((i % 2) * (size + kCompactGap), (i / 2) * (size + kCompactGap), size, size);
}

void SnapshotBar::chainChanged(const ChainState& state) {
  for (int i = 0; i < kSlots; ++i) {
    SnapshotSlot slot{i, {}, false, {}};
    for (const auto& s : state.snapshots)
      if (s.slot == i) slot = s;
    if (slot.name.isEmpty()) slot.name = "Slot " + juce::String(i + 1);
    slots_[static_cast<size_t>(i)]->set(slot, state.activeSnapshot == i);
  }
}

namespace {
bool isFilled(const ChainState& state, int slot) {
  for (const auto& s : state.snapshots)
    if (s.slot == slot) return s.filled;
  return false;
}
juce::String slotName(const ChainState& state, int slot) {
  for (const auto& s : state.snapshots)
    if (s.slot == slot && s.name.isNotEmpty()) return s.name;
  return "Snapshot " + juce::String(slot + 1);
}
}  // namespace

void SnapshotBar::press(int slot) {
  const auto& state = services_.chain.state();
  if (!isFilled(state, slot)) {
    save(slot);
    return;
  }
  if (beforeRecall) beforeRecall();
  if (services_.chain.recallSnapshot(slot)) services_.toast.show(slotName(state, slot));
}

void SnapshotBar::save(int slot) {
  if (services_.chain.saveSnapshot(slot))
    services_.toast.show("Saved to snapshot " + juce::String(slot + 1) + " · " +
                         slotName(services_.chain.state(), slot));
}

void SnapshotBar::openMenu(int slot, juce::Point<int> point) {
  if (menu_ && menu_->isOpen()) return;
  // A dismissed row may still be executing its callback.
  if (auto* old = menu_.release()) juce::MessageManager::callAsync([old] { delete old; });
  const bool filled = isFilled(services_.chain.state(), slot);
  menu_ = std::make_unique<ContextMenu>(std::vector<ContextMenu::Item>{
      {"Recall", std::nullopt, help::Key::snapshotRecall, [this, slot] { press(slot); }, !filled},
      {"Save here", Icon::Save, help::Key::snapshotSave, [this, slot] { save(slot); }},
      {"Clear", Icon::Trash2, help::Key::snapshotClear,
       [this, slot] { services_.chain.clearSnapshot(slot); }, !filled},
  });
  menu_->setTitle("Snapshot " + juce::String(slot + 1) + " menu");
  auto& source = *slots_[static_cast<size_t>(slot)];
  menu_->openAtPoint(*this, point + source.getPosition());
}

}  // namespace t3k::ui
