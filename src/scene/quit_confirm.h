#pragma once

#include "scene/shortcut_approval.h"
#include "scene/surface_shadow.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct wlr_scene_tree;
struct wlr_box;
struct wlr_output;

namespace umbriel {
  class Server;

  struct RemoteDesktopPrompt {
    std::string application;
    uint32_t devices = 0;
    std::vector<std::string> monitors;
    uint32_t persistMode = 0;
    bool restoredInput = false;
    bool canRemember = false;
  };

  struct RemoteDesktopPromptText {
    std::string heading;
    std::string detail;
  };

  struct RemoteDesktopPromptLayout {
    TextBufferParams params;
    int logicalWidth = 0;
    int logicalHeight = 0;
  };

  bool canRememberRemoteDesktopPrompt(const RemoteDesktopPrompt& prompt);
  RemoteDesktopPromptText formatRemoteDesktopPrompt(const RemoteDesktopPrompt& prompt);
  // Measures the full RemoteDesktop consent panel against an output's usable area (before margins) at the given
  // scale. Returns std::nullopt if the usable area cannot display the full prompt without clipping.
  std::optional<RemoteDesktopPromptLayout> layoutRemoteDesktopPrompt(
      const RemoteDesktopPrompt& prompt, int usableWidth, int usableHeight, double scale = 1.0,
      std::string_view headingColor = "#ffffff", std::string_view textColor = "#ffffff"
  );

  // Modal confirmation panel. Rendering only: key and button handling live in
  // Keyboard::handleKey and Cursor::handleButton.
  class QuitConfirm {
  public:
    enum class Kind {
      SessionQuit,
      ScreenCastDynamic,
      InputEmulation,
      InputCapture,
      GlobalShortcuts,
      RemoteDesktop,
    };

    QuitConfirm(Server& server, wlr_scene_tree* parent);
    ~QuitConfirm(); // calls hide()

    QuitConfirm(const QuitConfirm&) = delete;
    QuitConfirm& operator=(const QuitConfirm&) = delete;

    void show(Kind kind);
    void showInputEmulation(std::string_view application);
    void showInputCapture(std::string_view application, uint32_t persistMode);
    void showRemoteDesktop(RemoteDesktopPrompt prompt);
    void showGlobalShortcuts(
        std::string_view application, std::span<const GlobalShortcutRegistration> shortcuts, bool editing = false
    );
    bool refreshShortcutApproval();
    bool refreshRemoteDesktop();
    bool hostsRemoteDesktopOn(const wlr_output* output) const;
    // Clears cached output references synchronously while `output` is still valid. Returns true when `output` was
    // hosting a visible RemoteDesktop consent prompt so the caller can fail the pending review immediately.
    bool onOutputRemoved(const wlr_output* output);
    std::string_view remoteDesktopHostName() const;
    void advanceShortcutPage();
    bool shortcutPageFinal() const;
    size_t shortcutPage() const { return m_shortcutPage; }
    size_t shortcutPages() const { return m_shortcutLayout ? m_shortcutLayout->pages.size() : 0; }
    void hide();
    bool visible() const { return m_tree != nullptr; }
    Kind kind() const { return m_kind; }
    bool canRememberInputCapture() const {
      return m_kind == Kind::InputCapture && (m_inputCapturePersistMode == 1 || m_inputCapturePersistMode == 2);
    }
    bool canRememberRemoteDesktop() const {
      return m_kind == Kind::RemoteDesktop && canRememberRemoteDesktopPrompt(m_remoteDesktop);
    }
    // Re-renders if visible (output add/remove/scale change). Returns true when the dialog no longer fits anywhere and
    // disappeared.
    bool relayout();

  private:
    void render();
    bool updateShortcutLayout();
    void renderShortcutApproval();
    void renderRemoteDesktop();
    void renderPanel(TextBufferResult rendered, const wlr_box& outputBox, bool haveOutput);

    Server& m_server;
    wlr_scene_tree* m_parent;
    wlr_scene_tree* m_tree = nullptr;
    Kind m_kind = Kind::SessionQuit;
    std::string m_application;
    uint32_t m_inputCapturePersistMode = 0;
    RemoteDesktopPrompt m_remoteDesktop;
    std::vector<GlobalShortcutRegistration> m_shortcuts;
    std::optional<ShortcutApprovalLayout> m_shortcutLayout;
    size_t m_shortcutPage = 0;
    bool m_editingShortcuts = false;
    wlr_output* m_shortcutOutput = nullptr;
    std::array<int, 4> m_shortcutArea{};
    double m_shortcutScale = 1.0;
    wlr_output* m_remoteDesktopOutput = nullptr;
    std::array<int, 4> m_remoteDesktopArea{};
    double m_remoteDesktopScale = 1.0;
    SurfaceShadow m_shadow;
  };

} // namespace umbriel
