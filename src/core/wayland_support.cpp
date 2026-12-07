#include "core/wayland_support.hpp"

#include "core/keycode_map.hpp"

#include <algorithm>
#include <cmath>

namespace lanremote {

LinuxSessionKind detectLinuxSessionKind(std::string_view type, std::string_view wayland,
                                        std::string_view x11) noexcept {
    if (type == "wayland" || (type.empty() && !wayland.empty())) {
        return LinuxSessionKind::Wayland;
    }
    if (type == "x11" || !x11.empty()) {
        return LinuxSessionKind::X11;
    }
    return LinuxSessionKind::Unknown;
}

WaylandCrop waylandFrameCrop(int width, int height, WaylandCrop crop, bool subsampled) noexcept {
    if (crop.x < 0 || crop.y < 0 || crop.x >= width || crop.y >= height ||
        crop.width <= 0 || crop.height <= 0) {
        crop = {0, 0, width, height};
    }
    crop.width = std::min(crop.width, width - crop.x);
    crop.height = std::min(crop.height, height - crop.y);
    if (subsampled) {
        // NV12 luma and chroma must start at the same 2x2 sample.
        crop.width -= crop.x & 1;
        crop.height -= crop.y & 1;
        crop.x += crop.x & 1;
        crop.y += crop.y & 1;
    }
    // H.264 requires even output dimensions.
    crop.width &= ~1;
    crop.height &= ~1;
    return crop;
}

std::pair<double, double> waylandPointerPosition(float x, float y, int portalWidth, int portalHeight,
                                                 int streamWidth, int streamHeight, WaylandCrop crop) noexcept {
    const auto scale = [](float coordinate, int span) {
        if (span <= 0 || std::isnan(coordinate)) {
            return 0.0;
        }
        return std::min(static_cast<double>(std::clamp(coordinate, 0.0f, 1.0f)) * span,
                        static_cast<double>(span - 1));
    };
    if (streamWidth <= 0 || streamHeight <= 0) {
        return {scale(x, portalWidth), scale(y, portalHeight)};
    }
    // Crop offsets are in the same pixel space as the negotiated video.
    if (crop.width <= 0 || crop.height <= 0) {
        crop = {0, 0, streamWidth, streamHeight};
    }
    return {crop.x + scale(x, crop.width), crop.y + scale(y, crop.height)};
}

std::pair<double, double> waylandLogicalPosition(double x, double y, int streamWidth, int streamHeight,
                                                int logicalWidth, int logicalHeight) noexcept {
    const auto scale = [](double value, int pixels, int logical) {
        if (logical <= 0) {
            return value;
        }
        const auto position = pixels > 0 ? value * logical / pixels : value;
        return std::clamp(position, 0.0, static_cast<double>(logical - 1));
    };
    return {scale(x, streamWidth, logicalWidth), scale(y, streamHeight, logicalHeight)};
}

std::optional<int> waylandButtonCode(MouseButton button) noexcept {
    switch (button) {
    case MouseButton::Left: return 0x110;
    case MouseButton::Right: return 0x111;
    case MouseButton::Middle: return 0x112;
    case MouseButton::Back: return 0x113;
    case MouseButton::Forward: return 0x114;
    case MouseButton::None: return std::nullopt;
    }
    return std::nullopt;
}

std::optional<int> waylandEvdevKeycode(std::uint16_t usage) noexcept {
    return hidToLinuxEvdev(usage);
}

} // namespace lanremote
