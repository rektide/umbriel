#include "input/keysym_map.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <linux/input-event-codes.h>
#include <memory>
#include <utility>

namespace umbriel {

  namespace {

    constexpr uint32_t kXkbKeycodeOffset = 8;

    struct XkbStateDeleter {
      void operator()(xkb_state* state) const { xkb_state_unref(state); }
    };
    using XkbStatePtr = std::unique_ptr<xkb_state, XkbStateDeleter>;

    bool isCandidateModifierKeysym(xkb_keysym_t sym) {
      return (sym >= XKB_KEY_Shift_L && sym <= XKB_KEY_Hyper_R)
          || sym == XKB_KEY_ISO_Level3_Shift
          || sym == XKB_KEY_ISO_Level5_Shift
          || sym == XKB_KEY_Mode_switch;
    }

    // Finds one pure momentary modifier evdev keycode per modifier bit (0..31) in `keymap`
    // for `layout`, preferring canonical physical modifier keys over XKB virtual aliases.
    std::array<std::optional<uint32_t>, 32> discoverMomentaryModKeys(
        xkb_keymap* keymap, xkb_layout_index_t layout, xkb_state* probeState
    ) {
      std::array<std::optional<uint32_t>, 32> modKeyForBit{};
      const xkb_keycode_t minKey = xkb_keymap_min_keycode(keymap);
      const xkb_keycode_t maxKey = xkb_keymap_max_keycode(keymap);

      const auto probe = [&](uint32_t evdevKey) {
        if (evdevKey > KEY_MAX) {
          return;
        }
        const xkb_keycode_t xkbKey = evdevKey + kXkbKeycodeOffset;
        if (xkbKey < minKey || xkbKey > maxKey) {
          return;
        }
        xkb_state_update_mask(probeState, 0, 0, 0, 0, 0, layout);
        xkb_state_update_key(probeState, xkbKey, XKB_KEY_DOWN);
        const xkb_mod_mask_t depressed = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_DEPRESSED);
        const xkb_mod_mask_t latched = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_LATCHED);
        const xkb_mod_mask_t locked = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_LOCKED);
        const xkb_layout_index_t effectiveLayout =
            xkb_state_serialize_layout(probeState, XKB_STATE_LAYOUT_EFFECTIVE);
        xkb_state_update_key(probeState, xkbKey, XKB_KEY_UP);
        const xkb_mod_mask_t afterDepressed = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_DEPRESSED);
        const xkb_mod_mask_t afterLatched = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_LATCHED);
        const xkb_mod_mask_t afterLocked = xkb_state_serialize_mods(probeState, XKB_STATE_MODS_LOCKED);

        if (depressed == 0
            || !std::has_single_bit(depressed)
            || latched != 0
            || locked != 0
            || effectiveLayout != layout
            || afterDepressed != 0
            || afterLatched != 0
            || afterLocked != 0) {
          return;
        }
        const unsigned bit = static_cast<unsigned>(std::countr_zero(depressed));
        if (bit < modKeyForBit.size() && !modKeyForBit[bit].has_value()) {
          modKeyForBit[bit] = evdevKey;
        }
      };

      constexpr std::array<uint32_t, 8> kPreferredModKeys{
          KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTCTRL, KEY_RIGHTCTRL,
          KEY_LEFTALT,   KEY_RIGHTALT,   KEY_LEFTMETA, KEY_RIGHTMETA,
      };
      for (const uint32_t evdevKey : kPreferredModKeys) {
        probe(evdevKey);
      }

      for (xkb_keycode_t xkbKey = minKey; xkbKey <= maxKey; ++xkbKey) {
        if (xkbKey < kXkbKeycodeOffset) {
          continue;
        }
        const uint32_t evdevKey = xkbKey - kXkbKeycodeOffset;
        if (evdevKey > KEY_MAX) {
          break;
        }
        if (std::ranges::contains(kPreferredModKeys, evdevKey)) {
          continue;
        }
        bool worthProbing = xkb_keymap_key_repeats(keymap, xkbKey) == 0;
        if (!worthProbing && xkb_keymap_num_levels_for_key(keymap, xkbKey, layout) > 0) {
          const xkb_keysym_t* syms = nullptr;
          const int count = xkb_keymap_key_get_syms_by_level(keymap, xkbKey, layout, 0, &syms);
          worthProbing = count == 1 && syms != nullptr && isCandidateModifierKeysym(syms[0]);
        }
        if (worthProbing) {
          probe(evdevKey);
        }
      }

      return modKeyForBit;
    }

    bool verifyCandidate(
        xkb_state* verifyState, xkb_layout_index_t layout, xkb_mod_mask_t lockedMods, xkb_keycode_t xkbKey,
        const std::vector<KeysymModifier>& modifiers, xkb_keysym_t expectedKeysym
    ) {
      xkb_state_update_mask(verifyState, 0, 0, lockedMods, 0, 0, layout);
      for (const KeysymModifier& mod : modifiers) {
        xkb_state_update_key(verifyState, mod.keycode + kXkbKeycodeOffset, XKB_KEY_DOWN);
      }
      const xkb_keysym_t produced = xkb_state_key_get_one_sym(verifyState, xkbKey);
      for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) {
        xkb_state_update_key(verifyState, it->keycode + kXkbKeycodeOffset, XKB_KEY_UP);
      }
      return produced == expectedKeysym;
    }

    bool betterCandidate(const KeysymLookupResult& candidate, const std::optional<KeysymLookupResult>& current) {
      if (!current.has_value()) {
        return true;
      }
      const int candidateMods = std::popcount(candidate.requiredMods);
      const int currentMods = std::popcount(current->requiredMods);
      if (candidateMods != currentMods) {
        return candidateMods < currentMods;
      }
      if (candidate.level != current->level) {
        return candidate.level < current->level;
      }
      return candidate.keycode < current->keycode;
    }

  } // namespace

  std::optional<KeysymLookupResult> lookupKeysym(
      xkb_keymap* keymap, xkb_layout_index_t layout, xkb_keysym_t keysym, xkb_mod_mask_t lockedMods
  ) {
    if (keymap == nullptr || keysym == XKB_KEY_NoSymbol || layout >= xkb_keymap_num_layouts(keymap)) {
      return std::nullopt;
    }

    XkbStatePtr scratchState(xkb_state_new(keymap));
    if (scratchState == nullptr) {
      return std::nullopt;
    }

    const auto modKeyForBit = discoverMomentaryModKeys(keymap, layout, scratchState.get());
    const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap, XKB_MOD_NAME_SHIFT);
    const xkb_keycode_t minKey = xkb_keymap_min_keycode(keymap);
    const xkb_keycode_t maxKey = xkb_keymap_max_keycode(keymap);

    std::optional<KeysymLookupResult> best;
    std::array<xkb_mod_mask_t, 64> masks{};

    const auto tryNeededMods = [&](xkb_keycode_t xkbKey, uint32_t evdevKey, xkb_level_index_t level,
                                   xkb_mod_mask_t neededMods) {
      std::vector<KeysymModifier> modifiers;
      xkb_mod_mask_t remaining = neededMods;
      while (remaining != 0) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(remaining));
        const xkb_mod_mask_t bitMask = xkb_mod_mask_t{1} << bit;
        remaining &= ~bitMask;
        if (bit >= modKeyForBit.size() || !modKeyForBit[bit].has_value() || *modKeyForBit[bit] == evdevKey) {
          return false;
        }
        modifiers.push_back(KeysymModifier{.mask = bitMask, .keycode = *modKeyForBit[bit]});
      }
      KeysymLookupResult candidate{
          .keycode = evdevKey,
          .requiredMods = neededMods,
          .modifiers = std::move(modifiers),
          .level = level,
      };
      if (!betterCandidate(candidate, best)) {
        return false;
      }
      if (!verifyCandidate(scratchState.get(), layout, lockedMods, xkbKey, candidate.modifiers, keysym)) {
        return false;
      }
      best = std::move(candidate);
      return true;
    };

    for (xkb_keycode_t xkbKey = minKey; xkbKey <= maxKey; ++xkbKey) {
      if (xkbKey < kXkbKeycodeOffset) {
        continue;
      }
      const uint32_t evdevKey = xkbKey - kXkbKeycodeOffset;
      if (evdevKey > KEY_MAX) {
        break;
      }
      if (xkb_keymap_num_layouts_for_key(keymap, xkbKey) == 0) {
        continue;
      }
      const xkb_level_index_t numLevels = xkb_keymap_num_levels_for_key(keymap, xkbKey, layout);
      for (xkb_level_index_t level = 0; level < numLevels; ++level) {
        const xkb_keysym_t* syms = nullptr;
        const int count = xkb_keymap_key_get_syms_by_level(keymap, xkbKey, layout, level, &syms);
        if (count != 1 || syms == nullptr || syms[0] != keysym) {
          continue;
        }
        const size_t maskCount =
            xkb_keymap_key_get_mods_for_level(keymap, xkbKey, layout, level, masks.data(), masks.size());
        for (size_t i = 0; i < maskCount; ++i) {
          const xkb_mod_mask_t neededMods = masks[i] & ~lockedMods;
          if (tryNeededMods(xkbKey, evdevKey, level, neededMods)) {
            if (best->requiredMods == 0 && best->level == 0) {
              return best;
            }
          } else if (lockedMods != 0 && shiftMask != 0 && (neededMods & shiftMask) == 0) {
            // libxkbcommon omits implicit Shift+Lock -> Level 0 fallthroughs from
            // xkb_keymap_key_get_mods_for_level; try adding Shift when a lock is active.
            (void)tryNeededMods(xkbKey, evdevKey, level, neededMods | shiftMask);
          }
        }
      }
    }

    return best;
  }

  std::optional<std::vector<KeysymKeyAction>> KeysymMap::press(
      xkb_keymap* keymap, xkb_layout_index_t layout, xkb_mod_mask_t currentDepressedMods,
      xkb_mod_mask_t currentLockedMods, xkb_keysym_t keysym
  ) {
    if (keysym == XKB_KEY_NoSymbol) {
      return std::nullopt;
    }
    if (m_active.contains(keysym)) {
      return std::vector<KeysymKeyAction>{};
    }

    const std::optional<KeysymLookupResult> lookup = lookupKeysym(keymap, layout, keysym, currentLockedMods);
    if (!lookup) {
      return std::nullopt;
    }

    // Refuse conflicting target keycode holds across two distinct active keysyms.
    const bool keycodeInUse =
        std::ranges::any_of(m_active, [&](const auto& entry) { return entry.second.keycode == lookup->keycode; })
        || m_modRefCounts.contains(lookup->keycode);
    if (keycodeInUse) {
      return std::nullopt;
    }

    ActiveKeysym active;
    active.keycode = lookup->keycode;
    std::vector<KeysymKeyAction> actions;
    actions.reserve(lookup->modifiers.size() + 1);

    for (const KeysymModifier& mod : lookup->modifiers) {
      const auto refIt = m_modRefCounts.find(mod.keycode);
      if (refIt != m_modRefCounts.end() && refIt->second > 0) {
        active.ownedModKeycodes.push_back(mod.keycode);
        ++refIt->second;
        if ((currentDepressedMods & mod.mask) == 0) {
          actions.push_back(KeysymKeyAction{.keycode = mod.keycode, .pressed = true});
        }
      } else if ((currentDepressedMods & mod.mask) == 0) {
        active.ownedModKeycodes.push_back(mod.keycode);
        m_modRefCounts[mod.keycode] = 1;
        if (!std::ranges::contains(m_modOrder, mod.keycode)) {
          m_modOrder.push_back(mod.keycode);
        }
        actions.push_back(KeysymKeyAction{.keycode = mod.keycode, .pressed = true});
      }
    }

    actions.push_back(KeysymKeyAction{.keycode = lookup->keycode, .pressed = true});
    m_active.emplace(keysym, std::move(active));
    m_activeOrder.push_back(keysym);
    return actions;
  }

  std::vector<KeysymKeyAction> KeysymMap::release(xkb_keysym_t keysym) {
    std::vector<KeysymKeyAction> actions;
    const auto it = m_active.find(keysym);
    if (it == m_active.end()) {
      return actions;
    }

    ActiveKeysym entry = std::move(it->second);
    m_active.erase(it);
    std::erase(m_activeOrder, keysym);

    actions.push_back(KeysymKeyAction{.keycode = entry.keycode, .pressed = false});
    for (auto modIt = entry.ownedModKeycodes.rbegin(); modIt != entry.ownedModKeycodes.rend(); ++modIt) {
      const uint32_t modKeycode = *modIt;
      const auto refIt = m_modRefCounts.find(modKeycode);
      if (refIt == m_modRefCounts.end()) {
        continue;
      }
      if (refIt->second > 1) {
        --refIt->second;
      } else {
        m_modRefCounts.erase(refIt);
        std::erase(m_modOrder, modKeycode);
        actions.push_back(KeysymKeyAction{.keycode = modKeycode, .pressed = false});
      }
    }
    return actions;
  }

  std::vector<KeysymKeyAction> KeysymMap::releaseAll() {
    std::vector<KeysymKeyAction> actions;
    actions.reserve(m_activeOrder.size() + m_modOrder.size());
    for (auto it = m_activeOrder.rbegin(); it != m_activeOrder.rend(); ++it) {
      if (const auto found = m_active.find(*it); found != m_active.end()) {
        actions.push_back(KeysymKeyAction{.keycode = found->second.keycode, .pressed = false});
      }
    }
    for (auto it = m_modOrder.rbegin(); it != m_modOrder.rend(); ++it) {
      if (const auto found = m_modRefCounts.find(*it); found != m_modRefCounts.end() && found->second > 0) {
        actions.push_back(KeysymKeyAction{.keycode = *it, .pressed = false});
      }
    }
    clear();
    return actions;
  }

  void KeysymMap::clear() {
    m_active.clear();
    m_activeOrder.clear();
    m_modRefCounts.clear();
    m_modOrder.clear();
  }

  uint32_t KeysymMap::modifierRefCount(uint32_t modKeycode) const {
    const auto it = m_modRefCounts.find(modKeycode);
    return it != m_modRefCounts.end() ? it->second : 0;
  }

} // namespace umbriel
