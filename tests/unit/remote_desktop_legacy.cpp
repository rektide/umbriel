#include "input/remote_desktop_legacy.h"

#include "check.h"
#include "input/keyboard_layout.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <linux/input-event-codes.h>
#include <memory>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

extern "C" {
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
}

using namespace umbriel;

namespace {

  struct KeyEvent {
    uint32_t keycode = 0;
    bool pressed = false;
  };

  struct ButtonEvent {
    uint32_t button = 0;
    bool pressed = false;
  };

  // Mirrors Server's Keyboard/Pointer owner: destroyed immediately when wlr_input_device.events.destroy fires,
  // so any UAF during an in-flight signal callback is caught deterministically (especially under ASan).
  struct MockDeviceOwner {
    struct Fixture* fixture = nullptr;
    wlr_input_device* device = nullptr;
    int sentinel = 0x12345678;
    bool isKeyboard = false;
    wl_listener destroy{};
    wl_listener key{};
    wl_listener modifiers{};
    wl_listener motion{};
    wl_listener button{};
    wl_listener axis{};
    wl_listener frame{};
  };

  struct Fixture {
    bool deliverAllowed = true;
    int keyboardsCreated = 0;
    int keyboardsDestroyed = 0;
    int pointersCreated = 0;
    int pointersDestroyed = 0;
    int modifierEvents = 0;
    int motionEvents = 0;
    int axisEvents = 0;
    int pointerFrames = 0;
    std::vector<KeyEvent> keys;
    std::vector<ButtonEvent> buttons;
    std::vector<std::unique_ptr<MockDeviceOwner>> owners;

    std::function<void(uint32_t, bool)> onKey;
    std::function<void()> onModifiers;
    std::function<void()> onMotion;
    std::function<void(uint32_t, bool)> onButton;
    std::function<void()> onAxis;

    std::shared_ptr<RemoteDesktopLegacyInput> legacy;

    Fixture() {
      legacy = RemoteDesktopLegacyInput::create(
          RemoteDesktopLegacyInput::Host{
              .sourceKeyboard = []() -> wlr_keyboard* { return nullptr; },
              .fallbackXkbNames = [] { return XkbNames{.layout = "us", .variant = {}, .options = {}, .model = {}}; },
              .addKeyboard = [this](wlr_input_device* device) { attachKeyboard(device); },
              .addPointer = [this](wlr_input_device* device) { attachPointer(device); },
              .canDeliver = [this] { return deliverAllowed; },
          }
      );
    }

    ~Fixture() {
      if (legacy != nullptr) {
        legacy->close(true);
        legacy.reset();
      }
      owners.clear();
    }

    void attachKeyboard(wlr_input_device* device) {
      ++keyboardsCreated;
      auto owner = std::make_unique<MockDeviceOwner>();
      owner->fixture = this;
      owner->device = device;
      owner->isKeyboard = true;
      owner->key.notify = [](wl_listener* listener, void* data) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, key);
        const auto* event = static_cast<const wlr_keyboard_key_event*>(data);
        const bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
        self->fixture->keys.push_back({event->keycode, pressed});
        if (self->fixture->onKey) {
          self->fixture->onKey(event->keycode, pressed);
        }
        // Simulate outer Keyboard::handleKey touching member fields AFTER a reentrant close callback returns.
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->modifiers.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, modifiers);
        ++self->fixture->modifierEvents;
        if (self->fixture->onModifiers) {
          self->fixture->onModifiers();
        }
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->destroy.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, destroy);
        ++self->fixture->keyboardsDestroyed;
        wl_list_remove(&self->key.link);
        wl_list_remove(&self->modifiers.link);
        wl_list_remove(&self->destroy.link);
        std::erase_if(self->fixture->owners, [self](const auto& entry) { return entry.get() == self; });
      };
      wlr_keyboard* kbd = wlr_keyboard_from_input_device(device);
      wl_signal_add(&kbd->events.key, &owner->key);
      wl_signal_add(&kbd->events.modifiers, &owner->modifiers);
      wl_signal_add(&device->events.destroy, &owner->destroy);
      owners.push_back(std::move(owner));
    }

    void attachPointer(wlr_input_device* device) {
      ++pointersCreated;
      auto owner = std::make_unique<MockDeviceOwner>();
      owner->fixture = this;
      owner->device = device;
      owner->isKeyboard = false;
      owner->motion.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, motion);
        ++self->fixture->motionEvents;
        if (self->fixture->onMotion) {
          self->fixture->onMotion();
        }
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->button.notify = [](wl_listener* listener, void* data) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, button);
        const auto* event = static_cast<const wlr_pointer_button_event*>(data);
        const bool pressed = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
        self->fixture->buttons.push_back({event->button, pressed});
        if (self->fixture->onButton) {
          self->fixture->onButton(event->button, pressed);
        }
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->axis.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, axis);
        ++self->fixture->axisEvents;
        if (self->fixture->onAxis) {
          self->fixture->onAxis();
        }
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->frame.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, frame);
        ++self->fixture->pointerFrames;
        CHECK_EQ(self->sentinel, 0x12345678);
      };
      owner->destroy.notify = [](wl_listener* listener, void*) {
        MockDeviceOwner* self = nullptr;
        self = wl_container_of(listener, self, destroy);
        ++self->fixture->pointersDestroyed;
        wl_list_remove(&self->motion.link);
        wl_list_remove(&self->button.link);
        wl_list_remove(&self->axis.link);
        wl_list_remove(&self->frame.link);
        wl_list_remove(&self->destroy.link);
        std::erase_if(self->fixture->owners, [self](const auto& entry) { return entry.get() == self; });
      };
      wlr_pointer* ptr = wlr_pointer_from_input_device(device);
      wl_signal_add(&ptr->events.motion, &owner->motion);
      wl_signal_add(&ptr->events.button, &owner->button);
      wl_signal_add(&ptr->events.axis, &owner->axis);
      wl_signal_add(&ptr->events.frame, &owner->frame);
      wl_signal_add(&device->events.destroy, &owner->destroy);
      owners.push_back(std::move(owner));
    }

    int releaseCountForKey(uint32_t code) const {
      return static_cast<int>(std::ranges::count_if(keys, [&](const KeyEvent& e) {
        return e.keycode == code && !e.pressed;
      }));
    }

    int pressCountForKey(uint32_t code) const {
      return static_cast<int>(std::ranges::count_if(keys, [&](const KeyEvent& e) {
        return e.keycode == code && e.pressed;
      }));
    }
  };

} // namespace

UMBRIEL_TEST(synchronousCloseDuringSingleKeycodeDefersTeardownAndReleasesOnce) {
  Fixture f;
  f.legacy->notifyKeycode(KEY_A, true);
  CHECK_EQ(f.keyboardsCreated, 1);
  CHECK_EQ(f.keyboardsDestroyed, 0);

  bool sawCloseInsideCallback = false;
  f.onKey = [&](uint32_t code, bool pressed) {
    if (code == KEY_F1 && pressed) {
      sawCloseInsideCallback = true;
      // Drop the external shared_ptr too to verify DispatchGuard keeps the instance alive until unwind.
      auto handle = std::move(f.legacy);
      handle->close(false);
      // Device must still be alive while the outer key handler is on the stack!
      CHECK_EQ(f.keyboardsDestroyed, 0);
    }
  };

  f.legacy->notifyKeycode(KEY_F1, true);
  CHECK(sawCloseInsideCallback);
  CHECK(f.legacy == nullptr);
  CHECK_EQ(f.keyboardsDestroyed, 1);
  CHECK_EQ(f.pressCountForKey(KEY_A), 1);
  CHECK_EQ(f.releaseCountForKey(KEY_A), 1);
  CHECK_EQ(f.pressCountForKey(KEY_F1), 1);
  CHECK_EQ(f.releaseCountForKey(KEY_F1), 1);
}

UMBRIEL_TEST(synchronousCloseDuringShiftedKeysymChordStopsBeforeTargetKeyAndReleasesOnce) {
  Fixture f;
  bool closedOnShift = false;
  f.onKey = [&](uint32_t code, bool pressed) {
    if (code == KEY_LEFTSHIFT && pressed) {
      closedOnShift = true;
      f.legacy->close(false);
      CHECK_EQ(f.keyboardsDestroyed, 0);
    }
  };

  // '!' (0x21) synthesizes [KEY_LEFTSHIFT press, KEY_1 press]. Closing on Shift must abort KEY_1!
  f.legacy->notifyKeysym(XKB_KEY_exclam, true);
  CHECK(closedOnShift);
  CHECK(!f.legacy->active());
  CHECK(!f.legacy->hasKeyboard());
  CHECK_EQ(f.keyboardsDestroyed, 1);
  CHECK_EQ(f.pressCountForKey(KEY_LEFTSHIFT), 1);
  CHECK_EQ(f.releaseCountForKey(KEY_LEFTSHIFT), 1);
  CHECK_EQ(f.pressCountForKey(KEY_1), 0);
  CHECK_EQ(f.releaseCountForKey(KEY_1), 0);

  // Subsequent calls on the closed instance are completely inert.
  f.legacy->notifyKeycode(KEY_B, true);
  CHECK_EQ(f.pressCountForKey(KEY_B), 0);
  CHECK_EQ(f.keyboardsCreated, 1);
}

UMBRIEL_TEST(synchronousCloseDuringPointerButtonMotionAndAxisDefersTeardown) {
  {
    Fixture f;
    f.legacy->notifyButton(BTN_RIGHT, true);
    CHECK_EQ(f.pointersCreated, 1);
    CHECK_EQ(f.pointersDestroyed, 0);

    bool closedOnButton = false;
    f.onButton = [&](uint32_t btn, bool pressed) {
      if (btn == BTN_LEFT && pressed) {
        closedOnButton = true;
        f.legacy->close(false);
        CHECK_EQ(f.pointersDestroyed, 0);
      }
    };

    f.legacy->notifyButton(BTN_LEFT, true);
    CHECK(closedOnButton);
    CHECK(!f.legacy->hasPointer());
    CHECK_EQ(f.pointersDestroyed, 1);
    const auto relCount = [&](uint32_t btn) {
      return std::ranges::count_if(f.buttons, [&](const ButtonEvent& e) { return e.button == btn && !e.pressed; });
    };
    CHECK_EQ(relCount(BTN_RIGHT), 1);
    CHECK_EQ(relCount(BTN_LEFT), 1);
  }

  {
    Fixture f;
    bool closedOnMotion = false;
    f.onMotion = [&] {
      closedOnMotion = true;
      f.legacy->close(false);
      CHECK_EQ(f.pointersDestroyed, 0);
    };
    f.legacy->notifyMotion(10.0, 5.0);
    CHECK(closedOnMotion);
    CHECK_EQ(f.pointersDestroyed, 1);
    // No trailing frame after synchronous close during motion.
    CHECK_EQ(f.pointerFrames, 0);
  }

  {
    Fixture f;
    bool closedOnAxis = false;
    f.onAxis = [&] {
      closedOnAxis = true;
      f.legacy->close(false);
      CHECK_EQ(f.pointersDestroyed, 0);
    };
    f.legacy->notifyAxis(0.0, 12.0, true);
    CHECK(closedOnAxis);
    CHECK_EQ(f.pointersDestroyed, 1);
    // The second stop frame must not run after close.
    CHECK_EQ(f.axisEvents, 1);
  }
}

UMBRIEL_TEST(synchronousCloseDuringModifierSyncAndKeymapRebuildDefersTeardown) {
  {
    Fixture f;
    f.legacy->notifyKeycode(KEY_A, true);
    f.legacy->notifyKeycode(KEY_A, false);
    bool closedOnMod = false;
    f.onModifiers = [&] {
      if (!closedOnMod) {
        closedOnMod = true;
        f.legacy->close(false);
        CHECK_EQ(f.keyboardsDestroyed, 0);
      }
    };
    wlr_keyboard_modifiers mods{.depressed = 0, .latched = 0, .locked = 0x2, .group = 0};
    f.legacy->syncModifiers(mods);
    CHECK(closedOnMod);
    CHECK_EQ(f.keyboardsDestroyed, 1);
  }

  {
    Fixture f;
    f.legacy->notifyKeycode(KEY_A, true);
    bool closedOnRebuildRelease = false;
    f.onKey = [&](uint32_t code, bool pressed) {
      if (code == KEY_A && !pressed && !closedOnRebuildRelease) {
        closedOnRebuildRelease = true;
        f.legacy->close(false);
        CHECK_EQ(f.keyboardsDestroyed, 0);
      }
    };
    f.legacy->rebuildKeymap();
    CHECK(closedOnRebuildRelease);
    CHECK_EQ(f.keyboardsDestroyed, 1);
    CHECK_EQ(f.releaseCountForKey(KEY_A), 1);
  }
}

UMBRIEL_TEST(reentrantReleaseAllMidChordStopsRemainingStepsAndKeepsDeviceAlive) {
  Fixture f;
  f.onKey = [&](uint32_t code, bool pressed) {
    if (code == KEY_LEFTSHIFT && pressed) {
      // Simulate a confirmation overlay opening mid-chord: delivery flips off and releaseAll runs.
      f.deliverAllowed = false;
      f.legacy->releaseAll(false);
    }
  };
  f.legacy->notifyKeysym(XKB_KEY_exclam, true);
  CHECK(f.legacy->active());
  CHECK(f.legacy->hasKeyboard());
  CHECK_EQ(f.keyboardsDestroyed, 0);
  CHECK_EQ(f.pressCountForKey(KEY_LEFTSHIFT), 1);
  CHECK_EQ(f.releaseCountForKey(KEY_LEFTSHIFT), 1);
  CHECK_EQ(f.pressCountForKey(KEY_1), 0);
}

int main() { return RUN_TESTS(); }
