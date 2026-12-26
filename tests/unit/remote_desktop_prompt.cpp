#include "check.h"
#include "scene/quit_confirm.h"
// clang-format off
#include "wlr.h"
// clang-format on

#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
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
      "Allow '"
      + expectedApp
      + "' to use the keyboard and pointer on the entire desktop?\n"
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
      "Share HEADLESS-1 with '"
      + expectedApp
      + "'?\n"
        "Remembered keyboard and pointer control covers the entire desktop.\n"
  ));
}

UMBRIEL_TEST(smallAndAbsentUsableAreasRejectRemoteDesktopPrompt) {
  const RemoteDesktopPrompt prompt{
      .application = "voxl",
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  CHECK(!layoutRemoteDesktopPrompt(prompt, 0, 0).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 480, 180).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 1280, 180).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 120, 720).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 1280, 720, 0.0).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 1280, 720, std::numeric_limits<double>::quiet_NaN()).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 1280, 720, std::numeric_limits<double>::infinity()).has_value());
  CHECK(!layoutRemoteDesktopPrompt(prompt, 1280, 720, std::numeric_limits<double>::max()).has_value());
}

UMBRIEL_TEST(normalOutputFitsAndLongMonitorListOverflowsSmallUsableArea) {
  const RemoteDesktopPrompt singleMonitor{
      .application = "voxl",
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  for (const double scale : {1.0, 1.5, 2.0}) {
    const auto layout = layoutRemoteDesktopPrompt(singleMonitor, 1280, 720, scale);
    CHECK(layout.has_value());
    if (!layout) {
      continue;
    }
    const auto rendered = renderTextBuffer(layout->params);
    CHECK(rendered.buffer != nullptr);
    CHECK_EQ(rendered.logicalWidth, layout->logicalWidth);
    CHECK_EQ(rendered.logicalHeight, layout->logicalHeight);
    CHECK(rendered.logicalWidth <= 1280 - 48);
    CHECK(rendered.logicalHeight <= 720 - 48);
    if (rendered.buffer != nullptr) {
      wlr_buffer_drop(rendered.buffer);
    }
  }

  // A very long monitor list must be rejected when its wrapped text overflows the usable height.
  RemoteDesktopPrompt manyMonitors = singleMonitor;
  manyMonitors.monitors.clear();
  for (int i = 0; i < 80; ++i) {
    manyMonitors.monitors.push_back(std::format("DISPLAYPORT-CONNECTOR-{:02d}", i));
  }
  CHECK(!layoutRemoteDesktopPrompt(manyMonitors, 640, 480, 1.0).has_value());
}

UMBRIEL_TEST(noFitOnFirstOutputFallsBackToSecondFittingOutputWithExactPrompt) {
  wlr_scene* scene = wlr_scene_create();
  CHECK(scene != nullptr);
  wlr_scene_tree* parent = wlr_scene_tree_create(&scene->tree);
  CHECK(parent != nullptr);

  auto* const smallOutput = reinterpret_cast<wlr_output*>(uintptr_t{0x1000});
  auto* const fittingOutput = reinterpret_cast<wlr_output*>(uintptr_t{0x2000});
  const RemoteDesktopPrompt prompt{
      .application = "voxl",
      .devices = 3,
      .monitors = {"HEADLESS-1", "DP-2"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  const std::array<RemoteDesktopCandidateOutput, 2> candidates{{
      {.output = smallOutput, .x = 0, .y = 0, .width = 480, .height = 180, .scale = 1.0, .enabled = true},
      {.output = fittingOutput, .x = 480, .y = 0, .width = 1280, .height = 720, .scale = 1.5, .enabled = true},
  }};

  ConfirmPanelScene panelScene;
  const RemoteDesktopRenderOutcome outcome = renderRemoteDesktopCandidates(prompt, candidates, panelScene, parent);
  CHECK_EQ(static_cast<int>(outcome.result), static_cast<int>(RenderResult::Shown));
  CHECK_EQ(outcome.hostOutput, fittingOutput);
  CHECK_EQ(outcome.area[0], 480);
  CHECK_EQ(outcome.area[1], 0);
  CHECK_EQ(outcome.area[2], 1280);
  CHECK_EQ(outcome.area[3], 720);
  CHECK_EQ(outcome.scale, 1.5);
  CHECK_EQ(outcome.panelAttempts, static_cast<size_t>(1));
  CHECK(panelScene.visible());
  CHECK(!wl_list_empty(&parent->children));
  CHECK(outcome.renderedCanRemember);

  // Verify the exact requester label, devices phrase, monitor list, and remember scope were rendered.
  CHECK_EQ(outcome.renderedText.heading, "Allow remote desktop control?");
  CHECK(outcome.renderedText.detail.starts_with(
      "Allow 'voxl' to use the keyboard and pointer on the entire desktop?\n"
      "Sharing HEADLESS-1, DP-2 only.\n"
  ));
  CHECK(outcome.renderedText.detail.contains("R remembers control only until you revoke it."));
  CHECK(outcome.renderedMarkup.contains("Allow remote desktop control?"));
  CHECK(
      outcome.renderedMarkup.contains("Allow &apos;voxl&apos; to use the keyboard and pointer on the entire desktop?")
  );
  CHECK(outcome.renderedMarkup.contains("Sharing HEADLESS-1, DP-2 only."));
  CHECK(outcome.renderedMarkup.contains("R remembers control only until you revoke it."));

  panelScene.clear();
  CHECK(!panelScene.visible());
  CHECK(wl_list_empty(&parent->children));
  wlr_scene_node_destroy(&scene->tree.node);
}

UMBRIEL_TEST(constructionFailureAfterTreeCreationFailsTerminallyWithoutRetryOrEmptyPrompt) {
  wlr_scene* scene = wlr_scene_create();
  CHECK(scene != nullptr);
  wlr_scene_tree* parent = wlr_scene_tree_create(&scene->tree);
  CHECK(parent != nullptr);

  auto* const firstOutput = reinterpret_cast<wlr_output*>(uintptr_t{0x3000});
  auto* const secondOutput = reinterpret_cast<wlr_output*>(uintptr_t{0x4000});
  const RemoteDesktopPrompt prompt{
      .application = "voxl",
      .devices = 3,
      .monitors = {"HEADLESS-1"},
      .persistMode = 2,
      .restoredInput = false,
      .canRemember = true,
  };
  const std::array<RemoteDesktopCandidateOutput, 2> candidates{{
      {.output = firstOutput, .x = 0, .y = 0, .width = 1280, .height = 720, .scale = 1.0, .enabled = true},
      {.output = secondOutput, .x = 1280, .y = 0, .width = 1920, .height = 1080, .scale = 1.0, .enabled = true},
  }};

  // Exercise all three partial construction failures after tree creation: border, rect, and buffer.
  for (const int failStage : {0, 1, 2}) {
    int treeCalls = 0;
    int borderCalls = 0;
    int rectCalls = 0;
    int bufferCalls = 0;
    ConfirmPanelOps ops{
        .renderText = {},
        .createTree =
            [&](wlr_scene_tree* p) {
              ++treeCalls;
              return wlr_scene_tree_create(p);
            },
        .createBorder = [&](wlr_scene_tree* t, const float inner[4], const float outer[4]) -> wlr_scene_border* {
          ++borderCalls;
          if (failStage == 0 && borderCalls == 1) {
            return nullptr;
          }
          return wlr_scene_border_create(t, inner, outer);
        },
        .createRect = [&](wlr_scene_tree* t, int w, int h, const float color[4]) -> wlr_scene_rect* {
          ++rectCalls;
          if (failStage == 1 && rectCalls == 1) {
            return nullptr;
          }
          return wlr_scene_rect_create(t, w, h, color);
        },
        .createBuffer = [&](wlr_scene_tree* t, wlr_buffer* buf) -> wlr_scene_buffer* {
          ++bufferCalls;
          if (failStage == 2 && bufferCalls == 1) {
            return nullptr;
          }
          return wlr_scene_buffer_create(t, buf);
        },
    };

    ConfirmPanelScene panelScene;
    const RemoteDesktopRenderOutcome outcome =
        renderRemoteDesktopCandidates(prompt, candidates, panelScene, parent, ops);
    CHECK_EQ(static_cast<int>(outcome.result), static_cast<int>(RenderResult::Failed));
    CHECK_EQ(outcome.hostOutput, static_cast<wlr_output*>(nullptr));
    CHECK_EQ(outcome.panelAttempts, static_cast<size_t>(1));
    CHECK_EQ(treeCalls, 1);
    CHECK(!panelScene.visible());
    CHECK(panelScene.tree == nullptr);
    CHECK(wl_list_empty(&parent->children));
    CHECK(outcome.renderedMarkup.empty());
    CHECK(outcome.renderedText.heading.empty());
    CHECK(outcome.renderedText.detail.empty());
    CHECK(!outcome.renderedCanRemember);
    CHECK_EQ(prompt.application, "voxl");
    CHECK_EQ(prompt.monitors.size(), static_cast<size_t>(1));
    CHECK_EQ(prompt.monitors[0], "HEADLESS-1");
  }

  // All-NoFit across candidates preserves the NoFit terminal outcome without creating scene nodes.
  const std::array<RemoteDesktopCandidateOutput, 2> tooSmall{{
      {.output = firstOutput, .x = 0, .y = 0, .width = 480, .height = 180, .scale = 1.0, .enabled = true},
      {.output = secondOutput, .x = 480, .y = 0, .width = 320, .height = 200, .scale = 1.0, .enabled = true},
  }};
  ConfirmPanelScene noFitScene;
  const RemoteDesktopRenderOutcome noFitOutcome = renderRemoteDesktopCandidates(prompt, tooSmall, noFitScene, parent);
  CHECK_EQ(static_cast<int>(noFitOutcome.result), static_cast<int>(RenderResult::NoFit));
  CHECK_EQ(noFitOutcome.hostOutput, static_cast<wlr_output*>(nullptr));
  CHECK_EQ(noFitOutcome.panelAttempts, static_cast<size_t>(0));
  CHECK(!noFitScene.visible());
  CHECK(wl_list_empty(&parent->children));

  wlr_scene_node_destroy(&scene->tree.node);
}

int main() { return RUN_TESTS(); }
