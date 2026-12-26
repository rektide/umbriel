#pragma once

#include "input/eis_geometry.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

struct wl_event_loop;
struct wlr_input_device;
struct wlr_keyboard;
struct wlr_keyboard_modifiers;

namespace umbriel {

  class Server;
  struct XkbNames;

  class EisInput {
  public:
    using PeerAuthentication = std::function<bool(pid_t)>;
    using AuthorizationRequest = std::function<void(uint64_t, std::string_view)>;
    using AuthorizationCancelled = std::function<void(uint64_t)>;
    using DisconnectCallback = std::function<void()>;

    struct LayoutBox {
      int32_t x = 0;
      int32_t y = 0;
      int32_t width = 0;
      int32_t height = 0;
    };

    struct XwaylandRegionInfo {
      std::string mappingId;
      uint32_t offsetX = 0;
      uint32_t offsetY = 0;
      uint32_t width = 0;
      uint32_t height = 0;
    };

    // Narrow host interface allowing EisInput to run against Server or a unit-test harness.
    struct Host {
      wl_event_loop* loop = nullptr;
      std::function<bool()> sessionLocked;
      std::function<bool()> confirmationVisible;
      std::function<wlr_keyboard*()> sourceKeyboard;
      std::function<XkbNames()> fallbackXkbNames;
      std::function<void(wlr_input_device*)> addKeyboard;
      std::function<void(wlr_input_device*)> addPointer;
      std::function<std::vector<LogicalOutputBox>()> logicalOutputs;
      std::function<LayoutBox()> layoutBox;
      std::function<std::vector<XwaylandRegionInfo>()> xwaylandRegions;
      std::function<double()> xwaylandRelativeScale;
      std::function<std::optional<NormalizedPoint>(double, double)> xwaylandMapAbsolute;
    };

    // Move-only handle owning a single fd-backed portal EI endpoint.
    class PortalEndpoint {
    public:
      PortalEndpoint() = default;
      ~PortalEndpoint();
      PortalEndpoint(const PortalEndpoint&) = delete;
      PortalEndpoint& operator=(const PortalEndpoint&) = delete;
      PortalEndpoint(PortalEndpoint&& other) noexcept;
      PortalEndpoint& operator=(PortalEndpoint&& other) noexcept;

      bool active() const;
      explicit operator bool() const { return active(); }
      // Synchronously marks the endpoint inert, releases held input, tears down its libeis context
      // (deferring object destruction if invoked during dispatch), and invokes onDisconnect once.
      void close();

    private:
      friend class EisInput;
      struct State;
      explicit PortalEndpoint(std::shared_ptr<State> state);
      std::shared_ptr<State> m_state;
    };

    struct PortalConnection {
      PortalEndpoint endpoint;
      int clientFd = -1;
    };

    explicit EisInput(Server& server);
    explicit EisInput(Host host);
    ~EisInput();
    EisInput(const EisInput&) = delete;
    EisInput& operator=(const EisInput&) = delete;

    bool startXwaylandTransport();
    void stopXwaylandTransport();
    int socketFd() const;

    static constexpr int kDefaultPortalHandshakeTimeoutMs = 10000;

    std::optional<PortalConnection> openPortal(
        uint32_t allowedPortalDevices, DisconnectCallback onDisconnect = {},
        int handshakeTimeoutMs = kDefaultPortalHandshakeTimeoutMs
    );

    bool ownsDevice(const wlr_input_device* device) const;
    void setAuthenticate(PeerAuthentication authenticate);
    void setAuthorize(AuthorizationRequest authorize);
    void setAuthorizationCancelled(AuthorizationCancelled cancelled);
    void authorizeClient(uint64_t id, bool allowed);
    void applyConfig();
    void updateOutputs();
    void updateModifiers(const wlr_keyboard_modifiers& modifiers);
    void releaseAll();
    void setSessionLocked(bool locked);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace umbriel
