#include "input/eis_geometry.h"

#include "check.h"
#include "input/emulated_device.h"
#include "input/keyboard_layout.h"

#include <array>
#include <cstdint>
#include <limits>
#include <linux/input-event-codes.h>
#include <vector>

using namespace umbriel;

UMBRIEL_TEST(portalDeviceMaskTranslationMatchesSpecAndRejectsInvalidBits) {
  CHECK(!portalDevicesToEiCapabilities(0).has_value());
  CHECK_EQ(portalDevicesToEiCapabilities(kPortalDeviceKeyboard).value_or(0), kEiCapKeyboard);
  CHECK_EQ(
      portalDevicesToEiCapabilities(kPortalDevicePointer).value_or(0),
      kEiCapPointer | kEiCapPointerAbsolute | kEiCapButton | kEiCapScroll
  );
  CHECK_EQ(
      portalDevicesToEiCapabilities(kPortalDeviceKeyboard | kPortalDevicePointer).value_or(0),
      kEiCapKeyboard | kEiCapPointer | kEiCapPointerAbsolute | kEiCapButton | kEiCapScroll
  );

  // Touch (4) and any combination containing touch or unknown bits are rejected.
  CHECK(!portalDevicesToEiCapabilities(kPortalDeviceTouch).has_value());
  CHECK(!portalDevicesToEiCapabilities(kPortalDeviceKeyboard | kPortalDeviceTouch).has_value());
  CHECK(!portalDevicesToEiCapabilities(kPortalDevicePointer | kPortalDeviceTouch).has_value());
  CHECK(!portalDevicesToEiCapabilities(7U).has_value());
  CHECK(!portalDevicesToEiCapabilities(8U).has_value());
  CHECK(!portalDevicesToEiCapabilities(1U << 31).has_value());
  CHECK(!portalDevicesToEiCapabilities(std::numeric_limits<uint32_t>::max()).has_value());
}

UMBRIEL_TEST(clampEiCapabilitiesIntersectsWithAllowedAndSupportedSet) {
  const uint32_t allWithTouch = kEiSupportedCapabilities | kEiCapTouch | (1U << 12);
  CHECK_EQ(clampEiCapabilities(allWithTouch, kEiCapKeyboard), kEiCapKeyboard);
  CHECK_EQ(
      clampEiCapabilities(allWithTouch, kEiCapPointer | kEiCapButton),
      kEiCapPointer | kEiCapButton
  );
  CHECK_EQ(clampEiCapabilities(kEiCapKeyboard, kEiCapPointer), 0U);
  CHECK_EQ(clampEiCapabilities(kEiCapTouch, kEiCapTouch), 0U);
}

UMBRIEL_TEST(workedTestVectorMapsLogicalRegionsAndRejectsHole) {
  const std::array outputs{
      LogicalOutputBox{.name = "DP-1", .x = -1280, .y = 0, .width = 1280, .height = 720, .scale = 1.5},
      LogicalOutputBox{.name = "HDMI-A-1", .x = 0, .y = 0, .width = 1920, .height = 1080, .scale = 1.0},
  };
  const auto layout = buildEisLogicalLayout(outputs);
  CHECK(layout.has_value());
  if (!layout) {
    return;
  }

  CHECK_EQ(layout->originX, -1280);
  CHECK_EQ(layout->originY, 0);
  CHECK_EQ(layout->layoutX, -1280);
  CHECK_EQ(layout->layoutY, 0);
  CHECK_EQ(layout->layoutWidth, 3200);
  CHECK_EQ(layout->layoutHeight, 1080);
  CHECK_EQ(layout->regions.size(), 2U);

  CHECK_EQ(layout->regions[0].mappingId, "DP-1");
  CHECK_EQ(layout->regions[0].offsetX, 0U);
  CHECK_EQ(layout->regions[0].offsetY, 0U);
  CHECK_EQ(layout->regions[0].width, 1280U);
  CHECK_EQ(layout->regions[0].height, 720U);
  CHECK_NEAR(layout->regions[0].physicalScale, 1.5, 1e-12);

  CHECK_EQ(layout->regions[1].mappingId, "HDMI-A-1");
  CHECK_EQ(layout->regions[1].offsetX, 1280U);
  CHECK_EQ(layout->regions[1].offsetY, 0U);
  CHECK_EQ(layout->regions[1].width, 1920U);
  CHECK_EQ(layout->regions[1].height, 1080U);
  CHECK_NEAR(layout->regions[1].physicalScale, 1.0, 1e-12);

  // DP-1 video center -> EI (640, 360) -> desktop (-640, 360) -> normalized (0.2, 1/3).
  const auto logical = mapEiAbsoluteToLogical(*layout, 640.0, 360.0);
  CHECK(logical.has_value());
  if (logical) {
    CHECK_NEAR(logical->x, -640.0, 1e-12);
    CHECK_NEAR(logical->y, 360.0, 1e-12);
  }
  const auto normalized = mapEiAbsoluteToNormalized(*layout, 640.0, 360.0);
  CHECK(normalized.has_value());
  if (normalized) {
    CHECK_NEAR(normalized->x, 0.2, 1e-12);
    CHECK_NEAR(normalized->y, 1.0 / 3.0, 1e-12);
  }

  // Exact seam belongs to HDMI-A-1 (half-open regions).
  const auto seam = mapEiAbsoluteToLogical(*layout, 1280.0, 360.0);
  CHECK(seam.has_value());
  if (seam) {
    CHECK_NEAR(seam->x, 0.0, 1e-12);
    CHECK_NEAR(seam->y, 360.0, 1e-12);
  }

  // Hole below DP-1 at EI (640, 900) and out-of-range coordinates are rejected rather than clamped.
  CHECK(!mapEiAbsoluteToLogical(*layout, 640.0, 900.0).has_value());
  CHECK(!mapEiAbsoluteToNormalized(*layout, 640.0, 900.0).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, 640.0, 720.0).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, -0.001, 10.0).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, 3200.0, 500.0).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, 1500.0, 1080.0).has_value());

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  CHECK(!mapEiAbsoluteToLogical(*layout, nan, 10.0).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, 10.0, inf).has_value());
  CHECK(!mapEiAbsoluteToLogical(*layout, -inf, 10.0).has_value());
}

UMBRIEL_TEST(logicalRelativeMotionPassesFiniteDeltasWithoutScaling) {
  const auto delta = mapEiRelativeLogical(15.0, -7.25);
  CHECK(delta.has_value());
  if (delta) {
    CHECK_NEAR(delta->dx, 15.0, 1e-12);
    CHECK_NEAR(delta->dy, -7.25, 1e-12);
  }
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  CHECK(!mapEiRelativeLogical(nan, 1.0).has_value());
  CHECK(!mapEiRelativeLogical(1.0, inf).has_value());
  CHECK(!mapEiRelativeLogical(-inf, 0.0).has_value());
}

UMBRIEL_TEST(rotatedAndFractionalScaleBoxesPreservePostTransformDimensionsAndOrigin) {
  // Portrait rotated 2160x3840 at 1.75x -> logical 1234x2194 placed above/left of landscape 1.25x display.
  const std::array outputs{
      LogicalOutputBox{.name = "DP-2", .x = -1234, .y = -500, .width = 1234, .height = 2194, .scale = 1.75},
      LogicalOutputBox{.name = "eDP-1", .x = 0, .y = 0, .width = 1536, .height = 960, .scale = 1.25},
  };
  const auto layout = buildEisLogicalLayout(outputs);
  CHECK(layout.has_value());
  if (!layout) {
    return;
  }
  CHECK_EQ(layout->originX, -1234);
  CHECK_EQ(layout->originY, -500);
  CHECK_EQ(layout->layoutWidth, 2770);
  CHECK_EQ(layout->layoutHeight, 2194);
  CHECK_EQ(layout->regions[0].offsetX, 0U);
  CHECK_EQ(layout->regions[0].offsetY, 0U);
  CHECK_EQ(layout->regions[0].width, 1234U);
  CHECK_EQ(layout->regions[0].height, 2194U);
  CHECK_NEAR(layout->regions[0].physicalScale, 1.75, 1e-12);

  CHECK_EQ(layout->regions[1].offsetX, 1234U);
  CHECK_EQ(layout->regions[1].offsetY, 500U);
  CHECK_EQ(layout->regions[1].width, 1536U);
  CHECK_EQ(layout->regions[1].height, 960U);
  CHECK_NEAR(layout->regions[1].physicalScale, 1.25, 1e-12);

  // Top-right hole above eDP-1: EI (1500, 100) -> rejected.
  CHECK(!mapEiAbsoluteToLogical(*layout, 1500.0, 100.0).has_value());
  // Inside eDP-1: EI (1234 + 768, 500 + 480) = (2002, 980) -> desktop (768, 480).
  const auto inside = mapEiAbsoluteToLogical(*layout, 2002.0, 980.0);
  CHECK(inside.has_value());
  if (inside) {
    CHECK_NEAR(inside->x, 768.0, 1e-12);
    CHECK_NEAR(inside->y, 480.0, 1e-12);
  }
}

UMBRIEL_TEST(emptyInvalidAndOverflowingLayoutsAreRejected) {
  CHECK(!buildEisLogicalLayout({}).has_value());
  const std::array nonPositive{
      LogicalOutputBox{.name = "A", .x = 0, .y = 0, .width = 0, .height = 1080, .scale = 1.0},
      LogicalOutputBox{.name = "B", .x = 0, .y = 0, .width = 1920, .height = -10, .scale = 1.0},
      LogicalOutputBox{.name = "C", .x = 0, .y = 0, .width = 1920, .height = 1080, .scale = 0.0},
      LogicalOutputBox{
          .name = "D", .x = 0, .y = 0, .width = 1920, .height = 1080, .scale = std::numeric_limits<double>::quiet_NaN()
      },
  };
  CHECK(!buildEisLogicalLayout(nonPositive).has_value());

  // offsetX + width exceeds UINT32_MAX: minX = INT32_MIN, second box at INT32_MAX - 50 with width 100.
  const std::array overflowX{
      LogicalOutputBox{
          .name = "L", .x = std::numeric_limits<int32_t>::min(), .y = 0, .width = 100, .height = 100, .scale = 1.0
      },
      LogicalOutputBox{
          .name = "R", .x = std::numeric_limits<int32_t>::max() - 50, .y = 0, .width = 100, .height = 100, .scale = 1.0
      },
  };
  CHECK(!buildEisLogicalLayout(overflowX).has_value());

  // offsetY + height exceeds UINT32_MAX.
  const std::array overflowY{
      LogicalOutputBox{
          .name = "T", .x = 0, .y = std::numeric_limits<int32_t>::min(), .width = 100, .height = 100, .scale = 1.0
      },
      LogicalOutputBox{
          .name = "B", .x = 0, .y = std::numeric_limits<int32_t>::max() - 50, .width = 100, .height = 100, .scale = 1.0
      },
  };
  CHECK(!buildEisLogicalLayout(overflowY).has_value());

  // Exact UINT32_MAX boundary fits cleanly.
  const std::array exactFit{
      LogicalOutputBox{
          .name = "L", .x = std::numeric_limits<int32_t>::min(), .y = 0, .width = 100, .height = 100, .scale = 1.0
      },
      LogicalOutputBox{
          .name = "R", .x = std::numeric_limits<int32_t>::max() - 100, .y = 0, .width = 100, .height = 100, .scale = 1.0
      },
  };
  const auto fit = buildEisLogicalLayout(exactFit);
  CHECK(fit.has_value());
  if (fit) {
    CHECK_EQ(static_cast<uint64_t>(fit->regions[1].offsetX) + fit->regions[1].width, std::numeric_limits<uint32_t>::max());
  }
}

UMBRIEL_TEST(emulatedDevicesEnforceBoundsRepeatFilteringAndRelease) {
  EmulatedKeyboard keyboard;
  CHECK(keyboard.initialize(nullptr, XkbNames{}));
  CHECK(ownsEmulatedDevice(&keyboard.wlr()->base));
  CHECK(!ownsEmulatedDevice(nullptr));

  struct KeyRecord {
    uint32_t code = 0;
    bool pressed = false;
  };
  std::vector<KeyRecord> keys;
  struct KeyListener {
    wl_listener listener{};
    std::vector<KeyRecord>* out = nullptr;
  } keyHook;
  keyHook.out = &keys;
  keyHook.listener.notify = [](wl_listener* listener, void* data) {
    KeyListener* hook = nullptr;
    hook = wl_container_of(listener, hook, listener);
    const auto* event = static_cast<const wlr_keyboard_key_event*>(data);
    hook->out->push_back({event->keycode, event->state == WL_KEYBOARD_KEY_STATE_PRESSED});
  };
  wl_signal_add(&keyboard.wlr()->events.key, &keyHook.listener);

  CHECK(!keyboard.key(KEY_MAX + 1U, true));
  CHECK(!keyboard.key(KEY_A, false));
  CHECK(keyboard.key(KEY_A, true));
  CHECK(!keyboard.key(KEY_A, true)); // duplicate press filtered
  CHECK(keyboard.key(KEY_B, true));
  keyboard.release();
  wl_list_remove(&keyHook.listener.link);

  CHECK_EQ(keys.size(), 4U);
  CHECK_EQ(keys[0].code, static_cast<uint32_t>(KEY_A));
  CHECK(keys[0].pressed);
  CHECK_EQ(keys[1].code, static_cast<uint32_t>(KEY_B));
  CHECK(keys[1].pressed);
  CHECK(!keys[2].pressed);
  CHECK(!keys[3].pressed);

  EmulatedPointer pointer;
  pointer.initialize();
  CHECK(ownsEmulatedDevice(&pointer.wlr()->base));

  struct PointerState {
    std::vector<std::pair<uint32_t, bool>> buttons;
    int axisEvents = 0;
    int frames = 0;
    wl_listener buttonListener{};
    wl_listener axisListener{};
    wl_listener frameListener{};
  } pState;
  pState.buttonListener.notify = [](wl_listener* listener, void* data) {
    PointerState* state = nullptr;
    state = wl_container_of(listener, state, buttonListener);
    const auto* event = static_cast<const wlr_pointer_button_event*>(data);
    state->buttons.emplace_back(event->button, event->state == WL_POINTER_BUTTON_STATE_PRESSED);
  };
  pState.axisListener.notify = [](wl_listener* listener, void*) {
    PointerState* state = nullptr;
    state = wl_container_of(listener, state, axisListener);
    ++state->axisEvents;
  };
  pState.frameListener.notify = [](wl_listener* listener, void*) {
    PointerState* state = nullptr;
    state = wl_container_of(listener, state, frameListener);
    ++state->frames;
  };
  wl_signal_add(&pointer.wlr()->events.button, &pState.buttonListener);
  wl_signal_add(&pointer.wlr()->events.axis, &pState.axisListener);
  wl_signal_add(&pointer.wlr()->events.frame, &pState.frameListener);

  CHECK(!pointer.button(BTN_MISC - 1U, true));
  CHECK(!pointer.button(KEY_MAX + 1U, true));
  CHECK(pointer.button(BTN_LEFT, true));
  CHECK(!pointer.button(BTN_LEFT, true)); // duplicate press filtered
  pointer.accumulateScrollDelta(0.0, 12.0);
  pointer.frame();
  CHECK_EQ(pState.axisEvents, 1);
  CHECK_EQ(pState.frames, 1);
  pointer.release();
  wl_list_remove(&pState.buttonListener.link);
  wl_list_remove(&pState.axisListener.link);
  wl_list_remove(&pState.frameListener.link);

  CHECK_EQ(pState.buttons.size(), 2U);
  CHECK_EQ(pState.buttons[0].first, static_cast<uint32_t>(BTN_LEFT));
  CHECK(pState.buttons[0].second);
  CHECK_EQ(pState.buttons[1].first, static_cast<uint32_t>(BTN_LEFT));
  CHECK(!pState.buttons[1].second);
  CHECK_EQ(pState.frames, 2);
}

int main() { return RUN_TESTS(); }
