#pragma once

#include "input/emulated_device.h"
#include "input/keyboard_layout.h"
#include "input/keysym_map.h"

#include <cstdint>
#include <functional>
#include <memory>

struct wlr_input_device;
struct wlr_keyboard;
struct wlr_keyboard_modifiers;

namespace umbriel {

  // Owns a RemoteDesktop session's legacy EmulatedKeyboard / EmulatedPointer and KeysymMap,
  // deferring release, finish, and destruction whenever a synchronous wlroots notification
  // callback reentrantly closes or releases the session.
  class RemoteDesktopLegacyInput : public std::enable_shared_from_this<RemoteDesktopLegacyInput> {
  public:
    struct Host {
      std::function<wlr_keyboard*()> sourceKeyboard;
      std::function<XkbNames()> fallbackXkbNames;
      std::function<void(wlr_input_device*)> addKeyboard;
      std::function<void(wlr_input_device*)> addPointer;
      std::function<bool()> canDeliver;
    };

    static std::shared_ptr<RemoteDesktopLegacyInput> create(Host host);

    explicit RemoteDesktopLegacyInput(Host host);
    ~RemoteDesktopLegacyInput();
    RemoteDesktopLegacyInput(const RemoteDesktopLegacyInput&) = delete;
    RemoteDesktopLegacyInput& operator=(const RemoteDesktopLegacyInput&) = delete;

    bool active() const { return m_active; }
    bool hasKeyboard() const { return m_keyboard != nullptr && m_keyboard->initialized(); }
    bool hasPointer() const { return m_pointer != nullptr && m_pointer->initialized(); }
    int dispatchDepth() const { return m_dispatchDepth; }

    void notifyMotion(double dx, double dy);
    void notifyMotionAbsolute(double normalizedX, double normalizedY);
    void notifyButton(uint32_t code, bool pressed);
    void notifyAxis(double dx, double dy, bool finished);
    void notifyAxisDiscrete(bool horizontal, int32_t discrete);
    void notifyKeycode(uint32_t code, bool pressed);
    void notifyKeysym(xkb_keysym_t symbol, bool pressed);

    void rebuildKeymap();
    void syncModifiers(const wlr_keyboard_modifiers& modifiers);
    void releaseAll(bool silent);
    void close(bool silent);

  private:
    struct DispatchGuard {
      std::shared_ptr<RemoteDesktopLegacyInput> self;
      explicit DispatchGuard(RemoteDesktopLegacyInput& target);
      ~DispatchGuard();
      DispatchGuard(const DispatchGuard&) = delete;
      DispatchGuard& operator=(const DispatchGuard&) = delete;
    };

    bool canDispatch() const;
    EmulatedKeyboard* ensureKeyboard();
    EmulatedPointer* ensurePointer();
    void releaseInputNow(bool silent);
    void flushDeferred();

    Host m_host;
    std::unique_ptr<EmulatedKeyboard> m_keyboard;
    std::unique_ptr<EmulatedPointer> m_pointer;
    KeysymMap m_keysymMap;
    int m_dispatchDepth = 0;
    bool m_active = true;
    bool m_pendingRelease = false;
    bool m_pendingReleaseSilent = false;
    bool m_pendingDestroy = false;
    bool m_pendingDestroySilent = false;
  };

} // namespace umbriel
