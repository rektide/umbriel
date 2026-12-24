#include "input/keysym_map.h"

#include "check.h"
#include "input/emulated_device.h"
#include "input/keyboard_layout.h"

#include <linux/input-event-codes.h>
#include <memory>
#include <vector>
#include <xkbcommon/xkbcommon.h>

using namespace umbriel;

namespace {

  struct XkbContextDeleter {
    void operator()(xkb_context* ctx) const { xkb_context_unref(ctx); }
  };
  struct XkbKeymapDeleter {
    void operator()(xkb_keymap* map) const { xkb_keymap_unref(map); }
  };
  struct XkbStateDeleter {
    void operator()(xkb_state* st) const { xkb_state_unref(st); }
  };

  using XkbContextPtr = std::unique_ptr<xkb_context, XkbContextDeleter>;
  using XkbKeymapPtr = std::unique_ptr<xkb_keymap, XkbKeymapDeleter>;
  using XkbStatePtr = std::unique_ptr<xkb_state, XkbStateDeleter>;

  XkbKeymapPtr compileKeymap(const char* layout, const char* variant = nullptr) {
    XkbContextPtr ctx(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
    if (!ctx) {
      return nullptr;
    }
    const xkb_rule_names rules{
        .rules = nullptr,
        .model = nullptr,
        .layout = layout,
        .variant = variant,
        .options = nullptr,
    };
    return XkbKeymapPtr(xkb_keymap_new_from_names(ctx.get(), &rules, XKB_KEYMAP_COMPILE_NO_FLAGS));
  }

  xkb_keysym_t applyActionsAndReadTargetSym(xkb_state* state, const std::vector<KeysymKeyAction>& actions) {
    xkb_keysym_t lastSym = XKB_KEY_NoSymbol;
    for (const KeysymKeyAction& action : actions) {
      const xkb_keycode_t xkbKey = action.keycode + 8;
      if (action.pressed) {
        lastSym = xkb_state_key_get_one_sym(state, xkbKey);
      }
      xkb_state_update_key(state, xkbKey, action.pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    }
    return lastSym;
  }

} // namespace

UMBRIEL_TEST(unshiftedAsciiResolvesAtLevelZeroWithoutModifiers) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }

  const auto a = lookupKeysym(keymap.get(), 0, XKB_KEY_a);
  CHECK(a.has_value());
  if (a) {
    CHECK_EQ(a->keycode, static_cast<uint32_t>(KEY_A));
    CHECK_EQ(a->requiredMods, 0U);
    CHECK(a->modifiers.empty());
    CHECK_EQ(a->level, 0U);
  }

  const auto one = lookupKeysym(keymap.get(), 0, XKB_KEY_1);
  CHECK(one.has_value());
  if (one) {
    CHECK_EQ(one->keycode, static_cast<uint32_t>(KEY_1));
    CHECK_EQ(one->requiredMods, 0U);
    CHECK(one->modifiers.empty());
    CHECK_EQ(one->level, 0U);
  }

  const auto ret = lookupKeysym(keymap.get(), 0, XKB_KEY_Return);
  CHECK(ret.has_value());
  if (ret) {
    CHECK_EQ(ret->keycode, static_cast<uint32_t>(KEY_ENTER));
    CHECK_EQ(ret->requiredMods, 0U);
    CHECK(ret->modifiers.empty());
    CHECK_EQ(ret->level, 0U);
  }
}

UMBRIEL_TEST(shiftedPunctuationAndUppercaseRequireMomentaryShift) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }
  const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_SHIFT);
  CHECK(shiftMask != 0);

  const auto checkShifted = [&](xkb_keysym_t sym, uint32_t expectedKey) {
    const auto result = lookupKeysym(keymap.get(), 0, sym);
    CHECK(result.has_value());
    if (!result) {
      return;
    }
    CHECK_EQ(result->keycode, expectedKey);
    CHECK_EQ(result->requiredMods, shiftMask);
    CHECK_EQ(result->level, 1U);
    CHECK_EQ(result->modifiers.size(), 1U);
    if (result->modifiers.size() == 1) {
      CHECK_EQ(result->modifiers[0].mask, shiftMask);
      CHECK_EQ(result->modifiers[0].keycode, static_cast<uint32_t>(KEY_LEFTSHIFT));
    }
  };

  checkShifted(XKB_KEY_exclam, KEY_1);
  checkShifted(XKB_KEY_question, KEY_SLASH);
  checkShifted(XKB_KEY_at, KEY_2);
  checkShifted(XKB_KEY_A, KEY_A);
}

UMBRIEL_TEST(overlappingShiftedKeysymsReferenceCountShiftCleanly) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }
  XkbStatePtr state(xkb_state_new(keymap.get()));
  CHECK(state != nullptr);
  if (!state) {
    return;
  }
  const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_SHIFT);

  KeysymMap map;

  // Press '!' -> synthesizes Shift + KEY_1.
  const auto pressBang = map.press(
      keymap.get(), 0, xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), 0, XKB_KEY_exclam
  );
  CHECK(pressBang.has_value());
  if (!pressBang) {
    return;
  }
  CHECK_EQ(pressBang->size(), 2U);
  CHECK_EQ((*pressBang)[0].keycode, static_cast<uint32_t>(KEY_LEFTSHIFT));
  CHECK((*pressBang)[0].pressed);
  CHECK_EQ((*pressBang)[1].keycode, static_cast<uint32_t>(KEY_1));
  CHECK((*pressBang)[1].pressed);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 1U);
  CHECK_EQ(applyActionsAndReadTargetSym(state.get(), *pressBang), static_cast<xkb_keysym_t>(XKB_KEY_exclam));
  CHECK_EQ(xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), shiftMask);

  // Press '?' while '!' is held -> reuses owned Shift, increments refcount to 2, only presses KEY_SLASH.
  const auto pressQuestion = map.press(
      keymap.get(), 0, xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), 0, XKB_KEY_question
  );
  CHECK(pressQuestion.has_value());
  if (!pressQuestion) {
    return;
  }
  CHECK_EQ(pressQuestion->size(), 1U);
  CHECK_EQ((*pressQuestion)[0].keycode, static_cast<uint32_t>(KEY_SLASH));
  CHECK((*pressQuestion)[0].pressed);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 2U);
  CHECK_EQ(applyActionsAndReadTargetSym(state.get(), *pressQuestion), static_cast<xkb_keysym_t>(XKB_KEY_question));
  CHECK_EQ(xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), shiftMask);

  // Release '!' -> releases KEY_1 ONLY; Shift remains held (refcount 1).
  const auto releaseBang = map.release(XKB_KEY_exclam);
  CHECK_EQ(releaseBang.size(), 1U);
  CHECK_EQ(releaseBang[0].keycode, static_cast<uint32_t>(KEY_1));
  CHECK(!releaseBang[0].pressed);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 1U);
  applyActionsAndReadTargetSym(state.get(), releaseBang);
  CHECK_EQ(xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), shiftMask);

  // Release '?' -> releases KEY_SLASH and then releases Shift (refcount 0).
  const auto releaseQuestion = map.release(XKB_KEY_question);
  CHECK_EQ(releaseQuestion.size(), 2U);
  CHECK_EQ(releaseQuestion[0].keycode, static_cast<uint32_t>(KEY_SLASH));
  CHECK(!releaseQuestion[0].pressed);
  CHECK_EQ(releaseQuestion[1].keycode, static_cast<uint32_t>(KEY_LEFTSHIFT));
  CHECK(!releaseQuestion[1].pressed);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 0U);
  CHECK(map.empty());
  applyActionsAndReadTargetSym(state.get(), releaseQuestion);
  CHECK_EQ(xkb_state_serialize_mods(state.get(), XKB_STATE_MODS_DEPRESSED), 0U);
}

UMBRIEL_TEST(externalDepressedShiftIsNotOwnedOrReleased) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }
  const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_SHIFT);

  KeysymMap map;
  // Shift is already depressed externally (refcount 0).
  const auto pressBang = map.press(keymap.get(), 0, shiftMask, 0, XKB_KEY_exclam);
  CHECK(pressBang.has_value());
  if (!pressBang) {
    return;
  }
  CHECK_EQ(pressBang->size(), 1U);
  CHECK_EQ((*pressBang)[0].keycode, static_cast<uint32_t>(KEY_1));
  CHECK((*pressBang)[0].pressed);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 0U);

  const auto releaseBang = map.release(XKB_KEY_exclam);
  CHECK_EQ(releaseBang.size(), 1U);
  CHECK_EQ(releaseBang[0].keycode, static_cast<uint32_t>(KEY_1));
  CHECK(!releaseBang[0].pressed);
  CHECK(map.empty());
}

UMBRIEL_TEST(duplicatePressIsIdempotentAndDoesNotDoubleCountModifier) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }
  const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_SHIFT);

  KeysymMap map;
  const auto first = map.press(keymap.get(), 0, 0, 0, XKB_KEY_exclam);
  CHECK(first.has_value());
  CHECK_EQ(first->size(), 2U);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 1U);

  // Duplicate press returns an empty action list and keeps refcount at 1.
  const auto duplicate = map.press(keymap.get(), 0, shiftMask, 0, XKB_KEY_exclam);
  CHECK(duplicate.has_value());
  CHECK(duplicate->empty());
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 1U);

  // Single release frees both KEY_1 and KEY_LEFTSHIFT.
  const auto release = map.release(XKB_KEY_exclam);
  CHECK_EQ(release.size(), 2U);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 0U);
  CHECK(map.empty());

  // Releasing again is a no-op.
  CHECK(map.release(XKB_KEY_exclam).empty());
}

UMBRIEL_TEST(unmappableSymbolsAndConflictingKeycodesAreRejected) {
  XkbKeymapPtr keymap = compileKeymap("us");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }

  CHECK(!lookupKeysym(nullptr, 0, XKB_KEY_a).has_value());
  CHECK(!lookupKeysym(keymap.get(), 5, XKB_KEY_a).has_value());
  CHECK(!lookupKeysym(keymap.get(), 0, XKB_KEY_NoSymbol).has_value());
  CHECK(!lookupKeysym(keymap.get(), 0, XKB_KEY_Greek_alpha).has_value());
  CHECK(!lookupKeysym(keymap.get(), 0, 0x01002603U).has_value());

  KeysymMap map;
  CHECK(!map.press(keymap.get(), 0, 0, 0, XKB_KEY_Greek_alpha).has_value());
  CHECK(map.empty());

  // Holding '1' (KEY_1) blocks simultaneously holding '!' (also KEY_1) without leaking Shift.
  const auto pressOne = map.press(keymap.get(), 0, 0, 0, XKB_KEY_1);
  CHECK(pressOne.has_value());
  CHECK(!map.press(keymap.get(), 0, 0, 0, XKB_KEY_exclam).has_value());
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 0U);
  CHECK(map.isActive(XKB_KEY_1));
  CHECK(!map.isActive(XKB_KEY_exclam));
}

UMBRIEL_TEST(releaseAllAndKeymapRebuildReleaseAllActiveKeysAndModifiers) {
  EmulatedKeyboard keyboard;
  CHECK(keyboard.initialize(
      nullptr, XkbNames{.layout = "us", .variant = {}, .options = {}, .model = {}}, "test legacy keyboard"
  ));
  CHECK(keyboard.wlr() != nullptr);
  if (keyboard.wlr() == nullptr) {
    return;
  }

  KeysymMap map;
  const auto pressSym = [&](xkb_keysym_t sym) {
    const auto actions =
        map.press(keyboard.wlr()->keymap, 0, keyboard.modifiers().depressed, keyboard.modifiers().locked, sym);
    CHECK(actions.has_value());
    if (!actions) {
      return;
    }
    for (const KeysymKeyAction& action : *actions) {
      CHECK(keyboard.key(action.keycode, action.pressed));
    }
  };

  pressSym(XKB_KEY_a);
  pressSym(XKB_KEY_exclam);
  pressSym(XKB_KEY_question);
  CHECK_EQ(map.modifierRefCount(KEY_LEFTSHIFT), 2U);
  CHECK(keyboard.isKeyPressed(KEY_A));
  CHECK(keyboard.isKeyPressed(KEY_1));
  CHECK(keyboard.isKeyPressed(KEY_SLASH));
  CHECK(keyboard.isKeyPressed(KEY_LEFTSHIFT));

  // Release all mappings before keymap rebuild: target keys are released before owned modifiers.
  const auto releaseActions = map.releaseAll();
  CHECK_EQ(releaseActions.size(), 4U);
  CHECK_EQ(releaseActions.back().keycode, static_cast<uint32_t>(KEY_LEFTSHIFT));
  CHECK(!releaseActions.back().pressed);
  for (const KeysymKeyAction& action : releaseActions) {
    CHECK(keyboard.key(action.keycode, action.pressed));
  }
  CHECK(map.empty());
  CHECK_EQ(keyboard.modifiers().depressed, 0U);

  // Rebuild to German layout and verify 'z' now maps to KEY_Y (QWERTZ).
  CHECK(keyboard.rebuildKeymap(nullptr, XkbNames{.layout = "de", .variant = {}, .options = {}, .model = {}}));
  const auto zDe = lookupKeysym(keyboard.wlr()->keymap, 0, XKB_KEY_z);
  CHECK(zDe.has_value());
  if (zDe) {
    CHECK_EQ(zDe->keycode, static_cast<uint32_t>(KEY_Y));
    CHECK_EQ(zDe->requiredMods, 0U);
  }
  keyboard.finish(true);
}

UMBRIEL_TEST(capsLockAndMultiLayoutGroupsResolveAccurately) {
  XkbKeymapPtr keymap = compileKeymap("us,de");
  CHECK(keymap != nullptr);
  if (!keymap) {
    return;
  }
  const xkb_mod_mask_t shiftMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_SHIFT);
  const xkb_mod_mask_t lockMask = xkb_keymap_mod_get_mask(keymap.get(), XKB_MOD_NAME_CAPS);

  // With CapsLock locked on US layout, 'A' needs no depressed modifier and 'a' needs Shift.
  const auto upperLocked = lookupKeysym(keymap.get(), 0, XKB_KEY_A, lockMask);
  CHECK(upperLocked.has_value());
  if (upperLocked) {
    CHECK_EQ(upperLocked->keycode, static_cast<uint32_t>(KEY_A));
    CHECK_EQ(upperLocked->requiredMods, 0U);
  }
  const auto lowerLocked = lookupKeysym(keymap.get(), 0, XKB_KEY_a, lockMask);
  CHECK(lowerLocked.has_value());
  if (lowerLocked) {
    CHECK_EQ(lowerLocked->keycode, static_cast<uint32_t>(KEY_A));
    CHECK_EQ(lowerLocked->requiredMods, shiftMask);
  }

  // Group 0 (US): 'z' -> KEY_Z; Group 1 (DE): 'z' -> KEY_Y, 'y' -> KEY_Z.
  const auto zUs = lookupKeysym(keymap.get(), 0, XKB_KEY_z);
  CHECK(zUs.has_value());
  if (zUs) {
    CHECK_EQ(zUs->keycode, static_cast<uint32_t>(KEY_Z));
  }
  const auto zDe = lookupKeysym(keymap.get(), 1, XKB_KEY_z);
  CHECK(zDe.has_value());
  if (zDe) {
    CHECK_EQ(zDe->keycode, static_cast<uint32_t>(KEY_Y));
  }
  const auto yDe = lookupKeysym(keymap.get(), 1, XKB_KEY_y);
  CHECK(yDe.has_value());
  if (yDe) {
    CHECK_EQ(yDe->keycode, static_cast<uint32_t>(KEY_Z));
  }
}

int main() { return RUN_TESTS(); }
