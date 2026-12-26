#include "scene/quit_confirm.h"

#include "config/config.h"
#include "input/eis.h"
#include "input/global_shortcuts_controller.h"
#include "input/input_capture.h"
#include "output/output.h"
#include "scene/border_rect.h"
#include "scene/color.h"
#include "scene/text_buffer.h"
#include "server/remote_desktop.h"
#include "server/server.h"
#include "wlr.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <string>
#include <string_view>

namespace {

  constexpr int kPadding = 22;
  constexpr int kBorderWidth = 2;
  constexpr int kDefaultMaxWidth = 800;
  constexpr int kAbsMaxWidth = 960;
  constexpr int kMargin = 24;
  constexpr size_t kMaxUntrustedLabelLength = 64;

  std::string sanitizeLabel(std::string_view raw, bool truncate) {
    std::string out;
    out.reserve(std::min(raw.size(), kMaxUntrustedLabelLength + 3));
    for (const unsigned char character : raw) {
      if (truncate && out.size() >= kMaxUntrustedLabelLength) {
        out += "...";
        break;
      }
      out += character >= 32 && character < 127 ? static_cast<char>(character) : '?';
    }
    return out;
  }

  std::string_view remoteDesktopDevicePhrase(uint32_t devices) {
    if ((devices & 3U) == 3U) {
      return "keyboard and pointer";
    }
    if ((devices & 1U) != 0) {
      return "keyboard";
    }
    if ((devices & 2U) != 0) {
      return "pointer";
    }
    return "input";
  }

  std::string formatMonitorList(const std::vector<std::string>& monitors) {
    std::string list;
    for (const std::string& name : monitors) {
      if (!list.empty()) {
        list += ", ";
      }
      list += sanitizeLabel(name, false);
    }
    return list;
  }

  wlr_box effectiveUsableArea(const umbriel::Output& owner) {
    const wlr_box usable = owner.usableArea();
    const wlr_box logical = owner.layoutBox();
    const int left = std::max(usable.x, logical.x);
    const int top = std::max(usable.y, logical.y);
    const int right = std::min(usable.x + usable.width, logical.x + logical.width);
    const int bottom = std::min(usable.y + usable.height, logical.y + logical.height);
    return wlr_box{
        .x = left,
        .y = top,
        .width = std::max(0, right - left),
        .height = std::max(0, bottom - top),
    };
  }

} // namespace

namespace umbriel {

  bool canRememberRemoteDesktopPrompt(const RemoteDesktopPrompt& prompt) {
    return !prompt.restoredInput
        && prompt.canRemember
        && (prompt.persistMode == 1 || prompt.persistMode == 2);
  }

  RemoteDesktopPromptText formatRemoteDesktopPrompt(const RemoteDesktopPrompt& prompt) {
    RemoteDesktopPromptText result;
    result.heading = prompt.restoredInput ? "Allow screen sharing?" : "Allow remote desktop control?";

    const std::string sanitizedApp = sanitizeLabel(prompt.application, true);
    const std::string appLabel = sanitizedApp.empty() ? std::string("unidentified application") : sanitizedApp;
    const std::string_view devicePhrase = remoteDesktopDevicePhrase(prompt.devices);

    if (prompt.restoredInput) {
      const std::string monitorList = formatMonitorList(prompt.monitors);
      result.detail = std::format(
          "Share {} with '{}'?\n"
          "Remembered {} control covers the entire desktop.\n"
          "The application label is supplied by the requester.\n\n"
          "Enter approves this screen share and renews remembered control.\n"
          "Any other key or click denies it.\n\n"
          "Ctrl+Alt+Esc stops control.",
          monitorList, appLabel, devicePhrase
      );
      return result;
    }

    const std::string shareLine = prompt.monitors.empty()
        ? std::string("No screen is shared.")
        : std::format("Sharing {} only.", formatMonitorList(prompt.monitors));
    std::string_view choices = "Enter allows this session.\n"
                               "Any other key or click denies it.";
    if (canRememberRemoteDesktopPrompt(prompt)) {
      if (prompt.persistMode == 1) {
        choices = prompt.monitors.empty()
            ? "Enter allows once.\n"
              "R remembers control while the application runs.\n"
              "Any other key or click denies it."
            : "Enter allows once.\n"
              "R remembers control only while the application runs.\n"
              "Any other key or click denies it.";
      } else if (prompt.persistMode == 2) {
        choices = prompt.monitors.empty()
            ? "Enter allows once.\n"
              "R remembers control until you revoke it.\n"
              "Any other key or click denies it."
            : "Enter allows once.\n"
              "R remembers control only until you revoke it.\n"
              "Any other key or click denies it.";
      }
    }
    result.detail = std::format(
        "Allow '{}' to use the {} on the entire desktop?\n"
        "{}\n"
        "The application label is supplied by the requester.\n\n"
        "{}\n\n"
        "Ctrl+Alt+Esc stops control.",
        appLabel, devicePhrase, shareLine, choices
    );
    return result;
  }

  std::optional<RemoteDesktopPromptLayout> layoutRemoteDesktopPrompt(
      const RemoteDesktopPrompt& prompt, int usableWidth, int usableHeight, double scale,
      std::string_view headingColor, std::string_view textColor
  ) {
    if (!std::isfinite(scale) || scale <= 0.0) {
      return std::nullopt;
    }
    const double renderScale = std::max(1.0, std::ceil(scale));
    const int availWidth = usableWidth - 2 * kMargin;
    const int availHeight = usableHeight - 2 * kMargin;
    if (availWidth <= 2 * kPadding || availHeight <= 2 * kPadding) {
      return std::nullopt;
    }
    const int maxPanelWidth = std::min(availWidth, kAbsMaxWidth);
    const int maxPanelHeight = availHeight;
    if (renderScale * std::max(maxPanelWidth, maxPanelHeight) > std::numeric_limits<int>::max()) {
      return std::nullopt;
    }

    const RemoteDesktopPromptText formatted = formatRemoteDesktopPrompt(prompt);
    std::string markup = std::format(
        "<span size='14pt' weight='bold' foreground='{}'>{}</span>\n\n<span foreground='{}'>{}</span>",
        headingColor, formatted.heading, textColor, escapeMarkup(formatted.detail)
    );
    TextBufferParams params{
        .markup = std::move(markup),
        .font = "monospace 11",
        .maxWidth = maxPanelWidth - 2 * kPadding,
        .padding = kPadding,
        .scale = renderScale,
        .bgR = 0.0,
        .bgG = 0.0,
        .bgB = 0.0,
        .bgA = 0.0,
    };
    const TextBufferSize measured = measureTextBuffer(params);
    if (measured.logicalWidth <= 0
        || measured.logicalHeight <= 0
        || measured.logicalWidth > maxPanelWidth
        || measured.logicalHeight > maxPanelHeight) {
      return std::nullopt;
    }
    return RemoteDesktopPromptLayout{
        .params = std::move(params),
        .logicalWidth = measured.logicalWidth,
        .logicalHeight = measured.logicalHeight,
    };
  }

  QuitConfirm::QuitConfirm(Server& server, wlr_scene_tree* parent) : m_server(server), m_parent(parent) {}

  QuitConfirm::~QuitConfirm() { hide(); }

  void QuitConfirm::show(Kind kind) {
    if (GlobalShortcuts* shortcuts = m_server.globalShortcuts()) {
      shortcuts->suspend();
    }
    if (InputCapture* capture = m_server.inputCapture(); capture != nullptr && capture->active()) {
      capture->suspend();
    }
    if (EisInput* eis = m_server.eisInput()) {
      eis->releaseAll();
    }
    if (RemoteDesktop* remote = m_server.remoteDesktop()) {
      remote->releaseAll();
    }
    m_kind = kind;
    render();
  }

  void QuitConfirm::showInputEmulation(std::string_view application) {
    m_application = application;
    show(Kind::InputEmulation);
  }

  void QuitConfirm::showInputCapture(std::string_view application, uint32_t persistMode) {
    m_application = application;
    m_inputCapturePersistMode = persistMode;
    show(Kind::InputCapture);
  }

  void QuitConfirm::showRemoteDesktop(RemoteDesktopPrompt prompt) {
    m_remoteDesktop = std::move(prompt);
    show(Kind::RemoteDesktop);
  }

  void QuitConfirm::showGlobalShortcuts(
      std::string_view application, std::span<const GlobalShortcutRegistration> shortcuts, bool editing
  ) {
    m_application = application;
    m_editingShortcuts = editing;
    m_shortcuts.assign(shortcuts.begin(), shortcuts.end());
    m_shortcutLayout.reset();
    m_shortcutPage = 0;
    show(Kind::GlobalShortcuts);
  }

  bool QuitConfirm::updateShortcutLayout() {
    wlr_output* output = m_server.preferredOutput();
    const Output* owner = m_server.outputFromWlr(output);
    if (output == nullptr || owner == nullptr || !output->enabled) {
      m_shortcutLayout.reset();
      m_shortcutPage = 0;
      return true;
    }
    const auto area = owner->usableArea();
    const std::array bounds{area.x, area.y, area.width, area.height};
    const double scale = output->scale;
    if (m_shortcutLayout && m_shortcutOutput == output && m_shortcutArea == bounds && m_shortcutScale == scale) {
      return false;
    }
    m_shortcutOutput = output;
    m_shortcutArea = bounds;
    m_shortcutScale = scale;
    m_shortcutPage = 0;
    m_shortcutLayout = layoutShortcutApproval(
        m_application, m_shortcuts, area.width - 2 * kMargin, area.height - 2 * kMargin,
        std::max(1.0, std::ceil(scale)), m_editingShortcuts
    );
    return true;
  }

  bool QuitConfirm::refreshShortcutApproval() {
    if (m_kind != Kind::GlobalShortcuts || !updateShortcutLayout()) {
      return false;
    }
    render();
    return true;
  }

  bool QuitConfirm::refreshRemoteDesktop() {
    if (m_kind != Kind::RemoteDesktop) {
      return false;
    }
    if (visible() && m_remoteDesktopOutput != nullptr) {
      // Verify membership in live outputs before dereferencing the cached pointer.
      const Output* owner = nullptr;
      for (const auto& entry : m_server.outputs()) {
        if (entry->wlr() == m_remoteDesktopOutput) {
          owner = entry.get();
          break;
        }
      }
      if (owner != nullptr && owner->desktopEnabled() && m_remoteDesktopOutput->enabled) {
        const wlr_box area = effectiveUsableArea(*owner);
        const std::array bounds{area.x, area.y, area.width, area.height};
        if (bounds == m_remoteDesktopArea
            && m_remoteDesktopScale == static_cast<double>(m_remoteDesktopOutput->scale)) {
          return false;
        }
      }
    }
    render();
    return true;
  }

  bool QuitConfirm::hostsRemoteDesktopOn(const wlr_output* output) const {
    return output != nullptr
        && visible()
        && m_kind == Kind::RemoteDesktop
        && m_remoteDesktopOutput == output;
  }

  bool QuitConfirm::onOutputRemoved(const wlr_output* output) {
    if (output == nullptr) {
      return false;
    }
    if (m_shortcutOutput == output) {
      m_shortcutOutput = nullptr;
    }
    if (m_remoteDesktopOutput != output) {
      return false;
    }
    const bool hostedPendingRemoteDesktop = visible() && m_kind == Kind::RemoteDesktop;
    m_remoteDesktopOutput = nullptr;
    m_remoteDesktopArea = {};
    m_remoteDesktopScale = 1.0;
    if (hostedPendingRemoteDesktop) {
      hide();
    }
    return hostedPendingRemoteDesktop;
  }

  std::string_view QuitConfirm::remoteDesktopHostName() const {
    if (!visible() || m_kind != Kind::RemoteDesktop || m_remoteDesktopOutput == nullptr) {
      return {};
    }
    for (const auto& entry : m_server.outputs()) {
      if (entry->wlr() == m_remoteDesktopOutput) {
        return m_remoteDesktopOutput->name != nullptr ? std::string_view(m_remoteDesktopOutput->name)
                                                      : std::string_view{};
      }
    }
    return {};
  }

  bool QuitConfirm::shortcutPageFinal() const {
    return m_shortcutLayout && m_shortcutLayout->pages.at(m_shortcutPage).final;
  }

  void QuitConfirm::advanceShortcutPage() {
    if (!m_shortcutLayout || shortcutPageFinal()) {
      return;
    }
    ++m_shortcutPage;
    render();
  }

  void QuitConfirm::hide() {
    if (m_tree != nullptr) {
      m_shadow.reset();
      wlr_scene_node_destroy(&m_tree->node);
      m_tree = nullptr;
    }
    m_shortcuts.clear();
    m_shortcutLayout.reset();
    m_shortcutPage = 0;
    m_shortcutOutput = nullptr;
    m_remoteDesktopOutput = nullptr;
    m_remoteDesktopArea = {};
    m_remoteDesktopScale = 1.0;
    m_remoteDesktop = {};
  }

  bool QuitConfirm::relayout() {
    if (m_tree == nullptr) {
      return false;
    }
    render();
    return !visible();
  }

  void QuitConfirm::render() {
    // Destroy previous subtree.
    if (m_tree != nullptr) {
      m_shadow.reset();
      wlr_scene_node_destroy(&m_tree->node);
      m_tree = nullptr;
    }
    if (m_kind == Kind::GlobalShortcuts) {
      renderShortcutApproval();
      return;
    }
    if (m_kind == Kind::RemoteDesktop) {
      renderRemoteDesktop();
      return;
    }

    // Determine output scale and dimensions.
    wlr_output* output = m_server.preferredOutput();
    double scale = 1.0;
    int outputLogicalWidth = 0;
    wlr_box outputBox{};
    bool haveOutput = false;
    if (output != nullptr) {
      scale = std::max(1.0, std::ceil(static_cast<double>(output->scale)));
      wlr_output_layout_get_box(m_server.outputLayout(), output, &outputBox);
      outputLogicalWidth = outputBox.width;
      haveOutput = true;
    }

    int maxTextWidth = kDefaultMaxWidth;
    if (outputLogicalWidth > 0) {
      maxTextWidth = std::min(outputLogicalWidth - 80, kAbsMaxWidth);
      maxTextWidth = std::max(maxTextWidth, 200);
    }

    const auto& colors = config().colors;
    const auto& accent = m_kind == Kind::SessionQuit ? colors.error : colors.warning;
    const std::string headingColor = rgbaHex(accent);
    const std::string textColor = rgbaHex(colors.textPrimary);

    std::string heading;
    std::string detail;
    if (m_kind == Kind::InputCapture) {
      heading = "Allow input capture?";
      std::string_view captureChoices = "Enter allows this capture session.\n"
                                        "Any other key or click denies it.";
      if (m_inputCapturePersistMode == 1) {
        captureChoices = "Enter allows once.\n"
                         "R remembers approval while the application runs.\n"
                         "Any other key or click denies it.";
      } else if (m_inputCapturePersistMode == 2) {
        captureChoices = "Enter allows once.\n"
                         "R remembers approval until you revoke it.\n"
                         "Any other key or click denies it.";
      }
      detail = std::format(
          "A client requesting capture for '{}' wants to send your input to another application.\n"
          "The application label is supplied by the requester.\n\n"
          "{}\n\n"
          "Press Ctrl+Alt+Escape to stop capture and restore local control.",
          m_application, captureChoices
      );
    } else if (m_kind == Kind::InputEmulation) {
      heading = "Allow desktop control?";
      detail = std::format(
          "An X11 application claiming to be '{}' wants to control your pointer and keyboard.\n"
          "Enter allows it for this Umbriel session; Escape denies it.",
          m_application
      );
    } else if (m_kind == Kind::SessionQuit) {
      heading = "Quit Umbriel?";
      detail = "Enter confirms; any other key or click cancels";
    } else {
      heading = "Allow screencast target changes?";
      detail = "This can reveal another window or screen. Enter confirms; any other key or click cancels";
    }
    const bool spaced = m_kind == Kind::InputCapture || m_kind == Kind::RemoteDesktop;
    std::string markup =
        std::format("<span size='14pt' weight='bold' foreground='{}'>{}</span>", headingColor, heading);
    markup += std::format(
        "{}<span foreground='{}'>{}</span>", spaced ? "\n\n" : "\n", textColor, escapeMarkup(detail)
    );
    TextBufferResult rendered = renderTextBuffer({
        .markup = std::move(markup),
        .font = "monospace 11",
        .maxWidth = maxTextWidth,
        .padding = kPadding,
        .scale = scale,
        .bgR = 0.0,
        .bgG = 0.0,
        .bgB = 0.0,
        .bgA = 0.0,
    });
    if (rendered.buffer == nullptr) {
      return;
    }

    renderPanel(rendered, outputBox, haveOutput);
  }

  void QuitConfirm::renderShortcutApproval() {
    updateShortcutLayout();
    if (!m_shortcutLayout) {
      return;
    }
    auto params = m_shortcutLayout->pageParams(m_shortcutPage);
    params.markup = std::format("<span foreground='{}'>{}</span>", rgbaHex(config().colors.textPrimary), params.markup);
    auto rendered = renderTextBuffer(params);
    if (rendered.buffer == nullptr) {
      return;
    }
    if (rendered.logicalWidth > m_shortcutLayout->width || rendered.logicalHeight > m_shortcutLayout->height) {
      wlr_buffer_drop(rendered.buffer);
      return;
    }
    const wlr_box area{m_shortcutArea[0], m_shortcutArea[1], m_shortcutArea[2], m_shortcutArea[3]};
    renderPanel(rendered, area, true);
  }

  void QuitConfirm::renderRemoteDesktop() {
    m_remoteDesktopOutput = nullptr;
    m_remoteDesktopArea = {};
    m_remoteDesktopScale = 1.0;

    const auto& colors = config().colors;
    const std::string headingColor = rgbaHex(colors.warning);
    const std::string textColor = rgbaHex(colors.textPrimary);

    const auto tryOutput = [&](wlr_output* output) -> bool {
      if (output == nullptr || !output->enabled) {
        return false;
      }
      const Output* owner = m_server.outputFromWlr(output);
      if (owner == nullptr || !owner->desktopEnabled()) {
        return false;
      }
      const wlr_box area = effectiveUsableArea(*owner);
      const auto layout = layoutRemoteDesktopPrompt(
          m_remoteDesktop, area.width, area.height, output->scale, headingColor, textColor
      );
      if (!layout) {
        return false;
      }
      TextBufferResult rendered = renderTextBuffer(layout->params);
      if (rendered.buffer == nullptr) {
        return false;
      }
      if (rendered.logicalWidth > area.width - 2 * kMargin || rendered.logicalHeight > area.height - 2 * kMargin) {
        wlr_buffer_drop(rendered.buffer);
        return false;
      }
      renderPanel(rendered, area, true);
      if (!visible()) {
        return false;
      }
      m_remoteDesktopOutput = output;
      m_remoteDesktopArea = {area.x, area.y, area.width, area.height};
      m_remoteDesktopScale = output->scale;
      return true;
    };

    wlr_output* preferred = m_server.preferredOutput();
    if (tryOutput(preferred)) {
      return;
    }
    for (const auto& candidate : m_server.outputs()) {
      wlr_output* wlrOutput = candidate->wlr();
      if (wlrOutput != preferred && tryOutput(wlrOutput)) {
        return;
      }
    }
  }

  void QuitConfirm::renderPanel(TextBufferResult rendered, const wlr_box& outputBox, bool haveOutput) {
    m_tree = wlr_scene_tree_create(m_parent);
    if (m_tree == nullptr) {
      wlr_buffer_drop(rendered.buffer);
      return;
    }
    const auto& colors = config().colors;
    const auto& accent = m_kind == Kind::SessionQuit ? colors.error : colors.warning;

    // Shadow, colored border, rounded panel, then text.
    const int cornerRadius = config().appearance.cornerRadius;
    m_shadow.update(m_tree, rendered.logicalWidth, rendered.logicalHeight, kBorderWidth, cornerRadius);

    float borderColor[4]{};
    premultiplied(borderColor, accent, 1.0F);
    wlr_scene_border* panelBorder = wlr_scene_border_create(m_tree, borderColor, borderColor);
    if (panelBorder == nullptr) {
      wlr_buffer_drop(rendered.buffer);
      hide();
      return;
    }
    applyBorderGeometry(
        panelBorder, makeBorderRing(rendered.logicalWidth, rendered.logicalHeight, cornerRadius, kBorderWidth, 0),
        kBorderWidth, 0
    );

    float panelColor[4]{};
    premultiplied(panelColor, colors.background, 1.0F);
    wlr_scene_rect* panelRect =
        wlr_scene_rect_create(m_tree, rendered.logicalWidth, rendered.logicalHeight, panelColor);
    if (panelRect == nullptr) {
      wlr_buffer_drop(rendered.buffer);
      hide();
      return;
    }
    wlr_scene_rect_set_corner_radius(panelRect, nestedRadius(cornerRadius, kBorderWidth));
    (void)panelRect;

    wlr_scene_buffer* sceneBuf = wlr_scene_buffer_create(m_tree, rendered.buffer);
    wlr_buffer_drop(rendered.buffer); // scene holds the lock
    if (sceneBuf != nullptr) {
      // Map device-pixel buffer to logical output size; pass clicks through
      // (the click-cancel is global in Cursor::handleButton).
      wlr_scene_buffer_set_dest_size(sceneBuf, rendered.logicalWidth, rendered.logicalHeight);
      sceneBuf->point_accepts_input = [](wlr_scene_buffer*, double*, double*) -> bool { return false; };
    } else {
      hide();
      return;
    }

    // Position: centered on both axes of the preferred output.
    if (haveOutput) {
      const int x = outputBox.x + (outputBox.width - rendered.logicalWidth) / 2;
      const int y = outputBox.y + (outputBox.height - rendered.logicalHeight) / 2;
      wlr_scene_node_set_position(&m_tree->node, x, y);
    } else {
      wlr_scene_node_set_position(&m_tree->node, kMargin, kMargin);
    }
  }

} // namespace umbriel
