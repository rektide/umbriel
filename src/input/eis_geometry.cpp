#include "input/eis_geometry.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace umbriel {

  std::optional<uint32_t> portalDevicesToEiCapabilities(uint32_t portalDevices) {
    if (portalDevices == 0 || (portalDevices & ~kPortalSupportedDevices) != 0) {
      return std::nullopt;
    }
    uint32_t capabilities = 0;
    if ((portalDevices & kPortalDeviceKeyboard) != 0) {
      capabilities |= kEiCapKeyboard;
    }
    if ((portalDevices & kPortalDevicePointer) != 0) {
      capabilities |= kEiCapPointer | kEiCapPointerAbsolute | kEiCapButton | kEiCapScroll;
    }
    return capabilities;
  }

  uint32_t clampEiCapabilities(uint32_t requested, uint32_t allowed) {
    return requested & allowed & kEiSupportedCapabilities;
  }

  std::optional<EisLogicalLayout> buildEisLogicalLayout(std::span<const LogicalOutputBox> outputs) {
    std::vector<const LogicalOutputBox*> valid;
    valid.reserve(outputs.size());
    for (const LogicalOutputBox& box : outputs) {
      if (box.width <= 0 || box.height <= 0 || !std::isfinite(box.scale) || box.scale <= 0.0) {
        continue;
      }
      valid.push_back(&box);
    }
    if (valid.empty()) {
      return std::nullopt;
    }

    int32_t minX = valid.front()->x;
    int32_t minY = valid.front()->y;
    int64_t maxX = static_cast<int64_t>(valid.front()->x) + valid.front()->width;
    int64_t maxY = static_cast<int64_t>(valid.front()->y) + valid.front()->height;
    for (const LogicalOutputBox* box : valid) {
      minX = std::min(minX, box->x);
      minY = std::min(minY, box->y);
      maxX = std::max(maxX, static_cast<int64_t>(box->x) + box->width);
      maxY = std::max(maxY, static_cast<int64_t>(box->y) + box->height);
    }

    constexpr uint64_t kMaxUint32 = std::numeric_limits<uint32_t>::max();
    EisLogicalLayout result;
    result.originX = minX;
    result.originY = minY;
    result.layoutX = minX;
    result.layoutY = minY;
    result.layoutWidth = maxX - minX;
    result.layoutHeight = maxY - minY;
    if (result.layoutWidth <= 0 || result.layoutHeight <= 0) {
      return std::nullopt;
    }

    result.regions.reserve(valid.size());
    for (const LogicalOutputBox* box : valid) {
      const int64_t rawOffsetX = static_cast<int64_t>(box->x) - minX;
      const int64_t rawOffsetY = static_cast<int64_t>(box->y) - minY;
      const uint64_t width = static_cast<uint64_t>(box->width);
      const uint64_t height = static_cast<uint64_t>(box->height);
      if (rawOffsetX < 0 || rawOffsetY < 0) {
        return std::nullopt;
      }
      const uint64_t offsetX = static_cast<uint64_t>(rawOffsetX);
      const uint64_t offsetY = static_cast<uint64_t>(rawOffsetY);
      if (offsetX > kMaxUint32
          || offsetY > kMaxUint32
          || width > kMaxUint32
          || height > kMaxUint32
          || offsetX > kMaxUint32 - width
          || offsetY > kMaxUint32 - height) {
        return std::nullopt;
      }
      result.regions.push_back(
          EisLogicalRegion{
              .mappingId = box->name,
              .offsetX = static_cast<uint32_t>(offsetX),
              .offsetY = static_cast<uint32_t>(offsetY),
              .width = static_cast<uint32_t>(width),
              .height = static_cast<uint32_t>(height),
              .physicalScale = box->scale,
              .logicalX = box->x,
              .logicalY = box->y,
          }
      );
    }
    return result;
  }

  std::optional<LogicalPoint> mapEiAbsoluteToLogical(const EisLogicalLayout& layout, double eiX, double eiY) {
    if (!layout.valid() || !std::isfinite(eiX) || !std::isfinite(eiY)) {
      return std::nullopt;
    }
    const bool contained = std::ranges::any_of(layout.regions, [eiX, eiY](const EisLogicalRegion& region) {
      const double left = static_cast<double>(region.offsetX);
      const double top = static_cast<double>(region.offsetY);
      const double right = static_cast<double>(static_cast<uint64_t>(region.offsetX) + region.width);
      const double bottom = static_cast<double>(static_cast<uint64_t>(region.offsetY) + region.height);
      return eiX >= left && eiY >= top && eiX < right && eiY < bottom;
    });
    if (!contained) {
      return std::nullopt;
    }
    const LogicalPoint point{
        .x = eiX + static_cast<double>(layout.originX),
        .y = eiY + static_cast<double>(layout.originY),
    };
    if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
      return std::nullopt;
    }
    return point;
  }

  std::optional<NormalizedPoint> normalizeLogicalPoint(
      const LogicalPoint& logical, int64_t layoutX, int64_t layoutY, int64_t layoutWidth, int64_t layoutHeight
  ) {
    if (!std::isfinite(logical.x) || !std::isfinite(logical.y) || layoutWidth <= 0 || layoutHeight <= 0) {
      return std::nullopt;
    }
    const NormalizedPoint normalized{
        .x = (logical.x - static_cast<double>(layoutX)) / static_cast<double>(layoutWidth),
        .y = (logical.y - static_cast<double>(layoutY)) / static_cast<double>(layoutHeight),
    };
    if (!std::isfinite(normalized.x) || !std::isfinite(normalized.y)) {
      return std::nullopt;
    }
    return normalized;
  }

  std::optional<NormalizedPoint> mapEiAbsoluteToNormalized(const EisLogicalLayout& layout, double eiX, double eiY) {
    return mapEiAbsoluteToNormalized(
        layout, eiX, eiY, layout.layoutX, layout.layoutY, layout.layoutWidth, layout.layoutHeight
    );
  }

  std::optional<NormalizedPoint> mapEiAbsoluteToNormalized(
      const EisLogicalLayout& layout, double eiX, double eiY, int64_t layoutX, int64_t layoutY, int64_t layoutWidth,
      int64_t layoutHeight
  ) {
    const std::optional<LogicalPoint> logical = mapEiAbsoluteToLogical(layout, eiX, eiY);
    if (!logical) {
      return std::nullopt;
    }
    return normalizeLogicalPoint(*logical, layoutX, layoutY, layoutWidth, layoutHeight);
  }

  std::optional<LogicalDelta> mapEiRelativeLogical(double dx, double dy) {
    if (!std::isfinite(dx) || !std::isfinite(dy)) {
      return std::nullopt;
    }
    return LogicalDelta{.dx = dx, .dy = dy};
  }

} // namespace umbriel
