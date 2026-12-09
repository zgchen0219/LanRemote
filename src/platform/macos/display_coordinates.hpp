#pragma once

#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <optional>

namespace lanremote::macos {

inline std::optional<CGPoint> displayPoint(CGDirectDisplayID display, double norm_x, double norm_y) {
    if (!CGDisplayIsActive(display) || !std::isfinite(norm_x) || !std::isfinite(norm_y)) return std::nullopt;
    const auto bounds = CGDisplayBounds(display);
    return CGPoint{
        bounds.origin.x + std::clamp(norm_x, 0.0, 1.0) * std::max(0.0, bounds.size.width - 1),
        bounds.origin.y + std::clamp(norm_y, 0.0, 1.0) * std::max(0.0, bounds.size.height - 1)
    };
}

} // namespace lanremote::macos
