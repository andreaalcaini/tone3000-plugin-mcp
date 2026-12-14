// Shows the smart tuner's alerts ("B string 14 cents flat: time to retune",
// "Time for new strings") as a toast while the editor is open. Polls the
// backend about once a second on the UiClock; an alert raised while the
// editor was closed is shown only if it is still fresh.
#pragma once

#include "Toast.h"
#include "UiClock.h"
#include "backend/Backend.h"

namespace t3k::ui {

class SmartTunerToasts : private UiClock::Listener {
public:
  static constexpr int kPollTicks = UiClock::kHz;  // ~1 s
  static constexpr int kShowMs = 6000;
  static constexpr double kFreshMs = 30'000.0;

  SmartTunerToasts(Backend& backend, UiClock& clock, Toast& toast) : backend_(backend), clock_(clock), toast_(toast) {
    // Alerts already up when the editor opens stay in the MCP status only,
    // unless they are recent.
    const auto a = backend_.getSmartTunerAlert();
    if (a.isObject() && static_cast<double>(a.getProperty("age_ms", 0.0)) > kFreshMs)
      lastId_ = a.getProperty("id", 0);
    clock_.addListener(this);
  }
  ~SmartTunerToasts() override { clock_.removeListener(this); }

private:
  void tick() override {
    if (++ticks_ < kPollTicks) return;
    ticks_ = 0;
    const auto a = backend_.getSmartTunerAlert();
    if (!a.isObject()) return;
    const int id = a.getProperty("id", 0);
    if (id <= lastId_) return;
    lastId_ = id;
    if (static_cast<double>(a.getProperty("age_ms", 0.0)) <= kFreshMs)
      toast_.showFor(a.getProperty("message", "").toString(), kShowMs);
  }

  Backend& backend_;
  UiClock& clock_;
  Toast& toast_;
  int ticks_ = 0;
  int lastId_ = 0;
};

}  // namespace t3k::ui
