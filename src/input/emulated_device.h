#pragma once

#include <cstdint>
#include <unordered_set>

extern "C" {
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer.h>
}

struct wlr_input_device;

namespace umbriel {

  struct XkbNames;

  // Virtual wlroots keyboard wrapper shared by EI (XTest and portal) and future legacy Notify* injection paths.
  // Owns keymap setup, evdev bounds, repeat filtering, held-key tracking, and release.
  class EmulatedKeyboard {
  public:
    EmulatedKeyboard() = default;
    ~EmulatedKeyboard();
    EmulatedKeyboard(const EmulatedKeyboard&) = delete;
    EmulatedKeyboard& operator=(const EmulatedKeyboard&) = delete;

    // Initializes the wlr_keyboard with the source keyboard's keymap (preserving locked/group state) or falls back
    // to compiling fallbackNames. Does not register the device on the seat; callers may export keymap_fd first.
    bool initialize(
        wlr_keyboard* source, const XkbNames& fallbackNames, const char* name = "Umbriel emulated keyboard"
    );

    bool initialized() const { return m_initialized; }
    bool isKeyPressed(uint32_t code) const { return m_keys.contains(code); }
    wlr_keyboard* wlr() { return m_initialized ? &m_keyboard : nullptr; }
    const wlr_keyboard* wlr() const { return m_initialized ? &m_keyboard : nullptr; }
    const wlr_keyboard_modifiers& modifiers() const { return m_keyboard.modifiers; }

    // Releases held keys and rebuilds this keyboard's keymap from source (or fallbackNames).
    bool rebuildKeymap(wlr_keyboard* source, const XkbNames& fallbackNames);
    // Emits a key event after checking initialization, evdev bounds, WLR_KEYBOARD_KEYS_CAP, and repeat filtering.
    bool key(uint32_t code, bool pressed);
    // Updates locked modifiers and layout group while preserving this device's own depressed/latched state.
    bool syncLocks(uint32_t locked, uint32_t group);
    // Releases all held keys. When silent is true (compositor shutdown), clears state without emitting signals.
    void release(bool silent = false);
    // Finishes the underlying wlr_keyboard (after releasing held keys unless silent).
    void finish(bool silent = false);

    static bool owns(const wlr_input_device* device);

  private:
    bool applyKeymap(wlr_keyboard* source, const XkbNames& fallbackNames);

    wlr_keyboard m_keyboard{};
    bool m_initialized = false;
    std::unordered_set<uint32_t> m_keys;
  };

  // Virtual wlroots pointer wrapper shared by EI (XTest and portal) and future legacy Notify* injection paths.
  // Owns motion, button bounds/dedup, scroll accumulation, frame emission, and held-button release.
  class EmulatedPointer {
  public:
    EmulatedPointer() = default;
    ~EmulatedPointer();
    EmulatedPointer(const EmulatedPointer&) = delete;
    EmulatedPointer& operator=(const EmulatedPointer&) = delete;

    void initialize(const char* name = "Umbriel emulated pointer");

    bool initialized() const { return m_initialized; }
    wlr_pointer* wlr() { return m_initialized ? &m_pointer : nullptr; }
    const wlr_pointer* wlr() const { return m_initialized ? &m_pointer : nullptr; }

    bool motion(double dx, double dy);
    bool motionAbsolute(double normalizedX, double normalizedY);
    bool button(uint32_t code, bool pressed);
    void accumulateScrollDelta(double dx, double dy);
    void accumulateScrollDiscrete(int32_t dx, int32_t dy);
    void markScrollStop(bool stopX, bool stopY);
    void frame();
    // Releases all held buttons, clears pending scroll accumulators, and emits a pointer frame unless silent.
    void release(bool silent = false);
    void finish(bool silent = false);

    static bool owns(const wlr_input_device* device);

  private:
    void clearScroll();

    wlr_pointer m_pointer{};
    bool m_initialized = false;
    std::unordered_set<uint32_t> m_buttons;
    double m_scrollX = 0;
    double m_scrollY = 0;
    int32_t m_discreteX = 0;
    int32_t m_discreteY = 0;
    bool m_stopX = false;
    bool m_stopY = false;
  };

  bool ownsEmulatedDevice(const wlr_input_device* device);

} // namespace umbriel
