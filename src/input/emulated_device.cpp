#include "input/emulated_device.h"

#include "input/event_time.h"
#include "input/keyboard_layout.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <linux/input-event-codes.h>

extern "C" {
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/types/wlr_input_device.h>
}

namespace umbriel {

  namespace {
    constexpr wlr_pointer_impl kPointerImpl{.name = "umbriel-eis"};
    constexpr wlr_keyboard_impl kKeyboardImpl{.name = "umbriel-eis", .led_update = nullptr};
  } // namespace

  EmulatedKeyboard::~EmulatedKeyboard() { finish(false); }

  bool EmulatedKeyboard::applyKeymap(wlr_keyboard* source, const XkbNames& fallbackNames) {
    if (source != nullptr && source->keymap != nullptr) {
      if (!wlr_keyboard_set_keymap(&m_keyboard, source->keymap)) {
        return false;
      }
      const auto& mods = source->modifiers;
      wlr_keyboard_notify_modifiers(&m_keyboard, 0, 0, mods.locked, mods.group);
      return true;
    }
    const xkb_rule_names rules{
        .rules = nullptr,
        .model = fallbackNames.model.empty() ? nullptr : fallbackNames.model.c_str(),
        .layout = fallbackNames.layout.empty() ? nullptr : fallbackNames.layout.c_str(),
        .variant = fallbackNames.variant.empty() ? nullptr : fallbackNames.variant.c_str(),
        .options = fallbackNames.options.empty() ? nullptr : fallbackNames.options.c_str(),
    };
    xkb_context* xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_keymap* keymap = xkbContext == nullptr
        ? nullptr
        : xkb_keymap_new_from_names(xkbContext, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    bool ok = false;
    if (keymap != nullptr) {
      ok = wlr_keyboard_set_keymap(&m_keyboard, keymap);
      if (ok) {
        wlr_keyboard_notify_modifiers(&m_keyboard, 0, 0, 0, 0);
      }
      xkb_keymap_unref(keymap);
    }
    if (xkbContext != nullptr) {
      xkb_context_unref(xkbContext);
    }
    return ok && m_keyboard.keymap != nullptr;
  }

  bool EmulatedKeyboard::initialize(wlr_keyboard* source, const XkbNames& fallbackNames, const char* name) {
    if (m_initialized) {
      finish(false);
    }
    wlr_keyboard_init(&m_keyboard, &kKeyboardImpl, name);
    m_initialized = true;
    if (!applyKeymap(source, fallbackNames)) {
      finish(true);
      return false;
    }
    return true;
  }

  bool EmulatedKeyboard::rebuildKeymap(wlr_keyboard* source, const XkbNames& fallbackNames) {
    if (!m_initialized) {
      return false;
    }
    release(false);
    return applyKeymap(source, fallbackNames);
  }

  bool EmulatedKeyboard::key(uint32_t code, bool pressed) {
    if (!m_initialized
        || code > KEY_MAX
        || (pressed && m_keys.size() >= WLR_KEYBOARD_KEYS_CAP)
        || (pressed ? !m_keys.insert(code).second : m_keys.erase(code) == 0)) {
      return false;
    }
    wlr_keyboard_key_event event{
        .time_msec = monotonicMsec(),
        .keycode = code,
        .update_state = true,
        .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
    };
    wlr_keyboard_notify_key(&m_keyboard, &event);
    return true;
  }

  bool EmulatedKeyboard::syncLocks(uint32_t locked, uint32_t group) {
    if (!m_initialized) {
      return false;
    }
    const auto current = m_keyboard.modifiers;
    if (current.locked == locked && current.group == group) {
      return false;
    }
    wlr_keyboard_notify_modifiers(&m_keyboard, current.depressed, current.latched, locked, group);
    return true;
  }

  void EmulatedKeyboard::release(bool silent) {
    if (silent || !m_initialized) {
      m_keys.clear();
      return;
    }
    while (!m_keys.empty()) {
      key(*m_keys.begin(), false);
    }
  }

  void EmulatedKeyboard::finish(bool silent) {
    release(silent);
    if (m_initialized) {
      wlr_keyboard_finish(&m_keyboard);
      m_initialized = false;
    }
  }

  bool EmulatedKeyboard::owns(const wlr_input_device* device) {
    return device != nullptr
        && device->type == WLR_INPUT_DEVICE_KEYBOARD
        && wlr_keyboard_from_input_device(const_cast<wlr_input_device*>(device))->impl == &kKeyboardImpl;
  }

  EmulatedPointer::~EmulatedPointer() { finish(false); }

  void EmulatedPointer::initialize(const char* name) {
    if (m_initialized) {
      finish(false);
    }
    wlr_pointer_init(&m_pointer, &kPointerImpl, name);
    m_initialized = true;
  }

  bool EmulatedPointer::motion(double dx, double dy) {
    if (!m_initialized || !std::isfinite(dx) || !std::isfinite(dy)) {
      return false;
    }
    wlr_pointer_motion_event event{
        .pointer = &m_pointer,
        .time_msec = monotonicMsec(),
        .delta_x = dx,
        .delta_y = dy,
        .unaccel_dx = dx,
        .unaccel_dy = dy,
    };
    wl_signal_emit_mutable(&m_pointer.events.motion, &event);
    return true;
  }

  bool EmulatedPointer::motionAbsolute(double normalizedX, double normalizedY) {
    if (!m_initialized || !std::isfinite(normalizedX) || !std::isfinite(normalizedY)) {
      return false;
    }
    wlr_pointer_motion_absolute_event event{
        .pointer = &m_pointer,
        .time_msec = monotonicMsec(),
        .x = normalizedX,
        .y = normalizedY,
    };
    wl_signal_emit_mutable(&m_pointer.events.motion_absolute, &event);
    return true;
  }

  bool EmulatedPointer::button(uint32_t code, bool pressed) {
    if (!m_initialized
        || code < BTN_MISC
        || code > KEY_MAX
        || (pressed && m_buttons.size() >= WLR_POINTER_BUTTONS_CAP)
        || (pressed ? !m_buttons.insert(code).second : m_buttons.erase(code) == 0)) {
      return false;
    }
    wlr_pointer_button_event event{
        .pointer = &m_pointer,
        .time_msec = monotonicMsec(),
        .button = code,
        .state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED,
    };
    wlr_pointer_notify_button(&m_pointer, &event);
    return true;
  }

  void EmulatedPointer::accumulateScrollDelta(double dx, double dy) {
    const double x = m_scrollX + dx;
    const double y = m_scrollY + dy;
    if (std::isfinite(x)) {
      m_scrollX = x;
    }
    if (std::isfinite(y)) {
      m_scrollY = y;
    }
  }

  void EmulatedPointer::accumulateScrollDiscrete(int32_t dx, int32_t dy) {
    const auto sum = [](int32_t value, int32_t delta) {
      return static_cast<int32_t>(std::clamp<int64_t>(
          static_cast<int64_t>(value) + delta, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()
      ));
    };
    m_discreteX = sum(m_discreteX, dx);
    m_discreteY = sum(m_discreteY, dy);
  }

  void EmulatedPointer::markScrollStop(bool stopX, bool stopY) {
    m_stopX = m_stopX || stopX;
    m_stopY = m_stopY || stopY;
  }

  void EmulatedPointer::frame() {
    if (m_initialized) {
      const auto axis = [this](wl_pointer_axis orientation, double delta, int32_t discrete, bool stopped) {
        if (delta == 0 && discrete == 0 && !stopped) {
          return;
        }
        wlr_pointer_axis_event event{
            .pointer = &m_pointer,
            .time_msec = monotonicMsec(),
            .source = discrete != 0 ? WL_POINTER_AXIS_SOURCE_WHEEL : WL_POINTER_AXIS_SOURCE_CONTINUOUS,
            .orientation = orientation,
            .relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
            .delta = delta != 0 ? delta : discrete * (15.0 / WLR_POINTER_AXIS_DISCRETE_STEP),
            .delta_discrete = discrete,
        };
        wl_signal_emit_mutable(&m_pointer.events.axis, &event);
      };
      axis(WL_POINTER_AXIS_HORIZONTAL_SCROLL, m_scrollX, m_discreteX, m_stopX);
      axis(WL_POINTER_AXIS_VERTICAL_SCROLL, m_scrollY, m_discreteY, m_stopY);
      wl_signal_emit_mutable(&m_pointer.events.frame, nullptr);
    }
    clearScroll();
  }

  void EmulatedPointer::release(bool silent) {
    if (silent || !m_initialized) {
      m_buttons.clear();
      clearScroll();
      return;
    }
    const bool hadState = !m_buttons.empty()
        || m_scrollX != 0
        || m_scrollY != 0
        || m_discreteX != 0
        || m_discreteY != 0
        || m_stopX
        || m_stopY;
    while (!m_buttons.empty()) {
      button(*m_buttons.begin(), false);
    }
    clearScroll();
    if (hadState) {
      wl_signal_emit_mutable(&m_pointer.events.frame, nullptr);
    }
  }

  void EmulatedPointer::finish(bool silent) {
    release(silent);
    if (m_initialized) {
      wlr_pointer_finish(&m_pointer);
      m_initialized = false;
    }
  }

  void EmulatedPointer::clearScroll() {
    m_scrollX = m_scrollY = 0;
    m_discreteX = m_discreteY = 0;
    m_stopX = m_stopY = false;
  }

  bool EmulatedPointer::owns(const wlr_input_device* device) {
    return device != nullptr
        && device->type == WLR_INPUT_DEVICE_POINTER
        && wlr_pointer_from_input_device(const_cast<wlr_input_device*>(device))->impl == &kPointerImpl;
  }

  bool ownsEmulatedDevice(const wlr_input_device* device) {
    return EmulatedKeyboard::owns(device) || EmulatedPointer::owns(device);
  }

} // namespace umbriel
