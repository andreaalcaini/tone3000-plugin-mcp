#include "PluginHeader.h"

#include "core/Brand.h"
#include "core/CustomIcons.h"
#include "core/Design.h"
#include "core/Help.h"
#include "core/Paint.h"
#include "core/Theme.h"
#include "widgets/Clickable.h"

namespace t3k::ui {

namespace {
constexpr int kPadX = 24;
constexpr int kGroupGap = 40;  // between header items
constexpr int kPairGap = 16;   // tight pairs (undo/redo)
constexpr int kPresetGap = 16;  // presets ↔ stereo, tighter to fit the snapshots
constexpr int kLogoWidth = 160;
constexpr int kLogoHeight = 24;  // 160 * 32 / 210, rounded like the browser

// Lucide "sparkles" (ISC), the Assistant's button.
constexpr const char* kSparkles =
    R"svg(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="#ffffff" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M9.937 15.5A2 2 0 0 0 8.5 14.063l-6.135-1.582a.5.5 0 0 1 0-.962L8.5 9.936A2 2 0 0 0 9.937 8.5l1.582-6.135a.5.5 0 0 1 .963 0L14.063 8.5A2 2 0 0 0 15.5 9.937l6.135 1.581a.5.5 0 0 1 0 .964L15.5 14.063a2 2 0 0 0-1.437 1.437l-1.582 6.135a.5.5 0 0 1-.963 0z"/><path d="M20 3v4"/><path d="M22 5h-4"/><path d="M4 17v2"/><path d="M5 18H3"/></svg>)svg";
}  // namespace

// The wordmark links to tone3000.com.
class PluginHeader::LogoLink : public Clickable {
public:
  LogoLink() : Clickable({}) {
    setTitle("TONE3000");  // tone3000.com, to a screen reader
    setMouseCursor(juce::MouseCursor::PointingHandCursor);
    onClick = [] { juce::URL("https://www.tone3000.com").launchInDefaultBrowser(); };
  }
  void paintButton(juce::Graphics& g, bool, bool) override {
    Brand::drawLogo(g, getLocalBounds().toFloat());
  }
};

PluginHeader::PluginHeader(Services& services)
    : services_(services),
      logo_(std::make_unique<LogoLink>()),
      presetBar_(services),
      snapshotBar_(services),
      tuner_(custom_icons::kTuningFork, 28, 18),
      night_(custom_icons::kMoon, 28, 18),
      nightEnabled_(services.backend, "nightEnabled"),
      record_(custom_icons::kRecord, 28, 18),
      assistant_(kSparkles, 28, 18) {
  addAndMakeVisible(*logo_);
  addAndMakeVisible(presetBar_);
  addAndMakeVisible(snapshotBar_);

  stereo_.onToggle = [this](bool stereo) {
    if (onStereoToggle) onStereoToggle(stereo);
  };
  tools_.addAndMakeVisible(stereo_);

  tuner_.setHelpText(help::text(help::Key::tuner));
  tuner_.setFillWhenActive(true);
  tuner_.onClick = [this] {
    if (onToggleTuner) onToggleTuner(!tunerShown_);
  };
  tools_.addAndMakeVisible(tuner_);

  assistant_.setHelpText("Assistant: Ask Claude to find and load a sound for you.");
  assistant_.onClick = [this] {
    if (onToggleAssistant) onToggleAssistant();
  };
  tools_.addAndMakeVisible(assistant_);
  night_.setHelpText(help::text(help::Key::nightMode));
  night_.onClick = [this] { nightEnabled_.set(!nightEnabled_.boolValue()); };
  nightEnabled_.onChange = [this] { syncNight(); };
  tools_.addAndMakeVisible(night_);
  syncNight();
  record_.setHelpText(help::text(help::Key::saveTake));
  record_.onClick = [this] { recordPressed(); };
  tools_.addAndMakeVisible(record_);
  refreshRecord();

  undo_.setHelpText(help::text(help::Key::undo));
  undo_.onClick = [this] {
    if (onUndo) onUndo();
  };
  redo_.setHelpText(help::text(help::Key::redo));
  redo_.onClick = [this] {
    if (onRedo) onRedo();
  };
  tools_.addAndMakeVisible(undo_);
  tools_.addAndMakeVisible(redo_);

  account_.onOpenSettings = [this] {
    if (onOpenSettings) onOpenSettings();
  };
  account_.onLogin = [this] {
    if (onLogin) onLogin();
  };
  account_.onLogout = [this] {
    if (onLogout) onLogout();
  };
  tools_.addAndMakeVisible(account_);
  addAndMakeVisible(tools_);

  // Left to right, as the bar reads (JUCE would sort by top edge first).
  logo_->setExplicitFocusOrder(1);
  snapshotBar_.setExplicitFocusOrder(2);
  presetBar_.setExplicitFocusOrder(3);
  tools_.setExplicitFocusOrder(4);
  int order = 1;
  for (juce::Component* c : std::initializer_list<juce::Component*>{&stereo_, &assistant_, &tuner_, &night_, &record_, &undo_, &redo_, &account_})
    c->setExplicitFocusOrder(order++);

  services_.chain.addListener(this);
  services_.session.addListener(this);
  sessionChanged();
  chainChanged(services_.chain.state());
  setTunerShown(false);
  setAssistantShown(false);
  setSize(design::kWidth, kHeight);
}

PluginHeader::~PluginHeader() {
  services_.session.removeListener(this);
  services_.chain.removeListener(this);
}

void PluginHeader::sessionChanged() {
  const auto& session = services_.session;
  account_.setAuthenticated(session.authenticated());
  const auto user = session.user();
  account_.setDisplayName(user ? user->name() : juce::String());
  const auto url = user ? user->avatarUrl : juce::String();
  if (url == avatarUrl_ && (url.isNotEmpty() || !session.authenticated())) return;
  avatarUrl_ = url;
  account_.setAvatar(services_.images, url);
}

void PluginHeader::setTunerShown(bool shown) {
  tunerShown_ = shown;
  // Lit + HIGHLIGHT fill while the tuner is up; the icon itself stays white.
  tuner_.setActive(true);
  tuner_.setFillWhenActive(shown);
}

void PluginHeader::syncNight() {
  const bool on = nightEnabled_.boolValue();
  night_.setActive(on);
  night_.setFillWhenActive(on);
  night_.setToggleable(true);
  night_.setToggleState(on, juce::dontSendNotification);
  night_.repaint();
}

void PluginHeader::refreshRecord() {
  // Lit while the recorder keeps the last minutes; muted when it is off (in
  // a DAW, until the first press turns it on).
  record_.setActive(services_.backend.takeRecorderEnabled() && !savingTake_);
  record_.setColour(services_.backend.takeRecorderEnabled() ? std::optional<juce::Colour>(juce::Colour(0xffe5484d))
                                                            : std::nullopt);
}

void PluginHeader::recordPressed() {
  auto& backend = services_.backend;
  if (!backend.takeRecorderEnabled()) {
    backend.setTakeRecorderEnabled(true);
    refreshRecord();
    services_.toast.show("Recording on: press again to save what you played");
    return;
  }
  if (savingTake_) return;
  savingTake_ = true;
  refreshRecord();
  juce::Component::SafePointer<PluginHeader> self(this);
  backend.saveTake([self](juce::var result) {
    if (self == nullptr) return;
    self->savingTake_ = false;
    self->refreshRecord();
    if (static_cast<bool>(result.getProperty("ok", false))) {
      const int secs = juce::roundToInt(static_cast<double>(result.getProperty("seconds", 0.0)));
      self->services_.toast.show("Take saved (" + juce::String(secs / 60) + ":" +
                                 juce::String(secs % 60).paddedLeft('0', 2) + ")");
    } else {
      const auto why = result.getProperty("error", "could not save the take").toString();
      self->services_.toast.show(why.substring(0, 1).toUpperCase() + why.substring(1));
    }
  });
}

void PluginHeader::setAssistantShown(bool shown) {
  assistant_.setActive(true);
  assistant_.setFillWhenActive(shown);
}

void PluginHeader::chainChanged(const ChainState& state) {
  undo_.setEnabled(state.canUndo);
  redo_.setEnabled(state.canRedo);
  stereo_.setStereoEnabled(state.stereoEnabled);
}

void PluginHeader::paint(juce::Graphics& g) {
  g.fillAll(theme::kBlack);
  paint::hairlineH(g, 0, static_cast<float>(getWidth()), static_cast<float>(getHeight() - 1),
                   theme::kBorder);
}

void PluginHeader::resized() {
  // The 1px bottom border is inside the 64px box; items centre in the 63px
  // content row like the flex container did.
  auto area = getLocalBounds().withTrimmedBottom(1).reduced(kPadX, 0);
  // 31.5 in the browser; rounding up puts even-height boxes where the
  // browser's anti-aliased edges land.
  const int cy = (area.getHeight() + 1) / 2;
  auto place = [&](juce::Component& c, int right) {
    c.setBounds(right - c.getWidth(), cy - c.getHeight() / 2, c.getWidth(), c.getHeight());
    return c.getX();
  };

  logo_->setBounds(area.getX(), cy - kLogoHeight / 2, kLogoWidth, kLogoHeight);
  tools_.setBounds(getLocalBounds());  // placed in header coordinates, then fitted

  // Right group, laid out from the right edge: account · undo/redo · night ·
  // tuner (a tight pair) ·
  // stereo · presets, 40px apart (16px inside the pairs).
  // With every tool button in the bar the gaps tighten so the snapshots
  // still fit between the logo and the preset bar.
  constexpr int kToolGap = 8;
  constexpr int kTightGroupGap = 28;
  int x = place(account_, area.getRight()) - kTightGroupGap;
  x = place(redo_, x) - kPairGap;
  x = place(undo_, x) - kTightGroupGap;
  x = place(night_, x) - kToolGap;
  x = place(record_, x) - kToolGap;
  x = place(tuner_, x) - kToolGap;
  x = place(assistant_, x) - kTightGroupGap;
  x = place(stereo_, x) - kPresetGap;
  tools_.fitToChildren();
  x = place(presetBar_, x);
  // Snapshots centred in the space between the logo and the preset bar: a
  // row when it fits, else a 2x2 grid.
  const int gapLeft = logo_->getRight();
  const bool row = x - gapLeft >= SnapshotBar::kWidth + 16;
  const int w = row ? SnapshotBar::kWidth : SnapshotBar::kCompactSize;
  const int h = row ? SnapshotBar::kHeight : SnapshotBar::kCompactSize;
  snapshotBar_.setBounds(gapLeft + (x - gapLeft - w) / 2, cy - h / 2, w, h);
}

}  // namespace t3k::ui
