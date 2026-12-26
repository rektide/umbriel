#pragma once

#include "input/remote_desktop_permissions.h"
#include "scene/quit_confirm.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

struct wl_client;
struct wlr_keyboard_modifiers;

namespace umbriel {

  class Server;

  // Private Wayland bridge (umbriel_remote_desktop_manager_v1) for the
  // RemoteDesktop portal backend. Owns session lifecycle, monitor snapshot
  // validation, permission store integration, and per-session EIS endpoints.
  class RemoteDesktop {
  public:
    enum class AuthDecision : uint8_t {
      ApprovedOnce,
      ApprovedRemember,
      Denied,
      Failed,
    };

    using AuthorizationRequest = std::function<void(uint64_t, RemoteDesktopPrompt)>;
    using AuthorizationCancelled = std::function<void(uint64_t)>;

    explicit RemoteDesktop(Server& server);
    ~RemoteDesktop();
    RemoteDesktop(const RemoteDesktop&) = delete;
    RemoteDesktop& operator=(const RemoteDesktop&) = delete;

    static bool visible(Server& server, const wl_client* client);

    void setAuthorize(AuthorizationRequest request);
    void setAuthorizationCancelled(AuthorizationCancelled cancelled);
    void authorizeSession(uint64_t id, AuthDecision decision);

    bool hasActiveOrPending() const;
    void onOutputsChanged();
    void releaseAll();
    void applyConfig();
    void updateModifiers(const wlr_keyboard_modifiers& modifiers);
    void stopAllEmergency();
    void suspendForLockOrInactive();
    void stopAllUnavailable();

    std::optional<std::vector<RemoteDesktopPermission>> permissions();
    [[nodiscard]] bool revokePermission(std::string_view id);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace umbriel
