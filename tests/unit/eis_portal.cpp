#include "check.h"
#include "input/eis.h"
#include "input/keyboard_layout.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <libei.h>
#include <linux/input-event-codes.h>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>

extern "C" {
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
}

using namespace umbriel;

namespace {

  struct ObservedKey {
    uint32_t keycode = 0;
    bool pressed = false;
  };

  struct ObservedButton {
    uint32_t button = 0;
    bool pressed = false;
  };

  struct ObservedMotion {
    double dx = 0;
    double dy = 0;
  };

  struct ObservedAbsolute {
    double x = 0;
    double y = 0;
  };

  struct ObservedAxis {
    wl_pointer_axis orientation = WL_POINTER_AXIS_VERTICAL_SCROLL;
    double delta = 0;
    int32_t discrete = 0;
  };

  struct ObservedModifiers {
    uint32_t depressed = 0;
    uint32_t latched = 0;
    uint32_t locked = 0;
    uint32_t group = 0;
  };

  struct DeviceWatch {
    wlr_input_device* device = nullptr;
    wl_listener destroy{};
    wl_listener key{};
    wl_listener motion{};
    wl_listener motionAbsolute{};
    wl_listener button{};
    wl_listener axis{};
    wl_listener frame{};
    struct Fixture* fixture = nullptr;
    bool isKeyboard = false;
  };

  struct Fixture {
    wl_event_loop* loop = nullptr;
    bool locked = false;
    bool confirmation = false;
    int xwaylandAuthenticateCalls = 0;
    int xwaylandAuthorizeCalls = 0;
    int xwaylandMapCalls = 0;
    std::vector<LogicalOutputBox> outputs{
        LogicalOutputBox{.name = "DP-1", .x = -1280, .y = 0, .width = 1280, .height = 720, .scale = 1.5},
        LogicalOutputBox{.name = "HDMI-A-1", .x = 0, .y = 0, .width = 1920, .height = 1080, .scale = 1.0},
    };
    std::vector<std::unique_ptr<DeviceWatch>> watches;
    std::vector<ObservedKey> keys;
    std::vector<ObservedButton> buttons;
    std::vector<ObservedMotion> motions;
    std::vector<ObservedAbsolute> absolutes;
    std::vector<ObservedAxis> axes;
    int pointerFrames = 0;
    std::function<void(uint32_t, bool)> onKeyHook;
    std::unique_ptr<EisInput> eis;

    Fixture() {
      loop = wl_event_loop_create();
      EisInput::Host host{
          .loop = loop,
          .sessionLocked = [this] { return locked; },
          .confirmationVisible = [this] { return confirmation; },
          .sourceKeyboard = []() -> wlr_keyboard* { return nullptr; },
          .fallbackXkbNames = [] { return XkbNames{.layout = "us,de", .variant = {}, .options = {}, .model = {}}; },
          .addKeyboard = [this](wlr_input_device* device) { watchKeyboard(device); },
          .addPointer = [this](wlr_input_device* device) { watchPointer(device); },
          .logicalOutputs = [this] { return outputs; },
          .layoutBox =
              [this] {
                const auto snapshot = buildEisLogicalLayout(outputs);
                if (!snapshot) {
                  return EisInput::LayoutBox{};
                }
                return EisInput::LayoutBox{
                    .x = static_cast<int32_t>(snapshot->layoutX),
                    .y = static_cast<int32_t>(snapshot->layoutY),
                    .width = static_cast<int32_t>(snapshot->layoutWidth),
                    .height = static_cast<int32_t>(snapshot->layoutHeight),
                };
              },
          .xwaylandRegions =
              [this] {
                ++xwaylandMapCalls;
                return std::vector<EisInput::XwaylandRegionInfo>{};
              },
          .xwaylandRelativeScale =
              [this] {
                ++xwaylandMapCalls;
                return 2.0;
              },
          .xwaylandMapAbsolute = [this](double, double) -> std::optional<NormalizedPoint> {
            ++xwaylandMapCalls;
            return std::nullopt;
          },
      };
      eis = std::make_unique<EisInput>(std::move(host));
      eis->setAuthenticate([this](pid_t) {
        ++xwaylandAuthenticateCalls;
        return false;
      });
      eis->setAuthorize([this](uint64_t, std::string_view) { ++xwaylandAuthorizeCalls; });
    }

    ~Fixture() {
      eis.reset();
      watches.clear();
      if (loop != nullptr) {
        wl_event_loop_destroy(loop);
      }
    }

    void watchKeyboard(wlr_input_device* device) {
      CHECK(eis->ownsDevice(device));
      auto watch = std::make_unique<DeviceWatch>();
      watch->device = device;
      watch->fixture = this;
      watch->isKeyboard = true;
      watch->key.notify = [](wl_listener* listener, void* data) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, key);
        const auto* event = static_cast<const wlr_keyboard_key_event*>(data);
        const bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
        self->fixture->keys.push_back({event->keycode, pressed});
        if (self->fixture->onKeyHook) {
          self->fixture->onKeyHook(event->keycode, pressed);
        }
      };
      watch->destroy.notify = [](wl_listener* listener, void*) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, destroy);
        wl_list_remove(&self->key.link);
        wl_list_remove(&self->destroy.link);
        std::erase_if(self->fixture->watches, [self](const auto& item) { return item.get() == self; });
      };
      wlr_keyboard* keyboard = wlr_keyboard_from_input_device(device);
      wl_signal_add(&keyboard->events.key, &watch->key);
      wl_signal_add(&device->events.destroy, &watch->destroy);
      watches.push_back(std::move(watch));
    }

    void watchPointer(wlr_input_device* device) {
      CHECK(eis->ownsDevice(device));
      auto watch = std::make_unique<DeviceWatch>();
      watch->device = device;
      watch->fixture = this;
      watch->isKeyboard = false;
      watch->motion.notify = [](wl_listener* listener, void* data) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, motion);
        const auto* event = static_cast<const wlr_pointer_motion_event*>(data);
        self->fixture->motions.push_back({event->delta_x, event->delta_y});
      };
      watch->motionAbsolute.notify = [](wl_listener* listener, void* data) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, motionAbsolute);
        const auto* event = static_cast<const wlr_pointer_motion_absolute_event*>(data);
        self->fixture->absolutes.push_back({event->x, event->y});
      };
      watch->button.notify = [](wl_listener* listener, void* data) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, button);
        const auto* event = static_cast<const wlr_pointer_button_event*>(data);
        self->fixture->buttons.push_back({event->button, event->state == WL_POINTER_BUTTON_STATE_PRESSED});
      };
      watch->axis.notify = [](wl_listener* listener, void* data) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, axis);
        const auto* event = static_cast<const wlr_pointer_axis_event*>(data);
        self->fixture->axes.push_back({event->orientation, event->delta, event->delta_discrete});
      };
      watch->frame.notify = [](wl_listener* listener, void*) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, frame);
        ++self->fixture->pointerFrames;
      };
      watch->destroy.notify = [](wl_listener* listener, void*) {
        DeviceWatch* self = nullptr;
        self = wl_container_of(listener, self, destroy);
        wl_list_remove(&self->motion.link);
        wl_list_remove(&self->motionAbsolute.link);
        wl_list_remove(&self->button.link);
        wl_list_remove(&self->axis.link);
        wl_list_remove(&self->frame.link);
        wl_list_remove(&self->destroy.link);
        std::erase_if(self->fixture->watches, [self](const auto& item) { return item.get() == self; });
      };
      wlr_pointer* pointer = wlr_pointer_from_input_device(device);
      wl_signal_add(&pointer->events.motion, &watch->motion);
      wl_signal_add(&pointer->events.motion_absolute, &watch->motionAbsolute);
      wl_signal_add(&pointer->events.button, &watch->button);
      wl_signal_add(&pointer->events.axis, &watch->axis);
      wl_signal_add(&pointer->events.frame, &watch->frame);
      wl_signal_add(&device->events.destroy, &watch->destroy);
      watches.push_back(std::move(watch));
    }

    struct EiRegionInfo {
      std::string mappingId;
      uint32_t x = 0;
      uint32_t y = 0;
      uint32_t width = 0;
      uint32_t height = 0;
      double scale = 1.0;
    };

    struct EiClient {
      ei* context = nullptr;
      ei_seat* seat = nullptr;
      int setupResult = 0;
      bool connected = false;
      bool disconnected = false;
      int seatsAdded = 0;
      int devicesAdded = 0;
      int devicesRemoved = 0;
      std::vector<ei_device*> devices;
      std::vector<ObservedModifiers> modifierEvents;

      EiClient(bool sender, const char* name, int fd) {
        context = sender ? ei_new_sender(this) : ei_new_receiver(this);
        if (context == nullptr) {
          setupResult = -ENOMEM;
          if (fd >= 0) {
            close(fd);
          }
          return;
        }
        if (name != nullptr) {
          ei_configure_name(context, name);
        }
        setupResult = ei_setup_backend_fd(context, fd);
        if (setupResult != 0) {
          close(fd);
          ei_unref(context);
          context = nullptr;
        }
      }

      ~EiClient() {
        for (ei_device* dev : devices) {
          ei_device_unref(dev);
        }
        devices.clear();
        if (seat != nullptr) {
          ei_seat_unref(seat);
          seat = nullptr;
        }
        if (context != nullptr) {
          ei_unref(context);
          context = nullptr;
        }
      }

      EiClient(const EiClient&) = delete;
      EiClient& operator=(const EiClient&) = delete;

      void pump() {
        if (context == nullptr) {
          return;
        }
        ei_dispatch(context);
        while (ei_event* event = ei_get_event(context)) {
          switch (ei_event_get_type(event)) {
          case EI_EVENT_CONNECT:
            connected = true;
            break;
          case EI_EVENT_DISCONNECT:
            disconnected = true;
            break;
          case EI_EVENT_SEAT_ADDED:
            if (seat != nullptr) {
              ei_seat_unref(seat);
            }
            seat = ei_seat_ref(ei_event_get_seat(event));
            ++seatsAdded;
            break;
          case EI_EVENT_SEAT_REMOVED:
            if (seat == ei_event_get_seat(event)) {
              ei_seat_unref(seat);
              seat = nullptr;
            }
            break;
          case EI_EVENT_DEVICE_ADDED:
            devices.push_back(ei_device_ref(ei_event_get_device(event)));
            ++devicesAdded;
            break;
          case EI_EVENT_DEVICE_REMOVED: {
            ei_device* dev = ei_event_get_device(event);
            auto it = std::ranges::find(devices, dev);
            if (it != devices.end()) {
              ei_device_unref(*it);
              devices.erase(it);
            }
            ++devicesRemoved;
            break;
          }
          case EI_EVENT_KEYBOARD_MODIFIERS:
            modifierEvents.push_back(
                ObservedModifiers{
                    .depressed = ei_event_keyboard_get_xkb_mods_depressed(event),
                    .latched = ei_event_keyboard_get_xkb_mods_latched(event),
                    .locked = ei_event_keyboard_get_xkb_mods_locked(event),
                    .group = ei_event_keyboard_get_xkb_group(event),
                }
            );
            break;
          default:
            break;
          }
          ei_event_unref(event);
        }
      }

      ei_device* findDevice(ei_device_capability cap) const {
        for (ei_device* dev : devices) {
          if (ei_device_has_capability(dev, cap)) {
            return dev;
          }
        }
        return nullptr;
      }

      static std::vector<EiRegionInfo> regionsOf(ei_device* dev) {
        std::vector<EiRegionInfo> result;
        for (size_t i = 0;; ++i) {
          ei_region* region = ei_device_get_region(dev, i);
          if (region == nullptr) {
            break;
          }
          const char* id = ei_region_get_mapping_id(region);
          result.push_back(
              EiRegionInfo{
                  .mappingId = id != nullptr ? id : "",
                  .x = ei_region_get_x(region),
                  .y = ei_region_get_y(region),
                  .width = ei_region_get_width(region),
                  .height = ei_region_get_height(region),
                  .scale = ei_region_get_physical_scale(region),
              }
          );
        }
        return result;
      }
    };

    template <typename Predicate>
    bool pumpUntil(std::initializer_list<EiClient*> clients, Predicate predicate, int timeoutMs = 2000) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
      while (std::chrono::steady_clock::now() < deadline) {
        for (EiClient* client : clients) {
          client->pump();
        }
        if (predicate()) {
          return true;
        }
        wl_event_loop_dispatch(loop, 2);
        for (EiClient* client : clients) {
          client->pump();
        }
        if (predicate()) {
          return true;
        }
      }
      return predicate();
    }
  };

} // namespace

UMBRIEL_TEST(openPortalRejectsInvalidMasksAndLockedSession) {
  Fixture f;
  CHECK_EQ(f.eis->socketFd(), -1);
  CHECK(!f.eis->openPortal(0).has_value());
  CHECK(!f.eis->openPortal(kPortalDeviceTouch).has_value());
  CHECK(!f.eis->openPortal(kPortalDeviceKeyboard | kPortalDeviceTouch).has_value());
  CHECK(!f.eis->openPortal(7U).has_value());
  CHECK(!f.eis->openPortal(8U).has_value());

  f.locked = true;
  CHECK(!f.eis->openPortal(kPortalDeviceKeyboard | kPortalDevicePointer).has_value());
}

UMBRIEL_TEST(reverseOrderHandshakeWithIdenticalNamesPreservesPerEndpointPolicyAndLogicalCoordinates) {
  Fixture f;
  auto connKeyboard = f.eis->openPortal(kPortalDeviceKeyboard);
  auto connPointer = f.eis->openPortal(kPortalDevicePointer);
  CHECK(connKeyboard.has_value());
  CHECK(connPointer.has_value());
  if (!connKeyboard || !connPointer) {
    return;
  }

  // Handshake pointer endpoint FIRST, then keyboard endpoint SECOND, both with identical name "voxl".
  Fixture::EiClient pointerClient(true, "voxl", connPointer->clientFd);
  CHECK(f.pumpUntil({&pointerClient}, [&] { return pointerClient.seat != nullptr; }));
  CHECK(pointerClient.connected);
  CHECK(!ei_seat_has_capability(pointerClient.seat, EI_DEVICE_CAP_KEYBOARD));
  CHECK(ei_seat_has_capability(pointerClient.seat, EI_DEVICE_CAP_POINTER));
  CHECK(ei_seat_has_capability(pointerClient.seat, EI_DEVICE_CAP_POINTER_ABSOLUTE));
  CHECK(ei_seat_has_capability(pointerClient.seat, EI_DEVICE_CAP_BUTTON));
  CHECK(ei_seat_has_capability(pointerClient.seat, EI_DEVICE_CAP_SCROLL));

  ei_seat_bind_capabilities(
      pointerClient.seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON,
      EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_TOUCH, nullptr
  );
  CHECK(f.pumpUntil({&pointerClient}, [&] { return pointerClient.devices.size() == 2U; }));
  CHECK(pointerClient.findDevice(EI_DEVICE_CAP_KEYBOARD) == nullptr);
  ei_device* rel = pointerClient.findDevice(EI_DEVICE_CAP_POINTER);
  ei_device* abs = pointerClient.findDevice(EI_DEVICE_CAP_POINTER_ABSOLUTE);
  CHECK(rel != nullptr);
  CHECK(abs != nullptr);
  if (rel == nullptr || abs == nullptr) {
    return;
  }

  // Verify advertised regions match the worked test vector.
  const auto regions = Fixture::EiClient::regionsOf(abs);
  CHECK_EQ(regions.size(), 2U);
  if (regions.size() == 2U) {
    CHECK_EQ(regions[0].mappingId, "DP-1");
    CHECK_EQ(regions[0].x, 0U);
    CHECK_EQ(regions[0].y, 0U);
    CHECK_EQ(regions[0].width, 1280U);
    CHECK_EQ(regions[0].height, 720U);
    CHECK_NEAR(regions[0].scale, 1.5, 1e-6);

    CHECK_EQ(regions[1].mappingId, "HDMI-A-1");
    CHECK_EQ(regions[1].x, 1280U);
    CHECK_EQ(regions[1].y, 0U);
    CHECK_EQ(regions[1].width, 1920U);
    CHECK_EQ(regions[1].height, 1080U);
    CHECK_NEAR(regions[1].scale, 1.0, 1e-6);
  }

  // Now handshake the keyboard endpoint SECOND with the exact same name "voxl".
  Fixture::EiClient keyboardClient(true, "voxl", connKeyboard->clientFd);
  CHECK(f.pumpUntil({&keyboardClient, &pointerClient}, [&] { return keyboardClient.seat != nullptr; }));
  CHECK(ei_seat_has_capability(keyboardClient.seat, EI_DEVICE_CAP_KEYBOARD));
  CHECK(!ei_seat_has_capability(keyboardClient.seat, EI_DEVICE_CAP_POINTER));
  ei_seat_bind_capabilities(
      keyboardClient.seat, EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
      EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, nullptr
  );
  CHECK(f.pumpUntil({&keyboardClient, &pointerClient}, [&] { return keyboardClient.devices.size() == 1U; }));
  ei_device* kbd = keyboardClient.findDevice(EI_DEVICE_CAP_KEYBOARD);
  CHECK(kbd != nullptr);
  CHECK(keyboardClient.findDevice(EI_DEVICE_CAP_POINTER) == nullptr);
  if (kbd == nullptr) {
    return;
  }

  // Neither endpoint touches XTest authentication, authorization, or Xwayland coordinate helpers.
  CHECK_EQ(f.xwaylandAuthenticateCalls, 0);
  CHECK_EQ(f.xwaylandAuthorizeCalls, 0);
  CHECK_EQ(f.xwaylandMapCalls, 0);

  // Send logical relative motion (+15, -5) -> must NOT divide by Xwayland scale.
  ei_device_start_emulating(rel, 1);
  ei_device_pointer_motion(rel, 15.0, -5.0);
  ei_device_frame(rel, ei_now(pointerClient.context));

  // Send absolute motion to DP-1 center (640, 360) and hole (640, 900).
  ei_device_start_emulating(abs, 1);
  ei_device_pointer_motion_absolute(abs, 640.0, 360.0);
  ei_device_pointer_motion_absolute(abs, 640.0, 900.0); // hole -> must be rejected
  ei_device_frame(abs, ei_now(pointerClient.context));

  // Send keyboard press/release on keyboard endpoint.
  ei_device_start_emulating(kbd, 1);
  ei_device_keyboard_key(kbd, KEY_A, true);
  ei_device_keyboard_key(kbd, KEY_A, false);
  ei_device_frame(kbd, ei_now(keyboardClient.context));

  CHECK(f.pumpUntil({&keyboardClient, &pointerClient}, [&] {
    return f.motions.size() == 1U && f.absolutes.size() == 1U && f.keys.size() == 2U;
  }));
  CHECK_EQ(f.xwaylandMapCalls, 0);
  CHECK_NEAR(f.motions[0].dx, 15.0, 1e-6);
  CHECK_NEAR(f.motions[0].dy, -5.0, 1e-6);
  CHECK_EQ(f.absolutes.size(), 1U); // hole (640, 900) was dropped
  CHECK_NEAR(f.absolutes[0].x, 0.2, 1e-6);
  CHECK_NEAR(f.absolutes[0].y, 1.0 / 3.0, 1e-6);
  CHECK_EQ(f.keys[0].keycode, static_cast<uint32_t>(KEY_A));
  CHECK(f.keys[0].pressed);
  CHECK_EQ(f.keys[1].keycode, static_cast<uint32_t>(KEY_A));
  CHECK(!f.keys[1].pressed);
}

UMBRIEL_TEST(rebindReleasesHeldButtonsAndClampsCapabilities) {
  Fixture f;
  auto conn = f.eis->openPortal(kPortalDevicePointer);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "rebind-client", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));

  ei_seat_bind_capabilities(
      client.seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
      nullptr
  );
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 2U; }));
  ei_device* rel = client.findDevice(EI_DEVICE_CAP_POINTER);
  CHECK(rel != nullptr);
  if (rel == nullptr) {
    return;
  }
  CHECK(ei_device_has_capability(rel, EI_DEVICE_CAP_BUTTON));
  CHECK(ei_device_has_capability(rel, EI_DEVICE_CAP_SCROLL));

  // Press BTN_LEFT and hold it, then unbind BUTTON, SCROLL, POINTER_ABSOLUTE.
  ei_device_start_emulating(rel, 1);
  ei_device_button_button(rel, BTN_LEFT, true);
  ei_device_frame(rel, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.buttons.size() == 1U; }));

  ei_seat_unbind_capabilities(
      client.seat, EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, nullptr
  );
  CHECK(f.pumpUntil({&client}, [&] { return client.devicesRemoved == 2 && client.devicesAdded == 3; }));
  CHECK_EQ(client.devices.size(), 1U);
  CHECK(client.findDevice(EI_DEVICE_CAP_POINTER_ABSOLUTE) == nullptr);
  ei_device* rebound = client.findDevice(EI_DEVICE_CAP_POINTER);
  CHECK(rebound != nullptr);
  if (rebound != nullptr) {
    CHECK(!ei_device_has_capability(rebound, EI_DEVICE_CAP_BUTTON));
    CHECK(!ei_device_has_capability(rebound, EI_DEVICE_CAP_SCROLL));
  }
  // Held BTN_LEFT was released when the old device was torn down on rebind.
  CHECK_EQ(f.buttons.size(), 2U);
  CHECK_EQ(f.buttons[1].button, static_cast<uint32_t>(BTN_LEFT));
  CHECK(!f.buttons[1].pressed);
}

UMBRIEL_TEST(receiverClientIsRejectedAndNotifiesDisconnectOnce) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard | kPortalDevicePointer, [&] { ++disconnects; });
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient receiver(false, "bad-receiver", conn->clientFd);
  CHECK(f.pumpUntil({&receiver}, [&] { return receiver.disconnected && disconnects == 1; }));
  CHECK_EQ(receiver.seatsAdded, 0);
  CHECK(receiver.seat == nullptr);
  CHECK_EQ(receiver.devicesAdded, 0);
  CHECK(receiver.devices.empty());
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);

  // Closing again is idempotent and does not fire onDisconnect a second time.
  conn->endpoint.close();
  CHECK_EQ(disconnects, 1);
}

UMBRIEL_TEST(revokeBeforeClientConnectTearsDownCleanly) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects; });
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  // Case 1: revoke BEFORE any libei client sets up the FD. The server end of the socketpair closes immediately.
  conn->endpoint.close();
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);

  pollfd pfd{.fd = conn->clientFd, .events = POLLIN | POLLOUT, .revents = 0};
  CHECK(poll(&pfd, 1, 0) >= 0);
  CHECK((pfd.revents & POLLHUP) != 0);

  Fixture::EiClient lateClient(true, "late-sender", conn->clientFd);
  wl_event_loop_dispatch(f.loop, 5);
  lateClient.pump();
  CHECK(!lateClient.connected);
  CHECK_EQ(lateClient.seatsAdded, 0);
  CHECK_EQ(lateClient.devicesAdded, 0);
  CHECK_EQ(disconnects, 1);

  // Case 2: client starts handshake on the FD, then server revokes BEFORE dispatching EIS_EVENT_CLIENT_CONNECT.
  int disconnects2 = 0;
  auto conn2 = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects2; });
  CHECK(conn2.has_value());
  if (!conn2) {
    return;
  }
  Fixture::EiClient earlyClient(true, "early-sender", conn2->clientFd);
  CHECK_EQ(earlyClient.setupResult, 0);
  conn2->endpoint.close();
  CHECK(!conn2->endpoint.active());
  CHECK_EQ(disconnects2, 1);
  CHECK(f.pumpUntil({&earlyClient}, [&] { return earlyClient.disconnected; }));
  CHECK_EQ(earlyClient.seatsAdded, 0);
  CHECK_EQ(earlyClient.devicesAdded, 0);
}

UMBRIEL_TEST(reentrantRevokeInsideDispatchReleasesHeldStateAndIgnoresQueuedInput) {
  Fixture f;
  int disconnects = 0;
  std::optional<EisInput::PortalConnection> conn =
      f.eis->openPortal(kPortalDeviceKeyboard | kPortalDevicePointer, [&] { ++disconnects; });
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "reentrant-revoke", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_BUTTON, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 2U; }));
  ei_device* kbd = client.findDevice(EI_DEVICE_CAP_KEYBOARD);
  ei_device* ptr = client.findDevice(EI_DEVICE_CAP_POINTER);
  CHECK(kbd != nullptr);
  CHECK(ptr != nullptr);
  if (kbd == nullptr || ptr == nullptr) {
    return;
  }

  // Hold KEY_A and BTN_LEFT first.
  ei_device_start_emulating(kbd, 1);
  ei_device_start_emulating(ptr, 1);
  ei_device_keyboard_key(kbd, KEY_A, true);
  ei_device_frame(kbd, ei_now(client.context));
  ei_device_button_button(ptr, BTN_LEFT, true);
  ei_device_frame(ptr, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.keys.size() == 1U && f.buttons.size() == 1U; }));

  // Trigger endpoint revocation synchronously inside wlr_keyboard_notify_key when KEY_B is pressed.
  f.onKeyHook = [&](uint32_t keycode, bool pressed) {
    if (keycode == KEY_B && pressed) {
      conn->endpoint.close();
    }
  };

  // Send KEY_B (triggers revoke) followed immediately by KEY_C in the same dispatch batch.
  ei_device_keyboard_key(kbd, KEY_B, true);
  ei_device_keyboard_key(kbd, KEY_C, true);
  ei_device_frame(kbd, ei_now(client.context));

  CHECK(f.pumpUntil({&client}, [&] { return client.disconnected && disconnects == 1; }));
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);

  // KEY_C must have been ignored after synchronous inertness; KEY_A, KEY_B, and BTN_LEFT must all be released.
  const bool sawKeyC = std::ranges::any_of(f.keys, [](const ObservedKey& k) { return k.keycode == KEY_C; });
  CHECK(!sawKeyC);
  const auto releasedCount = [&](uint32_t code) {
    return std::ranges::count_if(f.keys, [&](const ObservedKey& k) { return k.keycode == code && !k.pressed; });
  };
  CHECK_EQ(releasedCount(KEY_A), 1);
  CHECK_EQ(releasedCount(KEY_B), 1);
  CHECK_EQ(f.buttons.size(), 2U);
  CHECK_EQ(f.buttons[1].button, static_cast<uint32_t>(BTN_LEFT));
  CHECK(!f.buttons[1].pressed);
}

UMBRIEL_TEST(portalUpdateModifiersSyncsLocksAndGroupWithoutLeakingPhysicalDepressedState) {
  Fixture f;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "mods-client", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 1U; }));

  // Physical user presses Shift/Ctrl without changing locked/group -> portal peer receives nothing.
  wlr_keyboard_modifiers physicalDepressed{.depressed = 0x5, .latched = 0x1, .locked = 0, .group = 0};
  f.eis->updateModifiers(physicalDepressed);
  wl_event_loop_dispatch(f.loop, 5);
  client.pump();
  CHECK(client.modifierEvents.empty());

  // CapsLock/group changes while physical Shift is held -> portal peer receives locked/group with its own depressed=0.
  wlr_keyboard_modifiers lockChanged{.depressed = 0x5, .latched = 0x1, .locked = 0x2, .group = 1};
  f.eis->updateModifiers(lockChanged);
  CHECK(f.pumpUntil({&client}, [&] { return client.modifierEvents.size() == 1U; }));
  if (!client.modifierEvents.empty()) {
    CHECK_EQ(client.modifierEvents[0].depressed, 0U);
    CHECK_EQ(client.modifierEvents[0].latched, 0U);
    CHECK_EQ(client.modifierEvents[0].locked, 0x2U);
    CHECK_EQ(client.modifierEvents[0].group, 1U);
  }
}

UMBRIEL_TEST(updateOutputsImmediatelyInvalidatesStaleAbsoluteDispatchAndSkipsEmptyLayout) {
  Fixture f;
  auto conn = f.eis->openPortal(kPortalDevicePointer);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "outputs-client", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 2U; }));
  ei_device* oldAbs = client.findDevice(EI_DEVICE_CAP_POINTER_ABSOLUTE);
  CHECK(oldAbs != nullptr);
  if (oldAbs == nullptr) {
    return;
  }
  ei_device_start_emulating(oldAbs, 1);

  // Change layout and call updateOutputs(): old absolute device must stop accepting events immediately,
  // before the idle rebuild even runs.
  f.outputs = {
      LogicalOutputBox{.name = "DP-9", .x = 0, .y = 0, .width = 1000, .height = 500, .scale = 2.0},
  };
  f.eis->updateOutputs();
  ei_device_pointer_motion_absolute(oldAbs, 640.0, 360.0);
  ei_device_frame(oldAbs, ei_now(client.context));

  // Wait for the idle rebuild to remove oldAbs and advertise the new absolute device.
  CHECK(f.pumpUntil({&client}, [&] { return client.devicesRemoved == 1 && client.devicesAdded == 3; }));
  // The stale event sent on oldAbs must have been discarded.
  CHECK(f.absolutes.empty());

  ei_device* newAbs = client.findDevice(EI_DEVICE_CAP_POINTER_ABSOLUTE);
  CHECK(newAbs != nullptr);
  if (newAbs == nullptr) {
    return;
  }
  const auto regions = Fixture::EiClient::regionsOf(newAbs);
  CHECK_EQ(regions.size(), 1U);
  if (regions.size() == 1U) {
    CHECK_EQ(regions[0].mappingId, "DP-9");
    CHECK_EQ(regions[0].width, 1000U);
    CHECK_EQ(regions[0].height, 500U);
    CHECK_NEAR(regions[0].scale, 2.0, 1e-6);
  }

  ei_device_start_emulating(newAbs, 2);
  ei_device_pointer_motion_absolute(newAbs, 250.0, 250.0);
  ei_device_frame(newAbs, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.absolutes.size() == 1U; }));
  CHECK_NEAR(f.absolutes[0].x, 0.25, 1e-6);
  CHECK_NEAR(f.absolutes[0].y, 0.5, 1e-6);

  // Empty output layout removes absolute device and does not advertise a new one; relative pointer survives.
  f.outputs.clear();
  f.eis->updateOutputs();
  CHECK(f.pumpUntil({&client}, [&] { return client.devicesRemoved == 2; }));
  CHECK(client.findDevice(EI_DEVICE_CAP_POINTER_ABSOLUTE) == nullptr);
  CHECK(client.findDevice(EI_DEVICE_CAP_POINTER) != nullptr);
}

UMBRIEL_TEST(xwaylandTransportLifecycleIsIndependentOfPortalEndpoints) {
  Fixture f;
  CHECK_EQ(f.eis->socketFd(), -1);
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "wayland-only-portal", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 1U; }));

  // Starting and stopping Xwayland transport must not disturb live portal endpoints.
  CHECK(f.eis->startXwaylandTransport());
  CHECK(f.eis->socketFd() >= 0);
  f.eis->stopXwaylandTransport();
  CHECK_EQ(f.eis->socketFd(), -1);
  CHECK(conn->endpoint.active());

  ei_device* kbd = client.findDevice(EI_DEVICE_CAP_KEYBOARD);
  CHECK(kbd != nullptr);
  if (kbd == nullptr) {
    return;
  }
  ei_device_start_emulating(kbd, 1);
  ei_device_keyboard_key(kbd, KEY_Z, true);
  ei_device_frame(kbd, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.keys.size() == 1U; }));
  CHECK_EQ(f.keys[0].keycode, static_cast<uint32_t>(KEY_Z));
  CHECK(f.keys[0].pressed);
}

UMBRIEL_TEST(idleRebuildReentrantCloseDefersEndpointTeardownCleanly) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard | kPortalDevicePointer, [&] { ++disconnects; });
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  Fixture::EiClient client(true, "idle-rebuild-close", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_BUTTON, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 2U; }));
  ei_device* kbd = client.findDevice(EI_DEVICE_CAP_KEYBOARD);
  ei_device* ptr = client.findDevice(EI_DEVICE_CAP_POINTER);
  CHECK(kbd != nullptr && ptr != nullptr);
  if (kbd == nullptr || ptr == nullptr) {
    return;
  }

  // Hold KEY_A and BTN_LEFT on the portal devices.
  ei_device_start_emulating(kbd, 1);
  ei_device_start_emulating(ptr, 1);
  ei_device_keyboard_key(kbd, KEY_A, true);
  ei_device_frame(kbd, ei_now(client.context));
  ei_device_button_button(ptr, BTN_LEFT, true);
  ei_device_frame(ptr, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.keys.size() == 1U && f.buttons.size() == 1U; }));

  // Close the endpoint synchronously from the release emitted during ~Device() in idle applyConfig() rebuild!
  f.onKeyHook = [&](uint32_t code, bool pressed) {
    if (code == KEY_A && !pressed) {
      conn->endpoint.close();
    }
  };
  f.eis->applyConfig();
  CHECK(f.pumpUntil({&client}, [&] { return client.disconnected && disconnects == 1; }));
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);
  // Both KEY_A and BTN_LEFT must be released cleanly, and no replacement keyboard should be added.
  const auto releasedA =
      std::ranges::count_if(f.keys, [](const ObservedKey& k) { return k.keycode == KEY_A && !k.pressed; });
  CHECK_EQ(releasedA, 1);
  CHECK_EQ(f.buttons.size(), 2U);
  CHECK(!f.buttons[1].pressed);
}

UMBRIEL_TEST(earlyFdCloseWithoutLibeiFiresDisconnectPromptly) {
  Fixture f;
  // Case 1: immediate close without reading libeis's initial handshake_version message (ECONNRESET path).
  {
    int disconnects = 0;
    auto conn = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects; }, 10000);
    CHECK(conn.has_value());
    if (!conn) {
      return;
    }
    const auto start = std::chrono::steady_clock::now();
    ::close(conn->clientFd);
    CHECK(f.pumpUntil({}, [&] { return disconnects == 1; }, 500));
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    CHECK(elapsedMs < 500);
    CHECK(!conn->endpoint.active());
    CHECK_EQ(disconnects, 1);
    conn->endpoint.close();
    CHECK_EQ(disconnects, 1);
  }

  // Case 2: peer drains handshake_version then closes cleanly (EOF path).
  {
    int disconnects = 0;
    auto conn = f.eis->openPortal(kPortalDevicePointer, [&] { ++disconnects; }, 10000);
    CHECK(conn.has_value());
    if (!conn) {
      return;
    }
    pollfd pfd{.fd = conn->clientFd, .events = POLLIN, .revents = 0};
    if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN) != 0) {
      char buf[256];
      (void)::read(conn->clientFd, buf, sizeof(buf));
    }
    ::close(conn->clientFd);
    CHECK(f.pumpUntil({}, [&] { return disconnects == 1; }, 500));
    CHECK(!conn->endpoint.active());
    CHECK_EQ(disconnects, 1);
  }
}

UMBRIEL_TEST(silentPeerClosesWhenHandshakeDeadlineExpires) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects; }, 50);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  // Keep clientFd open without initializing libei -> handshake timer must tear it down cleanly.
  CHECK(f.pumpUntil({}, [&] { return disconnects == 1; }, 1000));
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);

  pollfd pfd{.fd = conn->clientFd, .events = POLLIN | POLLOUT, .revents = 0};
  CHECK(poll(&pfd, 1, 0) >= 0);
  CHECK((pfd.revents & POLLHUP) != 0);
  ::close(conn->clientFd);
  conn->endpoint.close();
  CHECK_EQ(disconnects, 1);
}

UMBRIEL_TEST(delayedSuccessfulConnectCancelsHandshakeTimerAndDeliversInputAfterDeadline) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects; }, 120);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  // Wait ~25ms before connecting (well inside the 120ms deadline).
  const auto waitStart = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(25)) {
    wl_event_loop_dispatch(f.loop, 5);
  }
  CHECK(conn->endpoint.active());
  CHECK_EQ(disconnects, 0);

  Fixture::EiClient client(true, "delayed-sender", conn->clientFd);
  CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
  ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, nullptr);
  CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 1U; }));

  // Keep pumping past the original 120ms deadline (to 180ms) to verify the timer was cancelled.
  while (std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(180)) {
    wl_event_loop_dispatch(f.loop, 10);
    client.pump();
  }
  CHECK(conn->endpoint.active());
  CHECK(!client.disconnected);
  CHECK_EQ(disconnects, 0);

  // Input still works after the original deadline would have elapsed!
  ei_device* kbd = client.findDevice(EI_DEVICE_CAP_KEYBOARD);
  CHECK(kbd != nullptr);
  if (kbd == nullptr) {
    return;
  }
  ei_device_start_emulating(kbd, 1);
  ei_device_keyboard_key(kbd, KEY_Q, true);
  ei_device_keyboard_key(kbd, KEY_Q, false);
  ei_device_frame(kbd, ei_now(client.context));
  CHECK(f.pumpUntil({&client}, [&] { return f.keys.size() == 2U; }));
  CHECK_EQ(f.keys[0].keycode, static_cast<uint32_t>(KEY_Q));
  CHECK(f.keys[0].pressed);
  CHECK(!f.keys[1].pressed);
}

UMBRIEL_TEST(normalConnectAndClientDisconnectNotifiesOnce) {
  Fixture f;
  int disconnects = 0;
  auto conn = f.eis->openPortal(kPortalDeviceKeyboard, [&] { ++disconnects; }, 200);
  CHECK(conn.has_value());
  if (!conn) {
    return;
  }

  {
    Fixture::EiClient client(true, "normal-disconnect", conn->clientFd);
    CHECK(f.pumpUntil({&client}, [&] { return client.seat != nullptr; }));
    ei_seat_bind_capabilities(client.seat, EI_DEVICE_CAP_KEYBOARD, nullptr);
    CHECK(f.pumpUntil({&client}, [&] { return client.devices.size() == 1U; }));
    CHECK(conn->endpoint.active());
    CHECK_EQ(disconnects, 0);
    // Destroy EiClient -> closes client side cleanly.
  }

  CHECK(f.pumpUntil({}, [&] { return disconnects == 1; }, 500));
  CHECK(!conn->endpoint.active());
  CHECK_EQ(disconnects, 1);
  conn->endpoint.close();
  CHECK_EQ(disconnects, 1);
}

int main() { return RUN_TESTS(); }
