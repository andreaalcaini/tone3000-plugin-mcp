// The Assistant panel: a chat with Claude down the right side of the plugin,
// over the chain and faceplate (the header stays live, so the rig's undo,
// presets and tuner keep working while it is open). Opened and closed from
// the header's sparkle button; closing it keeps the conversation, New chat
// starts over. The conversation itself lives in AssistantSession, which
// PluginRoot owns for the editor's lifetime.
//
// Layout (design space): kWidth wide, the column's full height; a 56px head
// (title, agent status, New chat, close), the transcript, then the composer
// (Enter sends, Shift+Enter breaks the line; Send turns into Stop while
// Claude works). A notice that carries a command (install, sign in) copies
// it on click.
#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include "services/AssistantSession.h"
#include "widgets/IconButton.h"
#include "widgets/PillButton.h"

namespace t3k::ui {

class AssistantPanel : public juce::Component, private AssistantSession::Listener {
public:
  static constexpr int kWidth = 400;

  explicit AssistantPanel(AssistantSession& session);
  ~AssistantPanel() override;

  std::function<void()> onClose;
  void focusComposer();

  void paint(juce::Graphics& g) override;
  void resized() override;

private:
  class Transcript;

  void assistantChanged() override;
  void submit();
  void syncControls();

  AssistantSession& session_;
  std::unique_ptr<Transcript> transcript_;
  juce::Viewport viewport_;
  juce::TextEditor composer_;
  PillButton send_{"Send", PillButton::Style::filled};
  PillButton newChat_{"New chat", PillButton::Style::outline};
  IconButton close_{Icon::X, 28};
  juce::String status_;
};

}  // namespace t3k::ui
