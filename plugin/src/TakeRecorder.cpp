#include "TakeRecorder.h"

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_events/juce_events.h>

#include <algorithm>
#include <cmath>

namespace {

constexpr const char* kDiSuffix = " DI";

float peakDb(float peak) {
  return peak > 0.0f ? juce::Decibels::gainToDecibels(peak, -120.0f) : -120.0f;
}

double roundTo(double v, double step) { return std::round(v / step) * step; }

juce::var errorVar(const juce::String& message) {
  auto* obj = new juce::DynamicObject();
  obj->setProperty("ok", false);
  obj->setProperty("error", message);
  return juce::var(obj);
}

bool writeWav(const juce::File& file, const juce::AudioBuffer<float>& buffer, int firstChannel, int numChannels,
              double sampleRate) {
  file.deleteFile();
  std::unique_ptr<juce::OutputStream> stream = std::make_unique<juce::FileOutputStream>(file);
  if (static_cast<juce::FileOutputStream*>(stream.get())->failedToOpen()) return false;
  juce::WavAudioFormat wav;
  const auto options = juce::AudioFormatWriterOptions{}
                           .withSampleRate(sampleRate)
                           .withNumChannels(numChannels)
                           .withBitsPerSample(24);
  std::unique_ptr<juce::AudioFormatWriter> writer = wav.createWriterFor(stream, options);
  if (writer == nullptr) return false;
  const float* channels[2] = {buffer.getReadPointer(firstChannel),
                              buffer.getReadPointer(firstChannel + std::min(1, numChannels - 1))};
  return writer->writeFromFloatArrays(channels, numChannels, buffer.getNumSamples());
}

// Drop the silence before the first and after the last note (a take saved
// with "everything in the buffer" otherwise starts with minutes of nothing),
// keeping a short pre-roll and tail. Silence = every plane below -60 dBFS
// over a 10 ms window. A fully silent take is left alone (the caller
// refuses it).
void trimSilence(juce::AudioBuffer<float>& take, double sampleRate) {
  constexpr float kFloor = 1.0e-3f;
  const int window = std::max(1, static_cast<int>(sampleRate * 0.01));
  const int total = take.getNumSamples();
  auto loud = [&](int start) {
    const int n = std::min(window, total - start);
    for (int ch = 0; ch < take.getNumChannels(); ++ch)
      if (take.getMagnitude(ch, start, n) >= kFloor) return true;
    return false;
  };
  int first = -1, last = -1;
  for (int i = 0; i < total; i += window)
    if (loud(i)) {
      first = i;
      break;
    }
  if (first < 0) return;
  for (int i = ((total - 1) / window) * window; i >= 0; i -= window)
    if (loud(i)) {
      last = std::min(total, i + window);
      break;
    }
  const int start = std::max(0, first - static_cast<int>(sampleRate * 0.5));
  const int end = std::min(total, last + static_cast<int>(sampleRate * 1.5));
  if (start == 0 && end == total) return;
  juce::AudioBuffer<float> trimmed(take.getNumChannels(), end - start);
  for (int ch = 0; ch < take.getNumChannels(); ++ch) trimmed.copyFrom(ch, 0, take, ch, start, end - start);
  take = std::move(trimmed);
}

}  // namespace

TakeRecorder::Storage::Storage(int capacitySamples) : planes(3, capacitySamples), capacity(capacitySamples) {
  planes.clear();
}

TakeRecorder::TakeRecorder() = default;

TakeRecorder::~TakeRecorder() {
  alive->store(false);
  saver.removeAllJobs(false, 60'000);
}

void TakeRecorder::prepare(double sampleRate) {
  const juce::ScopedLock config(configLock);
  if (sampleRate <= 0.0 || sampleRate == rate.load()) return;
  rate.store(sampleRate);
  rebuild();
}

void TakeRecorder::setEnabled(bool shouldBeEnabled) {
  const juce::ScopedLock config(configLock);
  if (enabled.exchange(shouldBeEnabled) == shouldBeEnabled) return;
  rebuild();
}

void TakeRecorder::setLengthSeconds(double seconds) {
  const juce::ScopedLock config(configLock);
  seconds = juce::jlimit(kMinSeconds, kMaxSeconds, seconds);
  if (seconds == lengthSec.load()) return;
  lengthSec.store(seconds);
  rebuild();
}

void TakeRecorder::rebuild() {
  // Allocate outside the swap lock, so the audio thread only ever misses
  // the instant of the pointer swap itself.
  std::unique_ptr<Storage> fresh;
  if (enabled.load() && rate.load() > 0.0) {
    const double seconds = lengthSec.load() + kSlackSeconds;
    fresh = std::make_unique<Storage>(static_cast<int>(std::ceil(seconds * rate.load())));
  }
  {
    const juce::SpinLock::ScopedLockType swap(swapLock);
    std::swap(storage, fresh);
    written.store(0);
  }
  // `fresh` (the old buffer) is freed here, off the audio thread.
}

double TakeRecorder::bufferedSeconds() const {
  const double sr = rate.load();
  if (!enabled.load() || sr <= 0.0) return 0.0;
  return std::min(static_cast<double>(written.load()) / sr, lengthSec.load());
}

void TakeRecorder::writePlane(int plane, const float* data, int numSamples) noexcept {
  auto& planes = storage->planes;
  const int capacity = storage->capacity;
  const juce::int64 start = written.load(std::memory_order_relaxed);
  int done = 0;
  while (done < numSamples) {
    const int pos = static_cast<int>((start + done) % capacity);
    const int n = std::min(numSamples - done, capacity - pos);
    planes.copyFrom(plane, pos, data + done, n);
    done += n;
  }
}

void TakeRecorder::pushDry(const float* dry, int numSamples) noexcept {
  const juce::SpinLock::ScopedTryLockType swap(swapLock);
  if (!swap.isLocked() || storage == nullptr || numSamples <= 0) return;
  writePlane(0, dry, numSamples);
}

void TakeRecorder::pushWet(const float* wetL, const float* wetR, int numSamples) noexcept {
  const juce::SpinLock::ScopedTryLockType swap(swapLock);
  if (!swap.isLocked() || storage == nullptr || numSamples <= 0) return;
  writePlane(1, wetL, numSamples);
  writePlane(2, wetR, numSamples);
  written.store(written.load(std::memory_order_relaxed) + numSamples, std::memory_order_release);
}

juce::var TakeRecorder::save(const SaveRequest& request) {
  juce::AudioBuffer<float> take;
  double sr = 0.0;
  {
    const juce::ScopedLock config(configLock);
    if (!enabled.load())
      return errorVar("the take recorder is off: turn it on first (it only keeps what you play after that)");
    if (storage == nullptr) return errorVar("no audio yet: the audio device has not started");
    sr = rate.load();
    const int capacity = storage->capacity;
    const juce::int64 head = written.load(std::memory_order_acquire);
    const auto readable = std::min<juce::int64>(head, static_cast<juce::int64>(capacity - kSlackSeconds * sr));
    const auto wanted = static_cast<juce::int64>(juce::jlimit(1.0, kMaxSeconds, request.seconds) * sr);
    const int n = static_cast<int>(std::min(readable, wanted));
    if (n <= 0) return errorVar("nothing recorded yet");

    take.setSize(3, n, false, false, true);
    const juce::int64 first = head - n;
    int done = 0;
    while (done < n) {
      const int pos = static_cast<int>((first + done) % capacity);
      const int chunk = std::min(n - done, capacity - pos);
      for (int ch = 0; ch < 3; ++ch) take.copyFrom(ch, done, storage->planes, ch, pos, chunk);
      done += chunk;
    }
  }

  trimSilence(take, sr);
  const float dryPeak = take.getMagnitude(0, 0, take.getNumSamples());
  const float wetPeak = std::max(take.getMagnitude(1, 0, take.getNumSamples()),
                                 take.getMagnitude(2, 0, take.getNumSamples()));
  if (dryPeak < kSilencePeak && wetPeak < kSilencePeak)
    return errorVar("the last " + juce::String(take.getNumSamples() / sr, 1) +
                    " s are silent: nothing to save (is the input connected?)");

  const auto dir = takesDir();
  if (!dir.createDirectory()) return errorVar("cannot create the takes folder " + dir.getFullPathName());

  const auto now = juce::Time::getCurrentTime();
  juce::String base = now.formatted("%Y-%m-%d %H-%M-%S");
  const juce::String label = juce::File::createLegalFileName(request.name.trim()).substring(0, 60).trim();
  if (label.isNotEmpty()) base << " " << label;
  // Two saves in the same second (a double click): keep both.
  for (int i = 2; dir.getChildFile(base + ".wav").exists(); ++i)
    base = base.upToLastOccurrenceOf(" #", false, false) + " #" + juce::String(i);

  const auto wavFile = dir.getChildFile(base + ".wav");
  const auto diFile = dir.getChildFile(base + kDiSuffix + ".wav");
  const auto jsonFile = dir.getChildFile(base + ".json");
  if (!writeWav(wavFile, take, 1, 2, sr)) return errorVar("could not write " + wavFile.getFullPathName());
  const bool diOk = writeWav(diFile, take, 0, 1, sr);

  auto* meta = new juce::DynamicObject();
  if (auto* extra = request.metadata.getDynamicObject())
    for (const auto& prop : extra->getProperties()) meta->setProperty(prop.name, prop.value);
  meta->setProperty("id", base);
  meta->setProperty("name", label);
  meta->setProperty("created", now.toISO8601(true));
  meta->setProperty("seconds", roundTo(take.getNumSamples() / sr, 0.01));
  meta->setProperty("sample_rate", sr);
  meta->setProperty("peak_db", roundTo(peakDb(wetPeak), 0.1));
  meta->setProperty("di_peak_db", roundTo(peakDb(dryPeak), 0.1));
  meta->setProperty("wav", wavFile.getFileName());
  if (diOk) meta->setProperty("di_wav", diFile.getFileName());
  const juce::var metaVar(meta);
  jsonFile.replaceWithText(juce::JSON::toString(metaVar, false));

  auto* out = new juce::DynamicObject();
  out->setProperty("ok", true);
  out->setProperty("id", base);
  out->setProperty("folder", dir.getFullPathName());
  out->setProperty("wav", wavFile.getFullPathName());
  if (diOk) out->setProperty("di_wav", diFile.getFullPathName());
  out->setProperty("json", jsonFile.getFullPathName());
  out->setProperty("seconds", meta->getProperty("seconds"));
  out->setProperty("sample_rate", sr);
  out->setProperty("peak_db", meta->getProperty("peak_db"));
  out->setProperty("di_peak_db", meta->getProperty("di_peak_db"));
  return juce::var(out);
}

void TakeRecorder::saveAsync(SaveRequest request, std::function<void(juce::var)> done) {
  auto flag = alive;
  saver.addJob([this, flag, request = std::move(request), done = std::move(done)] {
    if (!flag->load()) return;
    juce::var result = save(request);
    juce::MessageManager::callAsync([flag, done, result] {
      if (flag->load() && done) done(result);
    });
  });
}

juce::File TakeRecorder::takesDir() {
  const auto overrideDir = juce::SystemStats::getEnvironmentVariable("T3K_TAKES_DIR", {});
  if (overrideDir.isNotEmpty() && juce::File::isAbsolutePath(overrideDir)) return juce::File(overrideDir);
  return juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
      .getChildFile("TONE3000")
      .getChildFile("Takes");
}

juce::var TakeRecorder::listTakes(int limit) {
  const auto dir = takesDir();
  juce::Array<juce::File> wavs = dir.findChildFiles(juce::File::findFiles, false, "*.wav");
  wavs.removeIf([](const juce::File& f) { return f.getFileNameWithoutExtension().endsWith(kDiSuffix); });
  std::sort(wavs.begin(), wavs.end(), [](const juce::File& a, const juce::File& b) {
    return a.getLastModificationTime() > b.getLastModificationTime();
  });

  juce::Array<juce::var> list;
  for (const auto& wav : wavs) {
    if (list.size() >= limit) break;
    const auto id = wav.getFileNameWithoutExtension();
    auto* item = new juce::DynamicObject();
    item->setProperty("id", id);
    item->setProperty("wav", wav.getFullPathName());
    const auto di = dir.getChildFile(id + kDiSuffix + ".wav");
    if (di.existsAsFile()) item->setProperty("di_wav", di.getFullPathName());
    const auto json = dir.getChildFile(id + ".json");
    if (json.existsAsFile()) {
      item->setProperty("json", json.getFullPathName());
      const juce::var meta = juce::JSON::parse(json);
      if (meta.isObject()) item->setProperty("meta", meta);
    }
    item->setProperty("bytes", wav.getSize());
    item->setProperty("modified", wav.getLastModificationTime().toISO8601(true));
    list.add(juce::var(item));
  }
  return list;
}

juce::var TakeRecorder::statusVar() const {
  auto* obj = new juce::DynamicObject();
  obj->setProperty("enabled", isEnabled());
  obj->setProperty("length_seconds", lengthSeconds());
  obj->setProperty("buffered_seconds", roundTo(bufferedSeconds(), 0.1));
  obj->setProperty("sample_rate", sampleRate());
  obj->setProperty("folder", takesDir().getFullPathName());
  return juce::var(obj);
}
