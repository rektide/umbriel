#include "input/remote_desktop_legacy.h"

#include <utility>
#include <vector>

namespace umbriel {

  std::shared_ptr<RemoteDesktopLegacyInput> RemoteDesktopLegacyInput::create(Host host) {
    return std::make_shared<RemoteDesktopLegacyInput>(std::move(host));
  }

  RemoteDesktopLegacyInput::RemoteDesktopLegacyInput(Host host) : m_host(std::move(host)) {}

  RemoteDesktopLegacyInput::~RemoteDesktopLegacyInput() {
    if (m_keyboard != nullptr || m_pointer != nullptr) {
      close(true);
    }
  }

  RemoteDesktopLegacyInput::DispatchGuard::DispatchGuard(RemoteDesktopLegacyInput& target)
      : self(target.shared_from_this()) {
    ++self->m_dispatchDepth;
  }

  RemoteDesktopLegacyInput::DispatchGuard::~DispatchGuard() {
    --self->m_dispatchDepth;
    if (self->m_dispatchDepth == 0) {
      self->flushDeferred();
    }
  }

  bool RemoteDesktopLegacyInput::canDispatch() const {
    return m_active && (!m_host.canDeliver || m_host.canDeliver());
  }

  EmulatedKeyboard* RemoteDesktopLegacyInput::ensureKeyboard() {
    if (m_keyboard != nullptr && m_keyboard->initialized()) {
      return m_keyboard.get();
    }
    if (!m_active) {
      return nullptr;
    }
    auto keyboard = std::make_unique<EmulatedKeyboard>();
    wlr_keyboard* source = m_host.sourceKeyboard ? m_host.sourceKeyboard() : nullptr;
    const XkbNames fallback = m_host.fallbackXkbNames ? m_host.fallbackXkbNames() : XkbNames{};
    if (!keyboard->initialize(source, fallback, "Umbriel remote desktop keyboard")) {
      return nullptr;
    }
    EmulatedKeyboard* raw = keyboard.get();
    m_keyboard = std::move(keyboard);
    if (m_host.addKeyboard) {
      m_host.addKeyboard(&raw->wlr()->base);
    }
    return canDispatch() && m_keyboard != nullptr && m_keyboard->initialized() ? m_keyboard.get() : nullptr;
  }

  EmulatedPointer* RemoteDesktopLegacyInput::ensurePointer() {
    if (m_pointer != nullptr && m_pointer->initialized()) {
      return m_pointer.get();
    }
    if (!m_active) {
      return nullptr;
    }
    auto pointer = std::make_unique<EmulatedPointer>();
    pointer->initialize("Umbriel remote desktop pointer");
    EmulatedPointer* raw = pointer.get();
    m_pointer = std::move(pointer);
    if (m_host.addPointer) {
      m_host.addPointer(&raw->wlr()->base);
    }
    return canDispatch() && m_pointer != nullptr && m_pointer->initialized() ? m_pointer.get() : nullptr;
  }

  void RemoteDesktopLegacyInput::releaseInputNow(bool silent) {
    if (m_keyboard != nullptr && m_keyboard->initialized()) {
      if (silent) {
        m_keysymMap.clear();
      } else {
        for (const KeysymKeyAction& action : m_keysymMap.releaseAll()) {
          m_keyboard->key(action.keycode, action.pressed);
        }
      }
      m_keyboard->release(silent);
    } else {
      m_keysymMap.clear();
    }
    if (m_pointer != nullptr && m_pointer->initialized()) {
      m_pointer->release(silent);
    }
  }

  void RemoteDesktopLegacyInput::flushDeferred() {
    while (m_dispatchDepth == 0 && (m_pendingDestroy || m_pendingRelease)) {
      if (m_pendingDestroy) {
        const bool silent = m_pendingDestroySilent;
        m_pendingDestroy = false;
        m_pendingRelease = false;
        m_pendingReleaseSilent = false;
        ++m_dispatchDepth;
        releaseInputNow(silent);
        --m_dispatchDepth;
        if (m_keyboard != nullptr) {
          m_keyboard->finish(true);
          m_keyboard.reset();
        }
        if (m_pointer != nullptr) {
          m_pointer->finish(true);
          m_pointer.reset();
        }
      } else if (m_pendingRelease) {
        const bool silent = m_pendingReleaseSilent;
        m_pendingRelease = false;
        m_pendingReleaseSilent = false;
        ++m_dispatchDepth;
        releaseInputNow(silent);
        --m_dispatchDepth;
      }
    }
  }

  void RemoteDesktopLegacyInput::notifyMotion(double dx, double dy) {
    if (!canDispatch()) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedPointer* pointer = ensurePointer();
    if (pointer != nullptr && pointer->motion(dx, dy) && canDispatch()) {
      pointer->frame();
    }
  }

  void RemoteDesktopLegacyInput::notifyMotionAbsolute(double normalizedX, double normalizedY) {
    if (!canDispatch()) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedPointer* pointer = ensurePointer();
    if (pointer != nullptr && pointer->motionAbsolute(normalizedX, normalizedY) && canDispatch()) {
      pointer->frame();
    }
  }

  void RemoteDesktopLegacyInput::notifyButton(uint32_t code, bool pressed) {
    if (!canDispatch()) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedPointer* pointer = ensurePointer();
    if (pointer != nullptr && pointer->button(code, pressed) && canDispatch()) {
      pointer->frame();
    }
  }

  void RemoteDesktopLegacyInput::notifyAxis(double dx, double dy, bool finished) {
    if (!canDispatch()) {
      return;
    }
    const bool hasDelta = dx != 0.0 || dy != 0.0;
    if (!hasDelta && !finished) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedPointer* pointer = ensurePointer();
    if (pointer == nullptr) {
      return;
    }
    if (hasDelta) {
      pointer->accumulateScrollDelta(dx, dy);
      pointer->frame();
    }
    if (finished && canDispatch()) {
      pointer->markScrollStop(true, true);
      pointer->frame();
    }
  }

  void RemoteDesktopLegacyInput::notifyAxisDiscrete(bool horizontal, int32_t discrete) {
    if (!canDispatch() || discrete == 0) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedPointer* pointer = ensurePointer();
    if (pointer == nullptr) {
      return;
    }
    if (horizontal) {
      pointer->accumulateScrollDiscrete(discrete, 0);
    } else {
      pointer->accumulateScrollDiscrete(0, discrete);
    }
    pointer->frame();
  }

  void RemoteDesktopLegacyInput::notifyKeycode(uint32_t code, bool pressed) {
    if (!canDispatch()) {
      return;
    }
    DispatchGuard guard(*this);
    EmulatedKeyboard* keyboard = ensureKeyboard();
    if (keyboard != nullptr) {
      keyboard->key(code, pressed);
    }
  }

  void RemoteDesktopLegacyInput::notifyKeysym(xkb_keysym_t symbol, bool pressed) {
    if (!canDispatch() || symbol == XKB_KEY_NoSymbol) {
      return;
    }
    DispatchGuard guard(*this);
    if (!pressed) {
      if (m_keyboard == nullptr || !m_keyboard->initialized()) {
        return;
      }
      for (const KeysymKeyAction& action : m_keysymMap.release(symbol)) {
        if (!canDispatch()) {
          break;
        }
        m_keyboard->key(action.keycode, action.pressed);
      }
      return;
    }

    EmulatedKeyboard* keyboard = ensureKeyboard();
    if (keyboard == nullptr) {
      return;
    }
    wlr_keyboard* wlrKbd = keyboard->wlr();
    if (wlrKbd == nullptr || wlrKbd->keymap == nullptr) {
      return;
    }
    const xkb_layout_index_t group = wlrKbd->xkb_state != nullptr
        ? xkb_state_serialize_layout(wlrKbd->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE)
        : wlrKbd->modifiers.group;
    const auto actions =
        m_keysymMap.press(wlrKbd->keymap, group, wlrKbd->modifiers.depressed, wlrKbd->modifiers.locked, symbol);
    if (!actions || actions->empty()) {
      return;
    }
    std::vector<uint32_t> pressedByCall;
    pressedByCall.reserve(actions->size());
    bool targetPressed = false;
    for (size_t i = 0; i < actions->size(); ++i) {
      if (!canDispatch()) {
        break;
      }
      const KeysymKeyAction& action = (*actions)[i];
      const bool isTarget = i + 1 == actions->size();
      if (keyboard->key(action.keycode, action.pressed)) {
        if (action.pressed) {
          pressedByCall.push_back(action.keycode);
        }
        if (isTarget) {
          targetPressed = true;
        }
      } else if (isTarget) {
        break;
      }
    }
    if (!targetPressed) {
      (void)m_keysymMap.release(symbol);
      if (canDispatch()) {
        for (auto it = pressedByCall.rbegin(); it != pressedByCall.rend(); ++it) {
          if (!canDispatch()) {
            break;
          }
          keyboard->key(*it, false);
        }
      }
    }
  }

  void RemoteDesktopLegacyInput::rebuildKeymap() {
    if (!m_active || m_keyboard == nullptr || !m_keyboard->initialized()) {
      return;
    }
    DispatchGuard guard(*this);
    for (const KeysymKeyAction& action : m_keysymMap.releaseAll()) {
      if (!m_active) {
        return;
      }
      m_keyboard->key(action.keycode, action.pressed);
    }
    if (!m_active) {
      return;
    }
    m_keyboard->release(false);
    if (!m_active) {
      return;
    }
    wlr_keyboard* source = m_host.sourceKeyboard ? m_host.sourceKeyboard() : nullptr;
    const XkbNames fallback = m_host.fallbackXkbNames ? m_host.fallbackXkbNames() : XkbNames{};
    m_keyboard->rebuildKeymap(source, fallback);
  }

  void RemoteDesktopLegacyInput::syncModifiers(const wlr_keyboard_modifiers& modifiers) {
    if (!m_active || m_keyboard == nullptr || !m_keyboard->initialized()) {
      return;
    }
    DispatchGuard guard(*this);
    m_keyboard->syncLocks(modifiers.locked, modifiers.group);
  }

  void RemoteDesktopLegacyInput::releaseAll(bool silent) {
    if (!m_active) {
      return;
    }
    auto self = weak_from_this().lock();
    m_pendingRelease = true;
    m_pendingReleaseSilent = m_pendingReleaseSilent || silent;
    if (m_dispatchDepth == 0) {
      flushDeferred();
    }
  }

  void RemoteDesktopLegacyInput::close(bool silent) {
    auto self = weak_from_this().lock();
    const bool wasActive = m_active;
    m_active = false;
    m_host = {};
    if (wasActive || m_keyboard != nullptr || m_pointer != nullptr) {
      m_pendingDestroy = true;
      m_pendingDestroySilent = m_pendingDestroySilent || silent;
    }
    if (m_dispatchDepth == 0) {
      flushDeferred();
    }
  }

} // namespace umbriel
