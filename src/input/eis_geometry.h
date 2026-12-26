#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace umbriel {

  inline constexpr uint32_t kPortalDeviceKeyboard = 1U << 0;
  inline constexpr uint32_t kPortalDevicePointer = 1U << 1;
  inline constexpr uint32_t kPortalDeviceTouch = 1U << 2;
  inline constexpr uint32_t kPortalSupportedDevices = kPortalDeviceKeyboard | kPortalDevicePointer;

  // Mirrors enum eis_device_capability bit positions so pure geometry/mask helpers stay free of libeis.h.
  // src/input/eis.cpp static_asserts exact equality with libeis's enum values.
  inline constexpr uint32_t kEiCapPointer = 1U << 0;
  inline constexpr uint32_t kEiCapPointerAbsolute = 1U << 1;
  inline constexpr uint32_t kEiCapKeyboard = 1U << 2;
  inline constexpr uint32_t kEiCapTouch = 1U << 3;
  inline constexpr uint32_t kEiCapScroll = 1U << 4;
  inline constexpr uint32_t kEiCapButton = 1U << 5;
  inline constexpr uint32_t kEiSupportedCapabilities =
      kEiCapPointer | kEiCapPointerAbsolute | kEiCapKeyboard | kEiCapScroll | kEiCapButton;

  enum class CoordinateSpace : uint8_t {
    Xwayland,
    Logical,
  };

  struct LogicalOutputBox {
    std::string name;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    double scale = 1.0;

    bool operator==(const LogicalOutputBox&) const = default;
  };

  struct EisLogicalRegion {
    std::string mappingId;
    uint32_t offsetX = 0;
    uint32_t offsetY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    double physicalScale = 1.0;
    int32_t logicalX = 0;
    int32_t logicalY = 0;

    bool operator==(const EisLogicalRegion&) const = default;
  };

  struct EisLogicalLayout {
    int32_t originX = 0;
    int32_t originY = 0;
    int64_t layoutX = 0;
    int64_t layoutY = 0;
    int64_t layoutWidth = 0;
    int64_t layoutHeight = 0;
    std::vector<EisLogicalRegion> regions;

    bool valid() const { return !regions.empty() && layoutWidth > 0 && layoutHeight > 0; }
    bool operator==(const EisLogicalLayout&) const = default;
  };

  struct LogicalPoint {
    double x = 0;
    double y = 0;

    bool operator==(const LogicalPoint&) const = default;
  };

  struct NormalizedPoint {
    double x = 0;
    double y = 0;

    bool operator==(const NormalizedPoint&) const = default;
  };

  struct LogicalDelta {
    double dx = 0;
    double dy = 0;

    bool operator==(const LogicalDelta&) const = default;
  };

  // Translates portal RemoteDesktop device bits (1=keyboard, 2=pointer, 3=both) to allowed EIS capabilities.
  // Rejects zero, touch (4), and any unknown bit.
  std::optional<uint32_t> portalDevicesToEiCapabilities(uint32_t portalDevices);

  // Intersects requested SEAT_BIND capabilities with the endpoint's allowed policy and supported EIS capabilities.
  uint32_t clampEiCapabilities(uint32_t requested, uint32_t allowed);

  // Builds an unsigned-offset EI region snapshot from enabled positive-sized logical output boxes.
  // Returns std::nullopt when no valid boxes remain or any region's offset + extent exceeds UINT32_MAX.
  std::optional<EisLogicalLayout> buildEisLogicalLayout(std::span<const LogicalOutputBox> outputs);

  // Validates finite half-open membership in one of the snapshot's regions and maps EI coordinates to signed desktop
  // logical coordinates. Rejects holes and out-of-range coordinates rather than clamping.
  std::optional<LogicalPoint> mapEiAbsoluteToLogical(const EisLogicalLayout& layout, double eiX, double eiY);

  std::optional<NormalizedPoint> normalizeLogicalPoint(
      const LogicalPoint& logical, int64_t layoutX, int64_t layoutY, int64_t layoutWidth, int64_t layoutHeight
  );

  std::optional<NormalizedPoint> mapEiAbsoluteToNormalized(const EisLogicalLayout& layout, double eiX, double eiY);

  std::optional<NormalizedPoint> mapEiAbsoluteToNormalized(
      const EisLogicalLayout& layout, double eiX, double eiY, int64_t layoutX, int64_t layoutY, int64_t layoutWidth,
      int64_t layoutHeight
  );

  // Validates finite logical relative motion deltas without applying any Xwayland scale division.
  std::optional<LogicalDelta> mapEiRelativeLogical(double dx, double dy);

} // namespace umbriel
