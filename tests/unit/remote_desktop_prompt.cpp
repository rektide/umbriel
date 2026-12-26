#include "scene/quit_confirm.h"

#include "check.h"

#include <string>

using namespace umbriel;

UMBRIEL_TEST(freshCombinedPromptKeepsRequesterAndMonitorSeparate) {
  const RemoteDesktopPrompt prompt{
      .application = "voxl",
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  const RemoteDesktopPromptText text = formatRemoteDesktopPrompt(prompt);
  CHECK_EQ(text.heading, "Allow remote desktop control?");
  CHECK(text.detail.starts_with(
      "Allow 'voxl' to use the keyboard and pointer on the entire desktop?\n"
      "Sharing HEADLESS-1 only.\n"
  ));
  CHECK(!text.detail.contains("Allow 'Sharing HEADLESS-1 only.'"));
  CHECK(text.detail.contains("R remembers control only until you revoke it."));
  CHECK(text.detail.contains("Ctrl+Alt+Esc stops control."));
}

UMBRIEL_TEST(emptyApplicationUsesUnidentifiedFallbackAcrossFreshAndRestored) {
  const RemoteDesktopPrompt freshInputOnly{
      .application = "",
      .devices = 1,
      .monitors = {},
      .persistMode = 0,
      .restoredInput = false,
      .canRemember = false,
  };
  const RemoteDesktopPromptText freshText = formatRemoteDesktopPrompt(freshInputOnly);
  CHECK_EQ(freshText.heading, "Allow remote desktop control?");
  CHECK(freshText.detail.starts_with(
      "Allow 'unidentified application' to use the keyboard on the entire desktop?\n"
      "No screen is shared.\n"
  ));
  CHECK(freshText.detail.contains("Enter allows this session."));
  CHECK(!freshText.detail.contains("R remembers"));

  const RemoteDesktopPrompt freshCombined{
      .application = "",
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 1,
      .restoredInput = false,
      .canRemember = true,
  };
  const RemoteDesktopPromptText freshCombinedText = formatRemoteDesktopPrompt(freshCombined);
  CHECK(freshCombinedText.detail.starts_with(
      "Allow 'unidentified application' to use the keyboard and pointer on the entire desktop?\n"
      "Sharing HEADLESS-1 only.\n"
  ));
  CHECK(freshCombinedText.detail.contains("R remembers control only while the application runs."));

  const RemoteDesktopPrompt restoredCombined{
      .application = "",
      .devices = 2,
      .monitors = {"DP-1", "HDMI-A-1"},
      .persistMode = 2,
      .restoredInput = true,
      .canRemember = false,
  };
  const RemoteDesktopPromptText restoredText = formatRemoteDesktopPrompt(restoredCombined);
  CHECK_EQ(restoredText.heading, "Allow screen sharing?");
  CHECK(restoredText.detail.starts_with(
      "Share DP-1, HDMI-A-1 with 'unidentified application'?\n"
      "Remembered pointer control covers the entire desktop.\n"
  ));
  CHECK(restoredText.detail.contains("Enter approves this screen share and renews remembered control."));
}

UMBRIEL_TEST(longAndControlCharacterLabelsAreSanitizedAndTruncated) {
  std::string raw = "app\tname\n";
  raw += std::string(80, 'x');
  const RemoteDesktopPrompt freshPrompt{
      .application = raw,
      .devices = 3,
      .monitors = {"DP-1\nfake", "HDMI-A-1"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  const std::string expectedApp = "app?name?" + std::string(55, 'x') + "...";
  const RemoteDesktopPromptText freshText = formatRemoteDesktopPrompt(freshPrompt);
  CHECK(freshText.detail.starts_with(
      "Allow '" + expectedApp + "' to use the keyboard and pointer on the entire desktop?\n"
      "Sharing DP-1?fake, HDMI-A-1 only.\n"
  ));

  const RemoteDesktopPrompt restoredPrompt{
      .application = raw,
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 2,
      .restoredInput = true,
      .canRemember = false,
  };
  const RemoteDesktopPromptText restoredText = formatRemoteDesktopPrompt(restoredPrompt);
  CHECK_EQ(restoredText.heading, "Allow screen sharing?");
  CHECK(restoredText.detail.starts_with(
      "Share HEADLESS-1 with '" + expectedApp + "'?\n"
      "Remembered keyboard and pointer control covers the entire desktop.\n"
  ));
}

int main() { return RUN_TESTS(); }
