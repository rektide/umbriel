#pragma once

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>
#include <xkbcommon/xkbcommon.h>

namespace umbriel {

  struct KeysymModifier {
    xkb_mod_mask_t mask = 0;
    uint32_t keycode = 0; // evdev keycode (XKB keycode - 8)

    bool operator==(const KeysymModifier&) const = default;
  };

  struct KeysymLookupResult {
    uint32_t keycode = 0;                 // evdev keycode (XKB keycode - 8)
    xkb_mod_mask_t requiredMods = 0;      // momentary modifier bits needed
    std::vector<KeysymModifier> modifiers; // pure momentary modifier keys producing requiredMods
    xkb_level_index_t level = 0;

    bool operator==(const KeysymLookupResult&) const = default;
  };

  struct KeysymKeyAction {
    uint32_t keycode = 0; // evdev keycode
    bool pressed = false;

    bool operator==(const KeysymKeyAction&) const = default;
  };

  // Pure reverse-lookup of a keysym in the active layout group of an XKB keymap.
  // Finds the lowest-modifier-count (then lowest-level, then lowest-keycode) valid
  // (evdevKeycode, requiredMods) pair whose required momentary modifiers can all be
  // synthesized with pure momentary modifier keys in the keymap. Never mutates keymap.
  std::optional<KeysymLookupResult> lookupKeysym(
      xkb_keymap* keymap, xkb_layout_index_t layout, xkb_keysym_t keysym, xkb_mod_mask_t lockedMods = 0
  );

  // Tracks active legacy NotifyKeyboardKeysym holds and reference-counted overlapping
  // momentary modifier keys synthesized for them.
  class KeysymMap {
  public:
    // Resolves `keysym` against `keymap`/`layout` and computes the evdev press sequence
    // (synthesizing only missing momentary modifiers not already depressed on the device,
    // while reference-counting modifiers owned by active keysym holds).
    // Returns std::nullopt if `keysym` is unmappable or its evdev keycode is already held
    // by another active keysym.
    // Returns an empty vector if `keysym` is already pressed (duplicate-press idempotency).
    std::optional<std::vector<KeysymKeyAction>> press(
        xkb_keymap* keymap, xkb_layout_index_t layout, xkb_mod_mask_t currentDepressedMods,
        xkb_mod_mask_t currentLockedMods, xkb_keysym_t keysym
    );

    // Releases a previously pressed keysym and any owned momentary modifiers whose
    // reference count drops to zero. Returns an empty vector if `keysym` is not active.
    std::vector<KeysymKeyAction> release(xkb_keysym_t keysym);

    // Releases all active keysyms (target keys first, then owned momentary modifiers)
    // and clears all tracked state. Call before keymap rebuild, confirmation dialog,
    // EIS handoff, or session teardown.
    std::vector<KeysymKeyAction> releaseAll();

    // Discards tracked state without returning release actions (e.g. compositor shutdown).
    void clear();

    bool empty() const { return m_active.empty() && m_modRefCounts.empty(); }
    bool isActive(xkb_keysym_t keysym) const { return m_active.contains(keysym); }
    uint32_t modifierRefCount(uint32_t modKeycode) const;

  private:
    struct ActiveKeysym {
      uint32_t keycode = 0;
      std::vector<uint32_t> ownedModKeycodes;
    };

    std::unordered_map<xkb_keysym_t, ActiveKeysym> m_active;
    std::vector<xkb_keysym_t> m_activeOrder;
    std::unordered_map<uint32_t, uint32_t> m_modRefCounts;
    std::vector<uint32_t> m_modOrder;
  };

} // namespace umbriel
