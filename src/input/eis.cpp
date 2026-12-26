#include "input/eis.h"

#include "config/config.h"
#include "core/log.h"
#include "input/cursor.h"
#include "input/eis_socket.h"
#include "input/emulated_device.h"
#include "input/keyboard_layout.h"
#include "server/keyboards.h"
#include "server/overlays.h"
#include "server/server.h"
#include "wlr.h"
#include "xwayland/xwayland.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <libeis.h>
#include <limits>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

namespace umbriel {

  namespace {
    constexpr Logger kLog("eis");
    constexpr std::array kCapabilities{
        EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_KEYBOARD,
        EIS_DEVICE_CAP_SCROLL,  EIS_DEVICE_CAP_BUTTON,
    };

    static_assert(kEiCapPointer == static_cast<uint32_t>(EIS_DEVICE_CAP_POINTER));
    static_assert(kEiCapPointerAbsolute == static_cast<uint32_t>(EIS_DEVICE_CAP_POINTER_ABSOLUTE));
    static_assert(kEiCapKeyboard == static_cast<uint32_t>(EIS_DEVICE_CAP_KEYBOARD));
    static_assert(kEiCapTouch == static_cast<uint32_t>(EIS_DEVICE_CAP_TOUCH));
    static_assert(kEiCapScroll == static_cast<uint32_t>(EIS_DEVICE_CAP_SCROLL));
    static_assert(kEiCapButton == static_cast<uint32_t>(EIS_DEVICE_CAP_BUTTON));

    EisInput::Host makeServerHost(Server& server) {
      return EisInput::Host{
          .loop = wl_display_get_event_loop(server.display()),
          .sessionLocked = [&server] { return server.sessionLocked(); },
          .confirmationVisible = [&server] { return server.overlays().confirmationVisible(); },
          .sourceKeyboard = [&server] { return server.keyboards().layoutSource(); },
          .fallbackXkbNames =
              [&server] { return resolveXkbNames(config().input.keyboard, nullptr, server.keyboards().systemKeymap()); },
          .addKeyboard = [&server](wlr_input_device* device) { server.addEmulatedKeyboard(device); },
          .addPointer = [&server](wlr_input_device* device) { server.addEmulatedPointer(device); },
          .logicalOutputs =
              [&server] {
                std::vector<LogicalOutputBox> boxes;
                wlr_output_layout_output* output = nullptr;
                wl_list_for_each(output, &server.outputLayout()->outputs, link) {
                  if (!output->output->enabled) {
                    continue;
                  }
                  wlr_box box{};
                  wlr_output_layout_get_box(server.outputLayout(), output->output, &box);
                  if (box.width <= 0 || box.height <= 0) {
                    continue;
                  }
                  boxes.push_back(LogicalOutputBox{
                      .name = output->output->name != nullptr ? output->output->name : "",
                      .x = box.x,
                      .y = box.y,
                      .width = box.width,
                      .height = box.height,
                      .scale = output->output->scale,
                  });
                }
                return boxes;
              },
          .layoutBox =
              [&server] {
                wlr_box box{};
                wlr_output_layout_get_box(server.outputLayout(), nullptr, &box);
                return EisInput::LayoutBox{.x = box.x, .y = box.y, .width = box.width, .height = box.height};
              },
          .xwaylandRegions =
              [&server] {
                std::vector<EisInput::XwaylandRegionInfo> regions;
                wlr_output_layout_output* output = nullptr;
                wl_list_for_each(output, &server.outputLayout()->outputs, link) {
                  if (!output->output->enabled) {
                    continue;
                  }
                  wlr_box box{};
                  wlr_output_layout_get_box(server.outputLayout(), output->output, &box);
                  if (box.width <= 0 || box.height <= 0) {
                    continue;
                  }
                  Xwayland* xwayland = server.xwayland();
                  if (xwayland == nullptr) {
                    continue;
                  }
                  const auto mapped = xwayland->outputs().region(output->output, box.x, box.y);
                  regions.push_back(EisInput::XwaylandRegionInfo{
                      .mappingId = output->output->name != nullptr ? output->output->name : "",
                      .offsetX = static_cast<uint32_t>(mapped.x.x),
                      .offsetY = static_cast<uint32_t>(mapped.x.y),
                      .width = static_cast<uint32_t>(mapped.x.width),
                      .height = static_cast<uint32_t>(mapped.x.height),
                  });
                }
                return regions;
              },
          .xwaylandRelativeScale =
              [&server]() -> double {
                if (Xwayland* xwayland = server.xwayland()) {
                  const wlr_cursor* cursor = server.cursor()->wlr();
                  wlr_output* output = wlr_output_layout_output_at(server.outputLayout(), cursor->x, cursor->y);
                  return xwayland->outputs().region(output, cursor->x, cursor->y).scale;
                }
                return 1.0;
              },
          .xwaylandMapAbsolute =
              [&server](double x, double y) -> std::optional<NormalizedPoint> {
                wlr_box layout{};
                wlr_output_layout_get_box(server.outputLayout(), nullptr, &layout);
                if (!std::isfinite(x) || !std::isfinite(y) || layout.width <= 0 || layout.height <= 0) {
                  return std::nullopt;
                }
                Xwayland* xwayland = server.xwayland();
                if (xwayland == nullptr
                    || x < std::numeric_limits<int>::min()
                    || x > std::numeric_limits<int>::max()
                    || y < std::numeric_limits<int>::min()
                    || y > std::numeric_limits<int>::max()) {
                  return std::nullopt;
                }
                const auto mapped = xwayland->outputs().regionAtX(x, y);
                const double logicalX = mapped.layout.x + (x - mapped.x.x) / mapped.scale;
                const double logicalY = mapped.layout.y + (y - mapped.x.y) / mapped.scale;
                return NormalizedPoint{
                    .x = (logicalX - layout.x) / layout.width,
                    .y = (logicalY - layout.y) / layout.height,
                };
              },
      };
    }

    void ensureCloexec(int fd) {
      if (fd < 0) {
        return;
      }
      const int flags = fcntl(fd, F_GETFD);
      if (flags >= 0 && (flags & FD_CLOEXEC) == 0) {
        fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
      }
    }
  } // namespace

  struct EisInput::Impl {
    struct Device {
      Impl* owner = nullptr;
      eis_device* handle = nullptr;
      EmulatedPointer pointer;
      EmulatedKeyboard keyboard;
      uint32_t capabilities = 0;
      bool absolute = false;
      bool emulating = false;
      bool advertised = false;
      std::optional<EisLogicalLayout> logicalLayout;
      uint64_t layoutGeneration = 0;

      explicit Device(Impl* owner) : owner(owner) {}
      ~Device() {
        const bool silent = owner == nullptr || owner->shuttingDown;
        release(silent);
        if (handle != nullptr) {
          eis_device_set_user_data(handle, nullptr);
          if (advertised) {
            eis_device_remove(handle);
          }
          eis_device_unref(handle);
        }
        keyboard.finish(silent);
        pointer.finish(silent);
      }

      void release(bool silent) {
        keyboard.release(silent);
        pointer.release(silent);
        emulating = false;
      }

      void frame() {
        if (pointer.initialized()) {
          pointer.frame();
        }
        if (keyboard.initialized() && handle != nullptr) {
          const auto& mods = keyboard.modifiers();
          eis_device_keyboard_send_xkb_modifiers(handle, mods.depressed, mods.latched, mods.locked, mods.group);
        }
      }
    };

    struct Client {
      uint64_t id = 0;
      eis_client* handle = nullptr;
      eis_seat* seat = nullptr;
      CoordinateSpace coordinateSpace = CoordinateSpace::Xwayland;
      uint32_t allowedCapabilities = kEiSupportedCapabilities;
      bool approved = false;
      bool isPortal = false;
      uint32_t capabilities = 0;
      std::vector<std::unique_ptr<Device>> devices;

      ~Client() {
        devices.clear();
        if (seat != nullptr) {
          eis_seat_set_user_data(seat, nullptr);
          eis_seat_remove(seat);
          eis_seat_unref(seat);
        }
        if (handle != nullptr) {
          eis_client_set_user_data(handle, nullptr);
          eis_client_disconnect(handle);
          eis_client_unref(handle);
        }
      }
    };

    Host host;
    eis* xwaylandContext = nullptr;
    wl_event_source* xwaylandEventSource = nullptr;
    wl_event_source* updateSource = nullptr;
    std::unique_ptr<EisSocket> socket;
    int socketFd = -1;
    uint64_t nextId = 0;
    uint64_t layoutGeneration = 1;
    bool locked = false;
    bool shuttingDown = false;
    bool updateKeyboards = false;
    bool updateAbsolute = false;
    PeerAuthentication authenticate;
    AuthorizationRequest authorize;
    AuthorizationCancelled cancelled;
    std::vector<std::unique_ptr<Client>> xwaylandClients;
    std::vector<std::shared_ptr<PortalEndpoint::State>> portalEndpoints;

    explicit Impl(Host host) : host(std::move(host)) {}
    ~Impl();

    bool sessionLocked() const { return locked || (host.sessionLocked && host.sessionLocked()); }
    bool confirmationVisible() const { return host.confirmationVisible && host.confirmationVisible(); }

    bool startXwaylandTransport();
    void stopXwaylandTransport(bool notifyPending);
    void requestXwaylandClient(eis_client* handle);
    void approveXwaylandClient(uint64_t id, bool allowed);
    bool configureKeyboard(Device& device);
    void createDevice(Client& client, eis_device_capability capability);
    void rebuild(Client& client, bool keyboard, bool absolute, bool pointer, const bool* abortFlag = nullptr);
    void scheduleUpdate(bool keyboard, bool absolute);
    void dispatchXwayland();
    void handleDeviceEvent(Client& client, eis_event* event);
    void handleXwaylandEvent(eis_event* event);
    void detachPortal(PortalEndpoint::State* portal);
  };

  struct EisInput::PortalEndpoint::State : std::enable_shared_from_this<State> {
    Impl* owner = nullptr;
    eis* context = nullptr;
    wl_event_source* eventSource = nullptr;
    wl_event_source* handshakeTimer = nullptr;
    uint32_t allowedCapabilities = 0;
    DisconnectCallback onDisconnect;
    DisconnectCallback pendingDisconnect;
    std::unique_ptr<Impl::Client> client;
    bool clientSeen = false;
    bool handshakeFailed = false;
    bool closed = false;
    bool tornDown = false;
    int guardDepth = 0;

    void cancelHandshakeTimer() {
      if (handshakeTimer != nullptr) {
        wl_event_source_remove(handshakeTimer);
        handshakeTimer = nullptr;
      }
    }

    static void onEisLog(eis* eisContext, eis_log_priority priority, const char* message, eis_log_context*) {
      auto* state = static_cast<State*>(eis_get_user_data(eisContext));
      if (state == nullptr || state->closed || state->clientSeen || priority < EIS_LOG_PRIORITY_WARNING) {
        return;
      }
      kLog.warn("portal EI handshake error: {}", message != nullptr ? message : "");
      state->handshakeFailed = true;
    }

    ~State() {
      if (!tornDown) {
        cancelHandshakeTimer();
        if (eventSource != nullptr) {
          wl_event_source_remove(eventSource);
          eventSource = nullptr;
        }
        client.reset();
        if (context != nullptr) {
          eis_log_set_handler(context, nullptr);
          eis_set_user_data(context, nullptr);
          eis_unref(context);
          context = nullptr;
        }
        tornDown = true;
      }
    }

    void closeInternal(bool notify) {
      auto self = shared_from_this();
      if (closed) {
        return;
      }
      closed = true;
      cancelHandshakeTimer();
      if (eventSource != nullptr) {
        wl_event_source_remove(eventSource);
        eventSource = nullptr;
      }
      const bool silent = owner == nullptr || owner->shuttingDown;
      if (owner != nullptr) {
        owner->detachPortal(this);
      }
      if (notify) {
        pendingDisconnect = std::exchange(onDisconnect, {});
      } else {
        onDisconnect = {};
        pendingDisconnect = {};
      }
      if (client != nullptr) {
        ++guardDepth;
        for (const auto& device : client->devices) {
          if (device != nullptr) {
            device->release(silent);
          }
        }
        --guardDepth;
      }
      if (guardDepth == 0) {
        finishTeardown();
      }
    }

    void finishTeardown() {
      if (tornDown) {
        return;
      }
      tornDown = true;
      if (client != nullptr) {
        for (const auto& device : client->devices) {
          device->owner = nullptr;
        }
        client.reset();
      }
      if (context != nullptr) {
        eis_log_set_handler(context, nullptr);
        eis_set_user_data(context, nullptr);
        eis_unref(context);
        context = nullptr;
      }
      auto callback = std::exchange(pendingDisconnect, {});
      if (callback) {
        callback();
      }
    }

    void dispatch(uint32_t mask) {
      auto self = shared_from_this();
      ++guardDepth;
      if (!closed && context != nullptr) {
        eis_dispatch(context);
        while (eis_event* event = eis_get_event(context)) {
          if (!closed && owner != nullptr) {
            handleEvent(event);
          }
          eis_event_unref(event);
        }
        if (!closed && ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0 || (!clientSeen && handshakeFailed))) {
          closeInternal(true);
        }
      }
      --guardDepth;
      if (guardDepth == 0 && closed) {
        finishTeardown();
      }
    }

    void handleEvent(eis_event* event) {
      const auto type = eis_event_get_type(event);
      eis_client* handle = eis_event_get_client(event);
      if (handle == nullptr) {
        return;
      }
      if (type == EIS_EVENT_CLIENT_DISCONNECT) {
        if (!closed && (!clientSeen || (client != nullptr && handle == client->handle))) {
          closeInternal(true);
        }
        return;
      }
      if (type == EIS_EVENT_CLIENT_CONNECT) {
        if (closed || owner == nullptr || clientSeen || !eis_client_is_sender(handle) || owner->sessionLocked()) {
          eis_client_disconnect(handle);
          if (!closed && !clientSeen) {
            closeInternal(true);
          }
          return;
        }
        clientSeen = true;
        cancelHandshakeTimer();
        auto peer = std::make_unique<Impl::Client>();
        peer->handle = eis_client_ref(handle);
        peer->coordinateSpace = CoordinateSpace::Logical;
        peer->allowedCapabilities = allowedCapabilities;
        peer->approved = true;
        peer->isPortal = true;
        eis_client_set_user_data(handle, peer.get());
        eis_client_connect(peer->handle);
        peer->seat = eis_client_new_seat(peer->handle, "Umbriel desktop");
        if (peer->seat == nullptr) {
          client = std::move(peer);
          closeInternal(true);
          return;
        }
        eis_seat_set_user_data(peer->seat, peer.get());
        for (const auto capability : kCapabilities) {
          if ((allowedCapabilities & static_cast<uint32_t>(capability)) != 0) {
            eis_seat_configure_capability(peer->seat, capability);
          }
        }
        eis_seat_add(peer->seat);
        client = std::move(peer);
        return;
      }
      if (client == nullptr || handle != client->handle || closed || owner == nullptr) {
        return;
      }
      if (type == EIS_EVENT_SEAT_BIND) {
        uint32_t requested = 0;
        for (const auto capability : kCapabilities) {
          if (eis_event_seat_has_capability(event, capability)) {
            requested |= static_cast<uint32_t>(capability);
          }
        }
        client->capabilities = clampEiCapabilities(requested, client->allowedCapabilities);
        owner->rebuild(*client, true, true, true, &closed);
        return;
      }
      owner->handleDeviceEvent(*client, event);
    }
  };

  EisInput::Impl::~Impl() {
    shuttingDown = true;
    if (updateSource != nullptr) {
      wl_event_source_remove(updateSource);
      updateSource = nullptr;
    }
    auto portals = portalEndpoints;
    for (const auto& portal : portals) {
      portal->closeInternal(true);
    }
    portalEndpoints.clear();
    stopXwaylandTransport(false);
  }

  bool EisInput::Impl::startXwaylandTransport() {
    if (shuttingDown || host.loop == nullptr) {
      return false;
    }
    if (xwaylandContext != nullptr && socketFd >= 0 && xwaylandEventSource != nullptr) {
      return true;
    }
    stopXwaylandTransport(false);
    xwaylandContext = eis_new(this);
    const int result = xwaylandContext == nullptr ? -ENOMEM : eis_setup_backend_fd(xwaylandContext);
    if (result != 0) {
      kLog.error("failed to create input emulation backend: {}", std::strerror(-result));
      if (xwaylandContext != nullptr) {
        eis_unref(xwaylandContext);
        xwaylandContext = nullptr;
      }
      return false;
    }
    socket = std::make_unique<EisSocket>(
        host.loop, [this](pid_t pid) { return !sessionLocked() && authenticate && authenticate(pid); },
        [this] { return xwaylandContext != nullptr ? eis_backend_fd_add_client(xwaylandContext) : -1; }
    );
    socketFd = socket->fd();
    if (socketFd < 0) {
      stopXwaylandTransport(false);
      return false;
    }
    xwaylandEventSource = wl_event_loop_add_fd(
        host.loop, eis_get_fd(xwaylandContext), WL_EVENT_READABLE,
        [](int, uint32_t, void* data) -> int {
          static_cast<Impl*>(data)->dispatchXwayland();
          return 0;
        },
        this
    );
    if (xwaylandEventSource == nullptr) {
      kLog.error("failed to watch input emulation events");
      stopXwaylandTransport(false);
      return false;
    }
    return true;
  }

  void EisInput::Impl::stopXwaylandTransport(bool notifyPending) {
    if (xwaylandEventSource != nullptr) {
      wl_event_source_remove(xwaylandEventSource);
      xwaylandEventSource = nullptr;
    }
    std::vector<uint64_t> pending;
    if (notifyPending && !shuttingDown) {
      for (const auto& client : xwaylandClients) {
        if (!client->approved) {
          pending.push_back(client->id);
        }
      }
    }
    xwaylandClients.clear();
    socket.reset();
    socketFd = -1;
    if (xwaylandContext != nullptr) {
      eis_unref(xwaylandContext);
      xwaylandContext = nullptr;
    }
    if (notifyPending && cancelled && !shuttingDown) {
      for (const uint64_t id : pending) {
        cancelled(id);
      }
    }
  }

  void EisInput::Impl::requestXwaylandClient(eis_client* handle) {
    const char* name = eis_client_get_name(handle);
    if (sessionLocked() || !eis_client_is_sender(handle) || name == nullptr || *name == '\0' || !authorize) {
      eis_client_disconnect(handle);
      return;
    }
    auto client = std::make_unique<Client>();
    client->id = ++nextId;
    client->handle = eis_client_ref(handle);
    client->coordinateSpace = CoordinateSpace::Xwayland;
    client->allowedCapabilities = kEiSupportedCapabilities;
    eis_client_set_user_data(handle, client.get());
    const uint64_t id = client->id;
    xwaylandClients.push_back(std::move(client));
    authorize(id, name);
  }

  void EisInput::Impl::approveXwaylandClient(uint64_t id, bool allowed) {
    auto found = std::ranges::find_if(xwaylandClients, [id](const auto& client) { return client->id == id; });
    if (found == xwaylandClients.end() || (*found)->approved) {
      return;
    }
    Client& client = **found;
    if (!allowed || sessionLocked()) {
      xwaylandClients.erase(found);
      return;
    }
    client.approved = true;
    eis_client_connect(client.handle);
    client.seat = eis_client_new_seat(client.handle, "Umbriel desktop");
    if (client.seat == nullptr) {
      xwaylandClients.erase(found);
      return;
    }
    eis_seat_set_user_data(client.seat, &client);
    for (const auto capability : kCapabilities) {
      eis_seat_configure_capability(client.seat, capability);
    }
    eis_seat_add(client.seat);
  }

  bool EisInput::Impl::configureKeyboard(Device& device) {
    wlr_keyboard* source = host.sourceKeyboard ? host.sourceKeyboard() : nullptr;
    const XkbNames fallback = host.fallbackXkbNames ? host.fallbackXkbNames() : XkbNames{};
    if (!device.keyboard.initialize(source, fallback)) {
      return false;
    }
    wlr_keyboard* keyboard = device.keyboard.wlr();
    eis_keymap* keymap =
        eis_device_new_keymap(device.handle, EIS_KEYMAP_TYPE_XKB, keyboard->keymap_fd, keyboard->keymap_size);
    if (keymap == nullptr) {
      return false;
    }
    eis_keymap_add(keymap);
    eis_keymap_unref(keymap);
    if (host.addKeyboard) {
      host.addKeyboard(&keyboard->base);
    }
    return true;
  }

  void EisInput::Impl::createDevice(Client& client, eis_device_capability capability) {
    if (client.seat == nullptr) {
      return;
    }
    auto device = std::make_unique<Device>(this);
    device->handle = eis_seat_new_device(client.seat);
    if (device->handle == nullptr) {
      return;
    }
    eis_device_set_user_data(device->handle, device.get());
    eis_device_configure_type(device->handle, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_capability(device->handle, capability);
    device->capabilities = static_cast<uint32_t>(capability);
    if (capability == EIS_DEVICE_CAP_KEYBOARD) {
      eis_device_configure_name(device->handle, "Umbriel keyboard");
      if (!configureKeyboard(*device)) {
        kLog.error("failed to configure input emulation keyboard");
        return;
      }
    } else {
      device->absolute = capability == EIS_DEVICE_CAP_POINTER_ABSOLUTE;
      eis_device_configure_name(device->handle, device->absolute ? "Umbriel absolute pointer" : "Umbriel pointer");
      for (const auto extra : {EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL}) {
        if ((client.capabilities & static_cast<uint32_t>(extra)) != 0) {
          eis_device_configure_capability(device->handle, extra);
          device->capabilities |= static_cast<uint32_t>(extra);
        }
      }
      if (device->absolute) {
        if (client.coordinateSpace == CoordinateSpace::Logical) {
          const std::vector<LogicalOutputBox> outputs =
              host.logicalOutputs ? host.logicalOutputs() : std::vector<LogicalOutputBox>{};
          const std::optional<EisLogicalLayout> snapshot = buildEisLogicalLayout(outputs);
          if (!snapshot || !snapshot->valid()) {
            return;
          }
          for (const EisLogicalRegion& region : snapshot->regions) {
            eis_region* eisRegion = eis_device_new_region(device->handle);
            if (eisRegion == nullptr) {
              return;
            }
            eis_region_set_offset(eisRegion, region.offsetX, region.offsetY);
            eis_region_set_size(eisRegion, region.width, region.height);
            eis_region_set_physical_scale(eisRegion, region.physicalScale);
            if (!region.mappingId.empty()) {
              eis_region_set_mapping_id(eisRegion, region.mappingId.c_str());
            }
            eis_region_add(eisRegion);
            eis_region_unref(eisRegion);
          }
          device->logicalLayout = *snapshot;
          device->layoutGeneration = layoutGeneration;
        } else {
          const LayoutBox layout = host.layoutBox ? host.layoutBox() : LayoutBox{};
          if (layout.width <= 0 || layout.height <= 0) {
            return;
          }
          const std::vector<XwaylandRegionInfo> regions =
              host.xwaylandRegions ? host.xwaylandRegions() : std::vector<XwaylandRegionInfo>{};
          for (const XwaylandRegionInfo& mapped : regions) {
            eis_region* region = eis_device_new_region(device->handle);
            if (region == nullptr) {
              return;
            }
            eis_region_set_offset(region, mapped.offsetX, mapped.offsetY);
            eis_region_set_size(region, mapped.width, mapped.height);
            eis_region_set_physical_scale(region, 1.0);
            if (!mapped.mappingId.empty()) {
              eis_region_set_mapping_id(region, mapped.mappingId.c_str());
            }
            eis_region_add(region);
            eis_region_unref(region);
          }
        }
      }
      device->pointer.initialize();
      if (host.addPointer) {
        host.addPointer(&device->pointer.wlr()->base);
      }
    }
    eis_device_add(device->handle);
    device->advertised = true;
    eis_device_resume(device->handle);
    client.devices.push_back(std::move(device));
  }

  void EisInput::Impl::rebuild(Client& client, bool keyboard, bool absolute, bool pointer, const bool* abortFlag) {
    // Extract devices to remove before destroying any of them so a reentrant release callback
    // during ~Device() never sees a moved-from null slot inside client.devices.
    std::vector<std::unique_ptr<Device>> removed;
    std::vector<std::unique_ptr<Device>> kept;
    kept.reserve(client.devices.size());
    for (auto& device : client.devices) {
      const bool drop = device->keyboard.initialized() ? keyboard : (device->absolute ? absolute : pointer);
      if (drop) {
        removed.push_back(std::move(device));
      } else {
        kept.push_back(std::move(device));
      }
    }
    client.devices = std::move(kept);
    removed.clear();
    if (shuttingDown || (abortFlag != nullptr && *abortFlag)) {
      return;
    }
    for (const auto capability : {EIS_DEVICE_CAP_POINTER, EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_KEYBOARD}) {
      if (shuttingDown || (abortFlag != nullptr && *abortFlag)) {
        return;
      }
      const bool replace = capability == EIS_DEVICE_CAP_KEYBOARD
          ? keyboard
          : (capability == EIS_DEVICE_CAP_POINTER_ABSOLUTE ? absolute : pointer);
      if (replace && (client.capabilities & static_cast<uint32_t>(capability)) != 0) {
        createDevice(client, capability);
      }
    }
  }

  void EisInput::Impl::scheduleUpdate(bool keyboard, bool absolute) {
    updateKeyboards = updateKeyboards || keyboard;
    updateAbsolute = updateAbsolute || absolute;
    if (updateSource != nullptr || shuttingDown || host.loop == nullptr) {
      return;
    }
    // A config or output action can run inside a native input notification. Rebuild after that signal returns.
    updateSource = wl_event_loop_add_idle(
        host.loop,
        [](void* data) {
          auto* self = static_cast<Impl*>(data);
          self->updateSource = nullptr;
          if (self->shuttingDown) {
            return;
          }
          const bool rebuildKeyboards = std::exchange(self->updateKeyboards, false);
          const bool rebuildAbsolute = std::exchange(self->updateAbsolute, false);
          for (const auto& client : self->xwaylandClients) {
            if (client->approved) {
              self->rebuild(*client, rebuildKeyboards, rebuildAbsolute, false);
            }
          }
          auto portals = self->portalEndpoints;
          for (const auto& portal : portals) {
            if (self->shuttingDown || portal->closed || portal->client == nullptr || !portal->client->approved) {
              continue;
            }
            ++portal->guardDepth;
            self->rebuild(*portal->client, rebuildKeyboards, rebuildAbsolute, false, &portal->closed);
            --portal->guardDepth;
            if (portal->guardDepth == 0 && portal->closed) {
              portal->finishTeardown();
            }
          }
        },
        this
    );
  }

  void EisInput::Impl::dispatchXwayland() {
    if (xwaylandContext == nullptr) {
      return;
    }
    eis_dispatch(xwaylandContext);
    while (xwaylandContext != nullptr) {
      eis_event* event = eis_get_event(xwaylandContext);
      if (event == nullptr) {
        break;
      }
      handleXwaylandEvent(event);
      eis_event_unref(event);
    }
  }

  void EisInput::Impl::handleDeviceEvent(Client& client, eis_event* event) {
    const auto type = eis_event_get_type(event);
    eis_device* eisDevice = eis_event_get_device(event);
    auto* device = eisDevice == nullptr ? nullptr : static_cast<Device*>(eis_device_get_user_data(eisDevice));
    if (device == nullptr) {
      return;
    }
    if (type == EIS_EVENT_DEVICE_CLOSED) {
      std::unique_ptr<Device> removed;
      for (auto it = client.devices.begin(); it != client.devices.end(); ++it) {
        if (it->get() == device) {
          removed = std::move(*it);
          client.devices.erase(it);
          break;
        }
      }
      return;
    }
    if (type == EIS_EVENT_DEVICE_STOP_EMULATING) {
      device->release(shuttingDown);
      return;
    }
    if (type == EIS_EVENT_DEVICE_START_EMULATING) {
      device->release(shuttingDown);
      device->emulating = true;
      return;
    }
    if (sessionLocked()) {
      return;
    }
    // An authorized client must not answer another request's confirmation.
    if (confirmationVisible()) {
      const bool emulating = device->emulating;
      device->release(shuttingDown);
      device->emulating = emulating;
      return;
    }
    if (!device->emulating) {
      return;
    }
    switch (type) {
    case EIS_EVENT_FRAME:
      device->frame();
      break;
    case EIS_EVENT_POINTER_MOTION: {
      if ((device->capabilities & kEiCapPointer) == 0 || device->absolute) {
        break;
      }
      double dx = eis_event_pointer_get_dx(event);
      double dy = eis_event_pointer_get_dy(event);
      if (client.coordinateSpace == CoordinateSpace::Logical) {
        const std::optional<LogicalDelta> delta = mapEiRelativeLogical(dx, dy);
        if (!delta) {
          break;
        }
        device->pointer.motion(delta->dx, delta->dy);
      } else {
        if (!std::isfinite(dx) || !std::isfinite(dy)) {
          break;
        }
        const double scale = host.xwaylandRelativeScale ? host.xwaylandRelativeScale() : 1.0;
        if (std::isfinite(scale) && scale > 0.0) {
          dx /= scale;
          dy /= scale;
        }
        device->pointer.motion(dx, dy);
      }
      break;
    }
    case EIS_EVENT_POINTER_MOTION_ABSOLUTE: {
      if ((device->capabilities & kEiCapPointerAbsolute) == 0 || !device->absolute) {
        break;
      }
      const double x = eis_event_pointer_get_absolute_x(event);
      const double y = eis_event_pointer_get_absolute_y(event);
      if (client.coordinateSpace == CoordinateSpace::Logical) {
        if (!device->logicalLayout || device->layoutGeneration != layoutGeneration) {
          break;
        }
        std::optional<NormalizedPoint> normalized;
        if (host.layoutBox) {
          const LayoutBox layout = host.layoutBox();
          normalized =
              mapEiAbsoluteToNormalized(*device->logicalLayout, x, y, layout.x, layout.y, layout.width, layout.height);
        } else {
          normalized = mapEiAbsoluteToNormalized(*device->logicalLayout, x, y);
        }
        if (normalized) {
          device->pointer.motionAbsolute(normalized->x, normalized->y);
        }
      } else {
        if (host.xwaylandMapAbsolute) {
          if (const std::optional<NormalizedPoint> normalized = host.xwaylandMapAbsolute(x, y)) {
            device->pointer.motionAbsolute(normalized->x, normalized->y);
          }
        }
      }
      break;
    }
    case EIS_EVENT_BUTTON_BUTTON:
      if ((device->capabilities & kEiCapButton) == 0) {
        break;
      }
      device->pointer.button(eis_event_button_get_button(event), eis_event_button_get_is_press(event));
      break;
    case EIS_EVENT_KEYBOARD_KEY:
      if ((device->capabilities & kEiCapKeyboard) == 0) {
        break;
      }
      device->keyboard.key(eis_event_keyboard_get_key(event), eis_event_keyboard_get_key_is_press(event));
      break;
    case EIS_EVENT_SCROLL_DELTA:
      if ((device->capabilities & kEiCapScroll) == 0) {
        break;
      }
      device->pointer.accumulateScrollDelta(eis_event_scroll_get_dx(event), eis_event_scroll_get_dy(event));
      break;
    case EIS_EVENT_SCROLL_DISCRETE:
      if ((device->capabilities & kEiCapScroll) == 0) {
        break;
      }
      device->pointer.accumulateScrollDiscrete(
          eis_event_scroll_get_discrete_dx(event), eis_event_scroll_get_discrete_dy(event)
      );
      break;
    case EIS_EVENT_SCROLL_STOP:
    case EIS_EVENT_SCROLL_CANCEL:
      if ((device->capabilities & kEiCapScroll) == 0) {
        break;
      }
      device->pointer.markScrollStop(eis_event_scroll_get_stop_x(event), eis_event_scroll_get_stop_y(event));
      break;
    default:
      break;
    }
  }

  void EisInput::Impl::handleXwaylandEvent(eis_event* event) {
    const auto type = eis_event_get_type(event);
    eis_client* handle = eis_event_get_client(event);
    if (handle == nullptr) {
      return;
    }
    if (type == EIS_EVENT_CLIENT_CONNECT) {
      requestXwaylandClient(handle);
      return;
    }
    auto* client = static_cast<Client*>(eis_client_get_user_data(handle));
    if (client == nullptr) {
      return;
    }
    if (type == EIS_EVENT_CLIENT_DISCONNECT) {
      const uint64_t id = client->id;
      const bool pending = !client->approved;
      std::erase_if(xwaylandClients, [client](const auto& entry) { return entry.get() == client; });
      if (pending && cancelled) {
        cancelled(id);
      }
      return;
    }
    if (type == EIS_EVENT_SEAT_BIND) {
      uint32_t requested = 0;
      for (const auto capability : kCapabilities) {
        if (eis_event_seat_has_capability(event, capability)) {
          requested |= static_cast<uint32_t>(capability);
        }
      }
      client->capabilities = clampEiCapabilities(requested, client->allowedCapabilities);
      rebuild(*client, true, true, true);
      return;
    }
    handleDeviceEvent(*client, event);
  }

  void EisInput::Impl::detachPortal(PortalEndpoint::State* portal) {
    if (portal == nullptr) {
      return;
    }
    portal->owner = nullptr;
    std::erase_if(portalEndpoints, [portal](const auto& entry) { return entry.get() == portal; });
  }

  EisInput::PortalEndpoint::PortalEndpoint(std::shared_ptr<State> state) : m_state(std::move(state)) {}

  EisInput::PortalEndpoint::~PortalEndpoint() {
    if (m_state != nullptr) {
      m_state->closeInternal(false);
    }
  }

  EisInput::PortalEndpoint::PortalEndpoint(PortalEndpoint&& other) noexcept = default;

  EisInput::PortalEndpoint& EisInput::PortalEndpoint::operator=(PortalEndpoint&& other) noexcept {
    if (this != &other) {
      if (m_state != nullptr) {
        m_state->closeInternal(false);
      }
      m_state = std::move(other.m_state);
    }
    return *this;
  }

  bool EisInput::PortalEndpoint::active() const { return m_state != nullptr && !m_state->closed; }

  void EisInput::PortalEndpoint::close() {
    if (m_state != nullptr) {
      m_state->closeInternal(true);
    }
  }

  EisInput::EisInput(Server& server) : EisInput(makeServerHost(server)) {}
  EisInput::EisInput(Host host) : m_impl(std::make_unique<Impl>(std::move(host))) {}
  EisInput::~EisInput() = default;

  bool EisInput::startXwaylandTransport() { return m_impl->startXwaylandTransport(); }
  void EisInput::stopXwaylandTransport() { m_impl->stopXwaylandTransport(true); }
  int EisInput::socketFd() const { return m_impl->socketFd; }

  std::optional<EisInput::PortalConnection>
  EisInput::openPortal(uint32_t allowedPortalDevices, DisconnectCallback onDisconnect, int handshakeTimeoutMs) {
    if (m_impl->shuttingDown || m_impl->sessionLocked() || m_impl->host.loop == nullptr) {
      return std::nullopt;
    }
    const std::optional<uint32_t> allowedCapabilities = portalDevicesToEiCapabilities(allowedPortalDevices);
    if (!allowedCapabilities) {
      return std::nullopt;
    }
    auto state = std::make_shared<PortalEndpoint::State>();
    state->owner = m_impl.get();
    state->allowedCapabilities = *allowedCapabilities;
    state->onDisconnect = std::move(onDisconnect);
    state->context = eis_new(state.get());
    if (state->context != nullptr) {
      eis_log_set_handler(state->context, PortalEndpoint::State::onEisLog);
      eis_log_set_priority(state->context, EIS_LOG_PRIORITY_WARNING);
    }
    const int setupResult = state->context == nullptr ? -ENOMEM : eis_setup_backend_fd(state->context);
    if (setupResult != 0) {
      kLog.error("failed to create portal EI backend: {}", std::strerror(-setupResult));
      if (state->context != nullptr) {
        eis_log_set_handler(state->context, nullptr);
        eis_set_user_data(state->context, nullptr);
        eis_unref(state->context);
        state->context = nullptr;
      }
      state->tornDown = true;
      state->closed = true;
      state->owner = nullptr;
      return std::nullopt;
    }
    const int clientFd = eis_backend_fd_add_client(state->context);
    if (clientFd < 0) {
      kLog.error("failed to mint portal EI client fd: {}", std::strerror(-clientFd));
      eis_log_set_handler(state->context, nullptr);
      eis_set_user_data(state->context, nullptr);
      eis_unref(state->context);
      state->context = nullptr;
      state->tornDown = true;
      state->closed = true;
      state->owner = nullptr;
      return std::nullopt;
    }
    ensureCloexec(clientFd);
    state->eventSource = wl_event_loop_add_fd(
        m_impl->host.loop, eis_get_fd(state->context), WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR,
        [](int, uint32_t mask, void* data) -> int {
          static_cast<PortalEndpoint::State*>(data)->dispatch(mask);
          return 0;
        },
        state.get()
    );
    if (state->eventSource == nullptr) {
      kLog.error("failed to watch portal EI events");
      ::close(clientFd);
      eis_log_set_handler(state->context, nullptr);
      eis_set_user_data(state->context, nullptr);
      eis_unref(state->context);
      state->context = nullptr;
      state->tornDown = true;
      state->closed = true;
      state->owner = nullptr;
      return std::nullopt;
    }
    if (handshakeTimeoutMs > 0) {
      state->handshakeTimer = wl_event_loop_add_timer(
          m_impl->host.loop,
          [](void* data) -> int {
            auto* endpoint = static_cast<PortalEndpoint::State*>(data);
            if (!endpoint->closed && !endpoint->clientSeen) {
              kLog.warn("portal EI client did not complete handshake before deadline");
              endpoint->closeInternal(true);
            }
            return 0;
          },
          state.get()
      );
      if (state->handshakeTimer == nullptr
          || wl_event_source_timer_update(state->handshakeTimer, handshakeTimeoutMs) != 0) {
        kLog.error("failed to arm portal EI handshake timer");
        state->cancelHandshakeTimer();
        wl_event_source_remove(state->eventSource);
        state->eventSource = nullptr;
        ::close(clientFd);
        eis_log_set_handler(state->context, nullptr);
        eis_set_user_data(state->context, nullptr);
        eis_unref(state->context);
        state->context = nullptr;
        state->tornDown = true;
        state->closed = true;
        state->owner = nullptr;
        return std::nullopt;
      }
    }
    m_impl->portalEndpoints.push_back(state);
    return PortalConnection{
        .endpoint = PortalEndpoint(std::move(state)),
        .clientFd = clientFd,
    };
  }

  bool EisInput::ownsDevice(const wlr_input_device* device) const { return ownsEmulatedDevice(device); }

  void EisInput::setAuthenticate(PeerAuthentication authenticate) { m_impl->authenticate = std::move(authenticate); }
  void EisInput::setAuthorize(AuthorizationRequest authorize) { m_impl->authorize = std::move(authorize); }
  void EisInput::setAuthorizationCancelled(AuthorizationCancelled cancelled) {
    m_impl->cancelled = std::move(cancelled);
  }
  void EisInput::authorizeClient(uint64_t id, bool allowed) { m_impl->approveXwaylandClient(id, allowed); }
  void EisInput::applyConfig() { m_impl->scheduleUpdate(true, false); }
  void EisInput::updateOutputs() {
    ++m_impl->layoutGeneration;
    m_impl->scheduleUpdate(false, true);
  }

  void EisInput::updateModifiers(const wlr_keyboard_modifiers& modifiers) {
    if (m_impl->sessionLocked()) {
      return;
    }
    for (const auto& client : m_impl->xwaylandClients) {
      for (const auto& device : client->devices) {
        if (device->keyboard.initialized()) {
          device->keyboard.syncLocks(modifiers.locked, modifiers.group);
          eis_device_keyboard_send_xkb_modifiers(
              device->handle, modifiers.depressed, modifiers.latched, modifiers.locked, modifiers.group
          );
        }
      }
    }
    auto portals = m_impl->portalEndpoints;
    for (const auto& portal : portals) {
      if (portal->closed || portal->client == nullptr) {
        continue;
      }
      ++portal->guardDepth;
      for (const auto& device : portal->client->devices) {
        if (portal->closed) {
          break;
        }
        if (device != nullptr && device->keyboard.initialized()) {
          if (device->keyboard.syncLocks(modifiers.locked, modifiers.group) && !portal->closed) {
            const auto& own = device->keyboard.modifiers();
            eis_device_keyboard_send_xkb_modifiers(
                device->handle, own.depressed, own.latched, own.locked, own.group
            );
          }
        }
      }
      --portal->guardDepth;
      if (portal->guardDepth == 0 && portal->closed) {
        portal->finishTeardown();
      }
    }
  }

  void EisInput::releaseAll() {
    for (const auto& client : m_impl->xwaylandClients) {
      for (const auto& device : client->devices) {
        const bool emulating = device->emulating;
        device->release(m_impl->shuttingDown);
        device->emulating = emulating;
      }
    }
    auto portals = m_impl->portalEndpoints;
    for (const auto& portal : portals) {
      if (portal->closed || portal->client == nullptr) {
        continue;
      }
      ++portal->guardDepth;
      for (const auto& device : portal->client->devices) {
        const bool emulating = device->emulating;
        device->release(m_impl->shuttingDown);
        device->emulating = emulating;
      }
      --portal->guardDepth;
      if (portal->guardDepth == 0 && portal->closed) {
        portal->finishTeardown();
      }
    }
  }

  void EisInput::setSessionLocked(bool locked) {
    if (m_impl->locked == locked) {
      return;
    }
    m_impl->locked = locked;
    if (locked) {
      std::vector<uint64_t> pending;
      for (const auto& client : m_impl->xwaylandClients) {
        if (!client->approved) {
          pending.push_back(client->id);
        }
      }
      std::erase_if(m_impl->xwaylandClients, [](const auto& client) { return !client->approved; });
      if (m_impl->cancelled) {
        for (const uint64_t id : pending) {
          m_impl->cancelled(id);
        }
      }
      // Release held input but leave devices resumed: pausing makes Xwayland queue XTest events and replay them after
      // unlock. handleDeviceEvent discards them while locked instead.
      for (const auto& client : m_impl->xwaylandClients) {
        for (const auto& device : client->devices) {
          const bool emulating = device->emulating;
          device->release(m_impl->shuttingDown);
          device->emulating = emulating;
        }
      }
      auto portals = m_impl->portalEndpoints;
      for (const auto& portal : portals) {
        if (portal->closed || portal->client == nullptr) {
          continue;
        }
        ++portal->guardDepth;
        for (const auto& device : portal->client->devices) {
          const bool emulating = device->emulating;
          device->release(m_impl->shuttingDown);
          device->emulating = emulating;
        }
        --portal->guardDepth;
        if (portal->guardDepth == 0 && portal->closed) {
          portal->finishTeardown();
        }
      }
    }
  }

} // namespace umbriel
