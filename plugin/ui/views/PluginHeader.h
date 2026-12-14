// Full-width top bar (port of PluginHeader.tsx): logo, preset controls,
// stereo toggle, tuner, night mode, save take, undo/redo and the account menu.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include "AccountMenu.h"
#include "PresetBar.h"
#include "SnapshotBar.h"
#include "StereoModeToggle.h"
#include "core/Design.h"
#include "services/ParamBinding.h"
#include "services/Services.h"
#include "widgets/IconButton.h"
#include "widgets/AccessibleGroup.h"

namespace t3k::ui {

class PluginHeader : public juce::Component, private ChainStore::Listener, private ToneSession::Listener {
public:
  std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override { return a11y::ignoredHandler(*this); }
  static constexpr int kHeight = design::kHeaderHeight;

  explicit PluginHeader(Services& services);
  ~PluginHeader() override;

  PresetBar& presetBar() { return presetBar_; }
  SnapshotBar& snapshotBar() { return snapshotBar_; }

  void setTunerShown(bool shown);
  // Lit while the Assistant panel is open.
  void setAssistantShown(bool shown);
  void focusTunerButton() { if (tuner_.isShowing()) tuner_.grabKeyboardFocus(); }
  void focusAccount() { if (account_.isShowing()) account_.grabKeyboardFocus(); }

  std::function<void(bool show)> onToggleTuner;
  std::function<void()> onToggleAssistant;
  std::function<void(bool stereo)> onStereoToggle;
  std::function<void()> onUndo, onRedo, onOpenSettings, onLogin, onLogout;

  void paint(juce::Graphics& g) override;
  void resized() override;

private:
  class LogoLink;

  void chainChanged(const ChainState& state) override;
  // Signed in / out, or the identity refreshed: the account pill's menu
  // and avatar follow the session.
  void sessionChanged() override;
  void syncNight();

  Services& services_;
  juce::String avatarUrl_;
  std::unique_ptr<LogoLink> logo_;
  PresetBar presetBar_;
  SnapshotBar snapshotBar_;
  StereoModeToggle stereo_;
  IconButton tuner_;
  // Night mode (NightMode.h): lit with the highlight fill while on.
  IconButton night_;
  ParamBinding nightEnabled_;
  IconButton record_;
  IconButton assistant_;
  IconButton undo_{Icon::Undo2, 28};
  IconButton redo_{Icon::Redo2, 28};
  AccountMenu account_;
  // Mono/stereo, tuner, undo/redo and account: one group for screen
  // readers and the group keys, the preset bar being another.
  a11y::AccessibleGroup tools_{"Toolbar", true};
  bool tunerShown_ = false;
  bool savingTake_ = false;

  void recordPressed();
  void refreshRecord();
};

}  // namespace t3k::ui
