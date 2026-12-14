#include "SmartTuner.h"

#include "AppData.h"

#include <algorithm>
#include <cmath>

namespace smarttuner {

namespace {

const char* const kNames[] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "G#", "A", "Bb", "B"};

double median(std::vector<double> v) {
  if (v.empty()) return 0.0;
  std::sort(v.begin(), v.end());
  const size_t n = v.size();
  return n % 2 == 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

}  // namespace

std::vector<int> tuningPreset(const juce::String& rawName) {
  const auto name = rawName.trim().toLowerCase().replaceCharacter('_', '-').replaceCharacter(' ', '-');
  if (name == "standard" || name == "e-standard" || name == "e") return {40, 45, 50, 55, 59, 64};
  if (name == "eb" || name == "eb-standard" || name == "half-step-down") return {39, 44, 49, 54, 58, 63};
  if (name == "d" || name == "d-standard" || name == "whole-step-down") return {38, 43, 48, 53, 57, 62};
  if (name == "drop-d") return {38, 45, 50, 55, 59, 64};
  if (name == "drop-c") return {36, 43, 48, 53, 57, 62};
  if (name == "open-g") return {38, 43, 50, 55, 59, 62};
  if (name == "open-d") return {38, 45, 50, 54, 57, 62};
  if (name == "dadgad") return {38, 45, 50, 55, 57, 62};
  if (name == "7-standard" || name == "7-string") return {35, 40, 45, 50, 55, 59, 64};
  return {};
}

int parseNoteName(const juce::String& raw) {
  const auto s = raw.trim();
  if (s.length() < 2) return -1;
  static const int kBase[] = {9, 11, 0, 2, 4, 5, 7};  // A B C D E F G
  const auto letter = juce::CharacterFunctions::toUpperCase(s[0]);
  if (letter < 'A' || letter > 'G') return -1;
  int pc = kBase[letter - 'A'];
  int i = 1;
  if (s[i] == '#') {
    ++pc;
    ++i;
  } else if (s[i] == 'b') {
    --pc;
    ++i;
  }
  const auto octaveText = s.substring(i);
  if (octaveText.isEmpty() || !octaveText.containsOnly("-0123456789")) return -1;
  const int octave = octaveText.getIntValue();
  const int midi = (octave + 1) * 12 + pc;
  return midi >= 12 && midi <= 108 ? midi : -1;
}

juce::String noteName(int midi) {
  if (midi < 0) return {};
  return juce::String(kNames[midi % 12]) + juce::String(midi / 12 - 1);
}

bool TuningDrift::Snapshot::anyOut() const {
  if (overallOut) return true;
  for (const auto& s : strings)
    if (s.outOfTune) return true;
  return false;
}

void TuningDrift::setSettings(const DriftSettings& s) {
  settings_ = s;
  reset();
}

void TuningDrift::reset() {
  notes_.clear();
  perString_.assign(settings_.openStrings.size(), {});
  seg_.clear();
  segMidi_ = -1;
}

void TuningDrift::addReading(double frequency, double confidence, double nowMs) {
  expire(nowMs);
  if (frequency <= 0.0 || confidence < kMinConfidence || settings_.referenceHz <= 0.0) {
    closeSegment();
    return;
  }
  const double midiF = 69.0 + 12.0 * std::log2(frequency / settings_.referenceHz);
  const int midi = juce::roundToInt(midiF);
  const double cents = (midiF - midi) * 100.0;

  // A new pitch, or a gap in the readings, starts a new note.
  if (midi != segMidi_ || (!seg_.empty() && nowMs - seg_.back().first > 200.0)) {
    closeSegment();
    segMidi_ = midi;
    segStartMs_ = nowMs;
  }
  if (nowMs - segStartMs_ <= kAttackMs + kSettledSpanMs) seg_.emplace_back(nowMs, cents);
}

void TuningDrift::closeSegment() {
  if (segMidi_ >= 0 && !seg_.empty()) {
    std::vector<double> settled;
    double first = -1, last = -1;
    for (const auto& [t, c] : seg_) {
      if (t < segStartMs_ + kAttackMs) continue;
      if (first < 0) first = t;
      last = t;
      settled.push_back(c);
    }
    if (static_cast<int>(settled.size()) >= kMinReadings && last - first >= kMinSettledMs) {
      const auto [lo, hi] = std::minmax_element(settled.begin(), settled.end());
      if (*hi - *lo <= kMaxSpreadCents) {
        const Note note{segMidi_, median(settled), last};
        notes_.push_back(note);
        while (notes_.size() > kMaxNotes) notes_.pop_front();
        for (size_t i = 0; i < settings_.openStrings.size(); ++i) {
          if (settings_.openStrings[i] != segMidi_) continue;
          if (perString_.size() != settings_.openStrings.size()) perString_.assign(settings_.openStrings.size(), {});
          perString_[i].push_back(note);
          while (perString_[i].size() > kMaxPerString) perString_[i].pop_front();
        }
      }
    }
  }
  seg_.clear();
  segMidi_ = -1;
}

void TuningDrift::expire(double nowMs) {
  const auto old = [nowMs](const Note& n) { return nowMs - n.timeMs > kMaxAgeMs; };
  while (!notes_.empty() && old(notes_.front())) notes_.pop_front();
  for (auto& q : perString_)
    while (!q.empty() && old(q.front())) q.pop_front();
}

TuningDrift::Snapshot TuningDrift::snapshot(double nowMs) const {
  Snapshot snap;
  const auto fresh = [nowMs](const Note& n) { return nowMs - n.timeMs <= kMaxAgeMs; };
  std::vector<double> all;
  for (const auto& n : notes_)
    if (fresh(n)) all.push_back(n.cents);
  snap.notes = all.size();
  if (all.size() >= kMinNotesOverall) {
    snap.overallCents = median(all);
    snap.overallOut = std::abs(*snap.overallCents) >= settings_.thresholdCents;
  }
  for (size_t i = 0; i < settings_.openStrings.size(); ++i) {
    StringDrift s;
    s.index = static_cast<int>(i);
    s.midi = settings_.openStrings[i];
    std::vector<double> values;
    if (i < perString_.size())
      for (const auto& n : perString_[i])
        if (fresh(n)) values.push_back(n.cents);
    s.samples = values.size();
    if (!values.empty()) s.cents = median(values);
    s.outOfTune = s.samples >= kMinNotesPerString && std::abs(s.cents) >= settings_.thresholdCents;
    snap.strings.push_back(s);
  }
  return snap;
}

WearAdvice adviseStrings(const WearInput& in, const WearLimits& limits) {
  WearAdvice out;
  const auto hours = juce::String(in.playedHours, 1);
  if (!in.changeKnown) {
    out.status = "unknown";
    out.reasons.add("No string change logged yet; " + hours +
                    " h played since tracking began. Log the next change (or the last one's date) to get advice.");
    return out;
  }
  const double limH = juce::jmax(1.0, limits.changeAfterHours);
  const double limD = juce::jmax(1.0, limits.changeAfterDays);
  out.hoursLeft = juce::jmax(0.0, limH - in.playedHours);

  if (in.playedHours < kBreakInHours && in.daysSinceChange < 7.0) {
    out.status = "new";
    out.reasons.add("New strings still stretching (" + hours +
                    " h played): retuning often in the first couple of hours is normal.");
    return out;
  }

  double ratio = juce::jmax(in.playedHours / limH, in.daysSinceChange / limD);
  out.reasons.add(hours + " h played (change around " + juce::String(limH, 0) + " h)");
  out.reasons.add(juce::String(juce::roundToInt(in.daysSinceChange)) + " days on (change around " +
                  juce::String(limD, 0) + " days)");

  // Strings that keep going out of tune once broken in are going dead.
  const double settledHours = in.playedHours - kBreakInHours;
  if (settledHours >= 10.0 && in.settledAlerts / settledHours >= 0.5) {
    ratio = juce::jmax(ratio, 0.8);
    out.reasons.add("they keep drifting out of tune (" + juce::String(in.settledAlerts) + " drift alerts in " +
                    juce::String(settledHours, 0) + " h)");
  }
  out.status = ratio >= 1.0 ? "change_now" : ratio >= 0.8 ? "change_soon" : "good";
  return out;
}

}  // namespace smarttuner

using namespace smarttuner;

namespace {

juce::String stringLabel(const std::vector<int>& open, size_t index) {
  const int midi = open[index];
  const juce::String letter = noteName(midi).trimCharactersAtEnd("-0123456789");
  int sameLetter = 0;
  for (int m : open)
    if (noteName(m).trimCharactersAtEnd("-0123456789") == letter) ++sameLetter;
  if (sameLetter < 2) return letter;
  if (index == 0) return "low " + letter;
  if (index == open.size() - 1) return "high " + letter;
  return noteName(midi);
}

juce::String centsText(double cents) {
  return juce::String(juce::roundToInt(std::abs(cents))) + " cents " + (cents < 0 ? "flat" : "sharp");
}

juce::String todayIso() { return juce::Time::getCurrentTime().formatted("%Y-%m-%d"); }

std::optional<juce::Time> parseDate(const juce::String& raw) {
  auto s = raw.trim();
  if (s.isEmpty()) return std::nullopt;
  if (s.length() == 10) s << "T12:00:00";
  const auto t = juce::Time::fromISO8601(s);
  if (t.toMilliseconds() == 0) return std::nullopt;
  return t;
}

juce::DynamicObject* obj() { return new juce::DynamicObject(); }

}  // namespace

SmartTuner::SmartTuner(std::function<bool()> tunerOpen, juce::File settingsFile)
    : mainTunerOpen(std::move(tunerOpen)), file(std::move(settingsFile)) {}

SmartTuner::~SmartTuner() {
  stopTimer();
  if (loaded) flush(false);
}

juce::File SmartTuner::defaultFile() { return t3k::appdata::root().getChildFile("smart-tuner.json"); }

void SmartTuner::start() {
  if (!loaded) load();
  startTimer(enabled.load() ? kTickMs : kIdleTickMs);
}

// ---------------------------------------------------------------------------
// Analysis
// ---------------------------------------------------------------------------

void SmartTuner::timerCallback() {
  const double now = juce::Time::getMillisecondCounterHiRes();
  const bool tunerOpen = mainTunerOpen && mainTunerOpen();
  if (tunerOpen || !enabled.load()) {
    tunerWasOpen = tunerWasOpen || tunerOpen;
    lastTickMs = 0;  // paused time is not played time
    if (now - lastFlushMs >= kFlushEveryMs) {
      lastFlushMs = now;
      flush(false);
    }
    const int want = enabled.load() ? kTickMs : kIdleTickMs;
    if (getTimerInterval() != want) startTimer(want);
    return;
  }
  if (tunerWasOpen) {
    // Back from the tuner screen: the guitar was just tuned.
    tunerWasOpen = false;
    drift.reset();
    lastSignature.clear();
    ++pendingTuneUps;
  }
  if (getTimerInterval() != kTickMs) startTimer(kTickMs);
  const juce::var r = detector.getReading();
  step(r.getProperty("frequency", 0.0), r.getProperty("confidence", 0.0), r.getProperty("level", -120.0), now);
}

void SmartTuner::step(double frequency, double confidence, double levelDb, double nowMs) {
  if (!loaded) load();
  const double dt = lastTickMs > 0 ? juce::jlimit(0.0, 1000.0, nowMs - lastTickMs) : 0.0;
  lastTickMs = nowMs;
  if (levelDb > kPlayingLevelDb) pendingSeconds += dt / 1000.0;

  drift.addReading(frequency, confidence, nowMs);
  const auto snap = drift.snapshot(nowMs);
  const auto signature = driftSignature(snap);
  if (signature.isNotEmpty() && nowMs - lastAlertMs >= 60'000.0 &&
      (signature != lastSignature || nowMs - lastAlertMs >= kAlertCooldownMs)) {
    raiseAlert("drift", driftMessage(snap), nowMs);
    lastSignature = signature;
    ++pendingAlerts;
    if ((fileSeconds + pendingSeconds) / 3600.0 >= kBreakInHours) ++pendingSettledAlerts;
  }

  if (nowMs - lastFlushMs >= kFlushEveryMs) {
    lastFlushMs = nowMs;
    flush(false);
    checkStrings(nowMs);
  }
}

juce::String SmartTuner::driftSignature(const TuningDrift::Snapshot& snap) const {
  juce::String sig;
  for (const auto& s : snap.strings)
    if (s.outOfTune) sig << s.index << (s.cents < 0 ? "-" : "+") << " ";
  if (snap.overallOut && snap.overallCents) sig << "all" << (*snap.overallCents < 0 ? "-" : "+");
  return sig.trim();
}

juce::String SmartTuner::driftMessage(const TuningDrift::Snapshot& snap) const {
  const auto& open = drift.settings().openStrings;
  juce::StringArray out;
  const TuningDrift::StringDrift* only = nullptr;
  for (const auto& s : snap.strings)
    if (s.outOfTune) {
      out.add(stringLabel(open, static_cast<size_t>(s.index)));
      only = &s;
    }
  if (out.size() == 1 && only != nullptr)
    return out[0] + " string " + centsText(only->cents) + ": time to retune";
  if (out.size() > 1) return juce::String(out.size()) + " strings out of tune (" + out.joinIntoString(", ") + ")";
  if (snap.overallCents) return "Guitar drifting " + centsText(*snap.overallCents) + ": time to retune";
  return "Guitar out of tune";
}

void SmartTuner::raiseAlert(const juce::String& kind, const juce::String& message, double nowMs) {
  auto* a = obj();
  a->setProperty("id", nextAlertId++);
  a->setProperty("kind", kind);
  a->setProperty("message", message);
  a->setProperty("time_ms", nowMs);
  a->setProperty("at", juce::Time::getCurrentTime().toISO8601(true));
  alerts.push_back(juce::var(a));
  while (alerts.size() > kMaxAlerts) alerts.pop_front();
  lastAlertMs = nowMs;
  juce::Logger::writeToLog("[SmartTuner] " + message);
}

void SmartTuner::checkStrings(double nowMs) {
  const auto advice = adviseStrings(wearInput(), limits);
  if (advice.status != "change_soon" && advice.status != "change_now") return;
  const auto today = todayIso();
  if (lastStringsNotice == today) return;
  lastStringsNotice = today;
  const auto hours = juce::String(juce::roundToInt((fileSeconds + pendingSeconds) / 3600.0));
  raiseAlert("strings",
             advice.status == "change_now" ? "Time for new strings (" + hours + " h played)"
                                           : "New strings soon (" + hours + " h played)",
             nowMs);
  lastAlertMs = -1.0e12;  // a string notice never holds back a drift alert
  flush(true);
}

juce::var SmartTuner::latestAlert() const {
  if (alerts.empty()) return {};
  const auto& last = alerts.back();
  auto* a = obj();
  a->setProperty("id", last["id"]);
  a->setProperty("kind", last["kind"]);
  a->setProperty("message", last["message"]);
  a->setProperty("age_ms", juce::Time::getMillisecondCounterHiRes() - static_cast<double>(last["time_ms"]));
  return juce::var(a);
}

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

juce::var SmartTuner::readFile() const {
  juce::var data;
  if (file.existsAsFile()) data = juce::JSON::parse(file.loadFileAsString());
  if (!data.isObject()) data = juce::var(obj());
  if (!data.getProperty("strings", {}).isObject()) data.getDynamicObject()->setProperty("strings", juce::var(obj()));
  return data;
}

void SmartTuner::writeFile(const juce::var& data) {
  file.getParentDirectory().createDirectory();
  file.replaceWithText(juce::JSON::toString(data, false));
}

void SmartTuner::load() {
  const auto d = readFile();
  enabled.store(static_cast<bool>(d.getProperty("enabled", true)));
  DriftSettings s;
  s.referenceHz = d.getProperty("reference_hz", 440.0);
  s.thresholdCents = d.getProperty("threshold_cents", 10.0);
  const auto tuning = d.getProperty("tuning", "standard");
  if (auto* arr = tuning.getArray()) {
    std::vector<int> notes;
    for (const auto& n : *arr) notes.push_back(parseNoteName(n.toString()));
    if (!notes.empty() && std::find(notes.begin(), notes.end(), -1) == notes.end()) {
      s.openStrings = notes;
      tuningName = "custom";
    }
  } else if (const auto preset = tuningPreset(tuning.toString()); !preset.empty()) {
    s.openStrings = preset;
    tuningName = tuning.toString();
  }
  const auto& cur = drift.settings();
  if (!loaded || cur.referenceHz != s.referenceHz || cur.thresholdCents != s.thresholdCents ||
      cur.openStrings != s.openStrings)
    drift.setSettings(s);

  limits.changeAfterHours = d.getProperty("change_after_hours", 100.0);
  limits.changeAfterDays = d.getProperty("change_after_days", 90.0);
  guitar = d.getProperty("guitar", "").toString();
  lastStringsNotice = d.getProperty("last_strings_notice", "").toString();

  const auto st = d["strings"];
  changedAt = st.getProperty("changed_at", "").toString();
  fileSeconds = st.getProperty("played_seconds", 0.0);
  fileAlerts = st.getProperty("drift_alerts", 0);
  fileSettledAlerts = st.getProperty("settled_alerts", 0);
  fileTuneUps = st.getProperty("tune_ups", 0);
  loaded = true;
}

void SmartTuner::flush(bool force) {
  const bool pending = pendingSeconds >= 1.0 || pendingAlerts != 0 || pendingSettledAlerts != 0 || pendingTuneUps != 0;
  if (!pending && !force) {
    load();  // pick up settings another instance (or the MCP bridge there) changed
    return;
  }
  auto d = readFile();
  auto* st = d["strings"].getDynamicObject();
  st->setProperty("played_seconds", static_cast<double>(st->getProperty("played_seconds")) + pendingSeconds);
  st->setProperty("drift_alerts", static_cast<int>(st->getProperty("drift_alerts")) + pendingAlerts);
  st->setProperty("settled_alerts", static_cast<int>(st->getProperty("settled_alerts")) + pendingSettledAlerts);
  st->setProperty("tune_ups", static_cast<int>(st->getProperty("tune_ups")) + pendingTuneUps);
  if (lastStringsNotice.isNotEmpty()) d.getDynamicObject()->setProperty("last_strings_notice", lastStringsNotice);
  pendingSeconds = 0;
  pendingAlerts = pendingSettledAlerts = pendingTuneUps = 0;
  writeFile(d);
  load();
}

WearInput SmartTuner::wearInput() const {
  WearInput in;
  in.playedHours = (fileSeconds + pendingSeconds) / 3600.0;
  in.settledAlerts = fileSettledAlerts + pendingSettledAlerts;
  if (const auto t = parseDate(changedAt)) {
    in.changeKnown = true;
    in.daysSinceChange = juce::jmax(0.0, (juce::Time::getCurrentTime() - *t).inDays());
  }
  return in;
}

// ---------------------------------------------------------------------------
// Bridge endpoints
// ---------------------------------------------------------------------------

namespace {

SmartTuner::Reply fail(int status, const juce::String& message) {
  auto* o = obj();
  o->setProperty("ok", false);
  o->setProperty("error", message);
  return {status, juce::var(o)};
}

}  // namespace

SmartTuner::Reply SmartTuner::handleRequest(const juce::String& method, const juce::String& path,
                                            const juce::var& body) {
  if (!loaded) load();
  const double now = juce::Time::getMillisecondCounterHiRes();
  if (method == "GET" && path == "/smart-tuner") return {200, status(now)};
  if (method == "POST" && path == "/smart-tuner") return configure(body);
  if (method == "POST" && path == "/smart-tuner/strings-changed") return stringsChanged(body);
  if (method == "POST" && path == "/smart-tuner/reset") {
    drift.reset();
    lastSignature.clear();
    ++pendingTuneUps;
    flush(true);
    return {200, status(now)};
  }
  return fail(404, "unknown endpoint " + method + " " + path);
}

juce::var SmartTuner::configVar() const {
  auto* c = obj();
  const auto& s = drift.settings();
  c->setProperty("enabled", enabled.load());
  c->setProperty("threshold_cents", s.thresholdCents);
  c->setProperty("reference_hz", s.referenceHz);
  c->setProperty("tuning_name", tuningName);
  juce::Array<juce::var> notes;
  for (int m : s.openStrings) notes.add(noteName(m));
  c->setProperty("tuning", notes);
  c->setProperty("guitar", guitar);
  c->setProperty("change_after_hours", limits.changeAfterHours);
  c->setProperty("change_after_days", limits.changeAfterDays);
  return juce::var(c);
}

juce::var SmartTuner::status(double nowMs) {
  const bool tunerOpen = mainTunerOpen && mainTunerOpen();
  auto* out = obj();
  out->setProperty("ok", true);
  out->setProperty("listening", enabled.load() && !tunerOpen);
  out->setProperty("paused_reason", !enabled.load() ? "disabled" : tunerOpen ? "tuner screen open" : "");
  out->setProperty("settings", configVar());

  const auto snap = drift.snapshot(nowMs);
  const auto& open = drift.settings().openStrings;
  auto* d = obj();
  d->setProperty("notes_analyzed", static_cast<int>(snap.notes));
  d->setProperty("overall_cents", snap.overallCents ? juce::var(std::round(*snap.overallCents * 10.0) / 10.0) : juce::var());
  d->setProperty("verdict", snap.anyOut()                                   ? "out_of_tune"
                            : snap.notes < TuningDrift::kMinNotesOverall ? "not_enough_notes"
                                                                          : "in_tune");
  juce::Array<juce::var> strings;
  for (const auto& s : snap.strings) {
    auto* so = obj();
    so->setProperty("string", static_cast<int>(open.size()) - s.index);  // 1 = thinnest
    so->setProperty("name", stringLabel(open, static_cast<size_t>(s.index)));
    so->setProperty("note", noteName(s.midi));
    so->setProperty("cents", s.samples > 0 ? juce::var(std::round(s.cents * 10.0) / 10.0) : juce::var());
    so->setProperty("samples", static_cast<int>(s.samples));
    so->setProperty("out_of_tune", s.outOfTune);
    strings.add(juce::var(so));
  }
  d->setProperty("strings", strings);
  d->setProperty("note", "Per-string values come from notes on each open string's pitch, which may also be "
                         "fretted elsewhere; finger pressure and intonation add a few cents.");
  out->setProperty("drift", juce::var(d));

  const auto in = wearInput();
  const auto advice = adviseStrings(in, limits);
  auto* w = obj();
  w->setProperty("changed_at", changedAt);
  w->setProperty("days_since_change", in.changeKnown ? juce::var(std::round(in.daysSinceChange * 10.0) / 10.0) : juce::var());
  w->setProperty("played_hours", std::round(in.playedHours * 100.0) / 100.0);
  w->setProperty("drift_alerts", fileAlerts + pendingAlerts);
  w->setProperty("tune_ups", fileTuneUps + pendingTuneUps);
  w->setProperty("status", advice.status);
  juce::Array<juce::var> reasons;
  for (const auto& r : advice.reasons) reasons.add(r);
  w->setProperty("reasons", reasons);
  w->setProperty("hours_left", advice.hoursLeft ? juce::var(std::round(*advice.hoursLeft)) : juce::var());
  w->setProperty("history", readFile().getProperty("history", juce::Array<juce::var>()));
  out->setProperty("strings", juce::var(w));

  juce::Array<juce::var> list;
  for (auto it = alerts.rbegin(); it != alerts.rend(); ++it) {
    auto* a = obj();
    a->setProperty("kind", (*it)["kind"]);
    a->setProperty("message", (*it)["message"]);
    a->setProperty("at", (*it)["at"]);
    list.add(juce::var(a));
  }
  out->setProperty("recent_alerts", list);
  return juce::var(out);
}

SmartTuner::Reply SmartTuner::configure(const juce::var& body) {
  if (!body.isObject()) return fail(400, "expected a JSON object");
  auto d = readFile();
  auto* o = d.getDynamicObject();
  juce::StringArray applied;

  if (body.hasProperty("enabled")) {
    o->setProperty("enabled", static_cast<bool>(body["enabled"]));
    applied.add("enabled");
  }
  if (body.hasProperty("threshold_cents")) {
    const double v = body["threshold_cents"];
    if (v < 3.0 || v > 50.0) return fail(400, "threshold_cents must be 3..50");
    o->setProperty("threshold_cents", v);
    applied.add("threshold_cents");
  }
  if (body.hasProperty("reference_hz")) {
    const double v = body["reference_hz"];
    if (v < 400.0 || v > 480.0) return fail(400, "reference_hz must be 400..480");
    o->setProperty("reference_hz", v);
    applied.add("reference_hz");
  }
  if (body.hasProperty("tuning")) {
    const auto t = body["tuning"];
    if (auto* arr = t.getArray()) {
      if (arr->size() < 4 || arr->size() > 9) return fail(400, "tuning needs 4..9 open-string notes, lowest first");
      juce::Array<juce::var> names;
      for (const auto& n : *arr) {
        const int midi = parseNoteName(n.toString());
        if (midi < 0) return fail(400, "bad note name " + n.toString().quoted() + " (use e.g. E2, F#3, Bb1)");
        names.add(noteName(midi));
      }
      o->setProperty("tuning", names);
    } else {
      if (tuningPreset(t.toString()).empty())
        return fail(400, "unknown tuning " + t.toString().quoted() +
                             "; use standard, eb, d, drop-d, drop-c, open-g, open-d, dadgad, 7-standard, "
                             "or a list of notes like [\"D2\",\"A2\",\"D3\",\"G3\",\"B3\",\"E4\"]");
      o->setProperty("tuning", t.toString().toLowerCase());
    }
    applied.add("tuning");
  }
  if (body.hasProperty("change_after_hours")) {
    const double v = body["change_after_hours"];
    if (v < 5.0 || v > 1000.0) return fail(400, "change_after_hours must be 5..1000");
    o->setProperty("change_after_hours", v);
    applied.add("change_after_hours");
  }
  if (body.hasProperty("change_after_days")) {
    const double v = body["change_after_days"];
    if (v < 7.0 || v > 730.0) return fail(400, "change_after_days must be 7..730");
    o->setProperty("change_after_days", v);
    applied.add("change_after_days");
  }
  if (body.hasProperty("guitar")) {
    o->setProperty("guitar", body["guitar"].toString().substring(0, 60));
    applied.add("guitar");
  }
  if (applied.isEmpty()) return fail(400, "nothing to change");

  writeFile(d);
  load();
  if (isTimerRunning()) startTimer(enabled.load() ? kTickMs : kIdleTickMs);
  auto r = status(juce::Time::getMillisecondCounterHiRes());
  juce::Array<juce::var> a;
  for (const auto& s : applied) a.add(s);
  r.getDynamicObject()->setProperty("applied", a);
  return {200, r};
}

SmartTuner::Reply SmartTuner::stringsChanged(const juce::var& body) {
  juce::Time when = juce::Time::getCurrentTime();
  const auto dateText = body.getProperty("date", "").toString();
  if (dateText.isNotEmpty()) {
    const auto t = parseDate(dateText);
    if (!t) return fail(400, "date must be ISO 8601, e.g. 2026-12-01");
    if (*t > juce::Time::getCurrentTime() + juce::RelativeTime::days(1)) return fail(400, "date is in the future");
    when = *t;
  }
  flush(true);
  auto d = readFile();
  auto* o = d.getDynamicObject();
  const auto old = d["strings"];

  // Keep a short log of past sets (how long they lasted).
  juce::Array<juce::var> history;
  if (auto* h = d.getProperty("history", {}).getArray()) history = *h;
  if (static_cast<double>(old.getProperty("played_seconds", 0.0)) > 0 || old.getProperty("changed_at", "").toString().isNotEmpty()) {
    auto* past = obj();
    past->setProperty("changed_at", old.getProperty("changed_at", ""));
    past->setProperty("replaced_at", when.toISO8601(true));
    past->setProperty("played_hours", std::round(static_cast<double>(old.getProperty("played_seconds", 0.0)) / 36.0) / 100.0);
    past->setProperty("drift_alerts", old.getProperty("drift_alerts", 0));
    history.add(juce::var(past));
    while (history.size() > 20) history.remove(0);
  }
  o->setProperty("history", history);

  auto* fresh = obj();
  fresh->setProperty("changed_at", when.toISO8601(true));
  fresh->setProperty("played_seconds", 0.0);
  fresh->setProperty("drift_alerts", 0);
  fresh->setProperty("settled_alerts", 0);
  fresh->setProperty("tune_ups", 0);
  if (body.hasProperty("note")) fresh->setProperty("note", body["note"].toString().substring(0, 200));
  o->setProperty("strings", juce::var(fresh));
  o->setProperty("last_strings_notice", "");
  lastStringsNotice.clear();
  writeFile(d);
  load();
  drift.reset();  // new strings, new tuning
  lastSignature.clear();
  return {200, status(juce::Time::getMillisecondCounterHiRes())};
}
