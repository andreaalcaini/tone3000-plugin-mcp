#include "AssistantPanel.h"

#include "core/Fonts.h"
#include "core/Paint.h"
#include "core/Theme.h"

namespace t3k::ui {

namespace {
constexpr int kPad = 16;
constexpr int kHeadHeight = 56;
constexpr int kComposerHeight = 76;
constexpr int kGap = 12;          // between entries
constexpr float kBodyPx = 13.0f;  // chat text
constexpr float kSmallPx = 12.0f;
const juce::Colour kErrorText{0xffff8a80};

// Claude writes a little Markdown even when asked not to: drop the emphasis
// markers and turn list dashes into bullets rather than show raw syntax.
juce::String tidyMarkdown(const juce::String& text) {
  juce::StringArray lines;
  lines.addLines(text);
  for (auto& line : lines) {
    auto trimmed = line.trimStart();
    const int indent = line.length() - trimmed.length();
    if (trimmed.startsWith("- ") || trimmed.startsWith("* ")) line = juce::String::repeatedString(" ", indent) + juce::String::fromUTF8("\xe2\x80\xa2 ") + trimmed.substring(2);
    while (line.startsWith("#")) line = line.substring(1);
    line = line.replace("**", "").replace("__", "").replace("`", "");
  }
  return lines.joinIntoString("\n").trimEnd();
}

juce::TextLayout layoutText(const juce::String& text, const juce::Font& font, juce::Colour colour, float width,
                            juce::Justification just = juce::Justification::topLeft) {
  juce::AttributedString s;
  s.setWordWrap(juce::AttributedString::byWord);
  s.setJustification(just);
  s.setLineSpacing(3.0f);
  s.append(text, font, colour);
  juce::TextLayout layout;
  layout.createLayout(s, juce::jmax(10.0f, width));
  return layout;
}

}  // namespace

// The conversation, laid out top to bottom for the viewport's width. Chat
// text sits in read-only TextEditors, so it can be selected and copied
// (Ctrl+C, right-click Copy); each reply also has a Copy link under it.
class AssistantPanel::Transcript : public juce::Component {
public:
  explicit Transcript(AssistantSession& session) : session_(session) {
    setInterceptsMouseClicks(true, true);
  }

  // Lays out for `width`; returns the height it needs. Call place() next.
  int relayout(int width) {
    items_.clear();
    const float w = static_cast<float>(width - 2 * kPad);
    float y = static_cast<float>(kPad);
    const auto body = Fonts::sans(kBodyPx);
    const auto small = Fonts::sans(kSmallPx);

    const auto& entries = session_.entries();
    if (editors_.size() > entries.size()) editors_.resize(entries.size());
    while (editors_.size() < entries.size()) editors_.push_back(nullptr);

    if (entries.empty()) {
      Item it;
      it.layout = layoutText(juce::String::fromUTF8(
          "Ask Claude to build a sound and it loads it here.\n\n"
          "\xe2\x80\x9c" "A Plexi crunch with a 4x12 Greenback cab, a bit less gain\xe2\x80\x9d\n"
          "\xe2\x80\x9c" "Something like early Mayer clean, then save it as a preset\xe2\x80\x9d\n\n"
          "Runs Claude Code on this computer with your own Claude account. It can search TONE3000 and change "
          "this rig, and nothing else."),
          body, theme::kMuted, w);
      it.box = {static_cast<float>(kPad), y, w, it.layout.getHeight()};
      y += it.layout.getHeight();
      items_.push_back(std::move(it));
    }

    for (size_t i = 0; i < entries.size(); ++i) {
      const auto& e = entries[i];
      Item it;
      it.entry = static_cast<int>(i);
      switch (e.kind) {
        case AssistantSession::Entry::Kind::user: {
          const float maxW = w * 0.82f - 24.0f;
          const auto measure = layoutText(e.text, body, theme::kWhite, maxW);
          const float textW = juce::jmin(maxW, measure.getWidth() + 4.0f);
          auto& ed = editorFor(i, e.text, theme::kWhite);
          const int textH = textHeight(ed, juce::roundToInt(textW));
          const float bw = textW + 24.0f, bh = static_cast<float>(textH) + 16.0f;
          it.bubble = {static_cast<float>(kPad) + w - bw, y, bw, bh};
          it.box = it.bubble.reduced(12.0f, 8.0f);
          it.editor = &ed;
          y += bh;
          break;
        }
        case AssistantSession::Entry::Kind::assistant: {
          const auto text = tidyMarkdown(e.text);
          auto& ed = editorFor(i, text, theme::kWhite);
          const int textH = textHeight(ed, juce::roundToInt(w));
          it.box = {static_cast<float>(kPad), y, w, static_cast<float>(textH)};
          it.editor = &ed;
          y += static_cast<float>(textH) + 4.0f;
          it.hint = layoutText(copied_ == it.entry ? "Copied" : "Copy", small, theme::kSubtle, 80.0f);
          it.copyBox = {static_cast<float>(kPad), y, it.hint.getWidth() + 2.0f, it.hint.getHeight()};
          y += it.hint.getHeight();
          break;
        }
        case AssistantSession::Entry::Kind::tool: {
          const bool done = e.status == "completed";
          const bool failed = e.status == "failed" || e.status == "cancelled";
          const juce::String mark = juce::String::fromUTF8(done ? "\xe2\x9c\x93" : failed ? "\xe2\x9c\x95" : "\xe2\x80\xa6");
          it.layout = layoutText(mark + "  " + e.text, small, failed ? kErrorText : theme::kGray, w);
          it.box = {static_cast<float>(kPad), y, w, it.layout.getHeight()};
          y += it.layout.getHeight();
          break;
        }
        case AssistantSession::Entry::Kind::notice: {
          it.layout = layoutText(e.text, small, e.error ? kErrorText : theme::kMuted, w);
          it.box = {static_cast<float>(kPad), y, w, it.layout.getHeight()};
          y += it.layout.getHeight();
          if (e.command.isNotEmpty()) {
            y += 6.0f;
            it.command = layoutText(e.command, Fonts::mono(11.0f), theme::kWhite, w - 20.0f);
            it.commandBox = {static_cast<float>(kPad), y, w, it.command.getHeight() + 14.0f};
            y += it.commandBox.getHeight() + 2.0f;
            it.hint = layoutText(copied_ == it.entry ? "Copied." : "Click to copy.", small, theme::kSubtle, w);
            it.hintBox = {static_cast<float>(kPad), y, w, it.hint.getHeight()};
            y += it.hint.getHeight();
          }
          break;
        }
      }
      if (e.kind != AssistantSession::Entry::Kind::user && e.kind != AssistantSession::Entry::Kind::assistant)
        editors_[i] = nullptr;
      // Tool rows sit close together.
      const bool nextIsTool = i + 1 < entries.size() && entries[i + 1].kind == AssistantSession::Entry::Kind::tool;
      y += (e.kind == AssistantSession::Entry::Kind::tool && nextIsTool) ? 4.0f : static_cast<float>(kGap);
      items_.push_back(std::move(it));
    }

    if (session_.state() == AssistantSession::State::working || session_.state() == AssistantSession::State::starting) {
      Item it;
      it.layout = layoutText(juce::String::fromUTF8(session_.state() == AssistantSession::State::starting
                                                        ? "Starting Claude Code\xe2\x80\xa6"
                                                        : "Claude is working\xe2\x80\xa6"),
                             small, theme::kSubtle, w);
      it.box = {static_cast<float>(kPad), y, w, it.layout.getHeight()};
      y += it.layout.getHeight() + kGap;
      items_.push_back(std::move(it));
    }
    return juce::roundToInt(y) + kPad;
  }

  // Pushes the conversation down by `y`, so a short one sits at the bottom,
  // and puts the text editors in place.
  void setOffset(float y) {
    offset_ = y;
    for (auto& it : items_)
      if (it.editor != nullptr) it.editor->setBounds(it.box.translated(0.0f, offset_).toNearestInt());
  }

  void paint(juce::Graphics& g) override {
    g.addTransform(juce::AffineTransform::translation(0.0f, offset_));
    for (const auto& it : items_) {
      if (!it.bubble.isEmpty()) paint::fill(g, it.bubble, 12.0f, theme::kSurfaceRaised);
      if (it.editor == nullptr) it.layout.draw(g, it.box);
      if (!it.copyBox.isEmpty()) it.hint.draw(g, it.copyBox);
      if (!it.commandBox.isEmpty()) {
        paint::fill(g, it.commandBox, 6.0f, theme::kBlack);
        g.setColour(theme::kBorder);
        g.drawRoundedRectangle(it.commandBox.reduced(0.5f), 6.0f, 1.0f);
        it.command.draw(g, it.commandBox.reduced(10.0f, 7.0f));
        it.hint.draw(g, it.hintBox);
      }
    }
  }

  void mouseMove(const juce::MouseEvent& e) override {
    setMouseCursor(clickableAt(e.position) >= 0 ? juce::MouseCursor::PointingHandCursor
                                                : juce::MouseCursor::NormalCursor);
  }

  void mouseUp(const juce::MouseEvent& e) override {
    const int index = clickableAt(e.position);
    if (index < 0 || e.mouseWasDraggedSinceMouseDown()) return;
    const auto& entry = session_.entries()[static_cast<size_t>(index)];
    juce::SystemClipboard::copyTextToClipboard(entry.kind == AssistantSession::Entry::Kind::assistant
                                                   ? tidyMarkdown(entry.text)
                                                   : entry.command);
    copied_ = index;
    if (onRelayout) onRelayout();
  }

  std::function<void()> onRelayout;

private:
  struct Item {
    int entry = -1;
    juce::TextLayout layout;
    juce::Rectangle<float> box, bubble;
    juce::TextEditor* editor = nullptr;
    juce::TextLayout command, hint;
    juce::Rectangle<float> commandBox, hintBox, copyBox;
  };

  // The read-only editor showing entry `i`, made on first use.
  juce::TextEditor& editorFor(size_t i, const juce::String& text, juce::Colour colour) {
    auto& ed = editors_[i];
    if (ed == nullptr) {
      ed = std::make_unique<juce::TextEditor>();
      ed->setMultiLine(true, true);
      ed->setReadOnly(true);
      ed->setCaretVisible(false);
      ed->setScrollbarsShown(false);
      ed->setPopupMenuEnabled(true);
      ed->setBorder({});
      ed->setIndents(0, 0);
      ed->setLineSpacing(1.2f);
      ed->setFont(Fonts::sans(kBodyPx));
      ed->setColour(juce::TextEditor::backgroundColourId, juce::Colours::transparentBlack);
      ed->setColour(juce::TextEditor::outlineColourId, juce::Colours::transparentBlack);
      ed->setColour(juce::TextEditor::focusedOutlineColourId, juce::Colours::transparentBlack);
      ed->setColour(juce::TextEditor::shadowColourId, juce::Colours::transparentBlack);
      ed->setColour(juce::TextEditor::textColourId, colour);
      ed->setColour(juce::TextEditor::highlightColourId, theme::kHighlight);
      ed->setColour(juce::TextEditor::highlightedTextColourId, theme::kWhite);
      ed->setTitle("Message");
      addAndMakeVisible(*ed);
    }
    if (ed->getText() != text) ed->setText(text, false);
    return *ed;
  }

  static int textHeight(juce::TextEditor& ed, int width) {
    ed.setSize(juce::jmax(10, width), 4000);
    return juce::jmax(1, ed.getTextHeight()) + 2;
  }

  int clickableAt(juce::Point<float> p) const {
    p.y -= offset_;
    for (const auto& it : items_)
      if ((!it.commandBox.isEmpty() && it.commandBox.contains(p)) || (!it.copyBox.isEmpty() && it.copyBox.contains(p)))
        return it.entry;
    return -1;
  }

  AssistantSession& session_;
  std::vector<Item> items_;
  std::vector<std::unique_ptr<juce::TextEditor>> editors_;
  int copied_ = -1;
  float offset_ = 0;
};

AssistantPanel::AssistantPanel(AssistantSession& session)
    : session_(session), transcript_(std::make_unique<Transcript>(session)) {
  setOpaque(true);
  setTitle("Assistant");
  setFocusContainerType(FocusContainerType::focusContainer);

  viewport_.setViewedComponent(transcript_.get(), false);
  viewport_.setScrollBarsShown(true, false);
  viewport_.setScrollBarThickness(6);
  viewport_.getVerticalScrollBar().setColour(juce::ScrollBar::thumbColourId, theme::kHighlight);
  addAndMakeVisible(viewport_);
  transcript_->onRelayout = [this] { resized(); };

  composer_.setMultiLine(true, true);
  composer_.setReturnKeyStartsNewLine(false);
  composer_.setScrollbarsShown(true);
  composer_.setFont(Fonts::sans(kBodyPx));
  composer_.setIndents(10, 9);
  composer_.setTextToShowWhenEmpty(juce::String::fromUTF8("Describe the sound you want\xe2\x80\xa6"), theme::kSubtle);
  composer_.setColour(juce::TextEditor::backgroundColourId, theme::kSurfaceRaised);
  composer_.setColour(juce::TextEditor::textColourId, theme::kWhite);
  composer_.setColour(juce::TextEditor::outlineColourId, theme::kBorder);
  composer_.setColour(juce::TextEditor::focusedOutlineColourId, theme::kGray);
  composer_.setColour(juce::TextEditor::highlightColourId, theme::kHighlight);
  composer_.setColour(juce::CaretComponent::caretColourId, theme::kWhite);
  composer_.setTitle("Message to Claude");
  composer_.onReturnKey = [this] {
    if (juce::ModifierKeys::currentModifiers.isShiftDown()) composer_.insertTextAtCaret("\n");
    else submit();
  };
  composer_.onTextChange = [this] { syncControls(); };
  addAndMakeVisible(composer_);

  send_.setMetrics({14, 6, 13, 6});
  send_.onClick = [this] {
    if (session_.state() == AssistantSession::State::working || session_.state() == AssistantSession::State::starting)
      session_.cancel();
    else submit();
  };
  addAndMakeVisible(send_);

  newChat_.setMetrics({12, 5, 12, 6});
  newChat_.setHelpText("New chat: Forget this conversation and stop Claude Code; the next message starts over.");
  newChat_.onClick = [this] { session_.newChat(); };
  addAndMakeVisible(newChat_);

  close_.setHelpText("Close: Hide the Assistant. The conversation stays until you start a new chat.");
  close_.onClick = [this] {
    if (onClose) onClose();
  };
  addAndMakeVisible(close_);

  session_.addListener(this);
  assistantChanged();
}

AssistantPanel::~AssistantPanel() { session_.removeListener(this); }

void AssistantPanel::focusComposer() { composer_.grabKeyboardFocus(); }

void AssistantPanel::submit() {
  const auto text = composer_.getText().trim();
  if (text.isEmpty()) return;
  composer_.clear();
  session_.send(text);
}

void AssistantPanel::syncControls() {
  using S = AssistantSession::State;
  const auto state = session_.state();
  const bool busy = state == S::working || state == S::starting;
  send_.setLabel(busy ? "Stop" : "Send");
  send_.setEnabled(busy || composer_.getText().trim().isNotEmpty());
  newChat_.setEnabled(!session_.entries().empty() || state != S::idle);
  switch (state) {
    case S::idle: status_ = juce::String::fromUTF8("Claude Code \xc2\xb7 not started"); break;
    case S::starting: status_ = juce::String::fromUTF8("Starting\xe2\x80\xa6"); break;
    case S::ready: status_ = session_.agentLabel() + juce::String::fromUTF8(" \xc2\xb7 ready"); break;
    case S::working: status_ = session_.agentLabel() + juce::String::fromUTF8(" \xc2\xb7 working"); break;
    case S::failed: status_ = "Not connected"; break;
  }
  repaint(0, 0, getWidth(), kHeadHeight);
}

void AssistantPanel::assistantChanged() {
  syncControls();
  // Follow the conversation while the reader is at (or near) its end.
  const bool atEnd = viewport_.getViewPositionY() + viewport_.getViewHeight() >= transcript_->getHeight() - 40;
  resized();
  if (atEnd) viewport_.setViewPosition(0, juce::jmax(0, transcript_->getHeight() - viewport_.getViewHeight()));
  transcript_->repaint();
}

void AssistantPanel::paint(juce::Graphics& g) {
  g.fillAll(theme::kPanelBg);
  paint::hairlineH(g, 0, static_cast<float>(getWidth()), static_cast<float>(kHeadHeight - 1), theme::kBorder);
  g.setColour(theme::kBorder);
  g.fillRect(0, 0, 1, getHeight());

  g.setColour(theme::kWhite);
  g.setFont(Fonts::sans(15.0f, true));
  g.drawText("Assistant", kPad, 10, 200, 20, juce::Justification::centredLeft);
  g.setColour(theme::kGray);
  g.setFont(Fonts::sans(kSmallPx));
  const int textRight = newChat_.getX() - 8;
  g.drawText(status_, kPad, 30, juce::jmax(40, textRight - kPad), 16, juce::Justification::centredLeft, true);
}

void AssistantPanel::resized() {
  auto area = getLocalBounds();
  auto head = area.removeFromTop(kHeadHeight).withTrimmedRight(kPad - 6);
  close_.setBounds(head.getRight() - close_.getWidth(), (kHeadHeight - close_.getHeight()) / 2, close_.getWidth(),
                   close_.getHeight());
  newChat_.fitToContent();
  newChat_.setTopLeftPosition(close_.getX() - 8 - newChat_.getWidth(), (kHeadHeight - newChat_.getHeight()) / 2);

  auto bottom = area.removeFromBottom(kComposerHeight + kPad).reduced(kPad, 0).withTrimmedBottom(kPad);
  send_.fitToContent();
  send_.setTopLeftPosition(bottom.getRight() - send_.getWidth(), bottom.getBottom() - send_.getHeight());
  composer_.setBounds(bottom.withTrimmedRight(send_.getWidth() + 8));

  viewport_.setBounds(area.withTrimmedLeft(1));
  // Leave room for the scrollbar, so text never runs under it.
  const int width = viewport_.getWidth() - viewport_.getScrollBarThickness();
  const int h = transcript_->relayout(width);
  // With little in it, the conversation sits at the bottom, by the composer.
  transcript_->setSize(width, juce::jmax(h, viewport_.getHeight()));
  transcript_->setOffset(static_cast<float>(juce::jmax(0, viewport_.getHeight() - h)));
  transcript_->repaint();
  syncControls();
}

}  // namespace t3k::ui
