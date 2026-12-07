#pragma once

#include "core/types.hpp"
#include <bit>

namespace lanremote {

inline std::uint64_t cursorShapeId(const CursorShape& shape) noexcept {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto value : {static_cast<unsigned>(shape.width), static_cast<unsigned>(shape.height),
                             static_cast<unsigned>(shape.hotspot_x), static_cast<unsigned>(shape.hotspot_y),
                             std::bit_cast<std::uint32_t>(shape.scale_factor)}) {
        hash = (hash ^ value) * 1099511628211ULL;
    }
    for (const auto byte : shape.rgba) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    return hash;
}

inline void unpremultiplyCursor(std::vector<std::uint8_t>& rgba) {
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        const auto alpha = rgba[i + 3];
        if (alpha == 0) {
            rgba[i] = rgba[i + 1] = rgba[i + 2] = 0;
            continue;
        }
        if (alpha == 255) {
            continue;
        }
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const unsigned value = (rgba[i + channel] * 255u + alpha / 2) / alpha;
            rgba[i + channel] = static_cast<std::uint8_t>(value < 255 ? value : 255);
        }
    }
}

inline bool cursorBitmapVisible(const std::vector<std::uint8_t>& rgba) noexcept {
    for (std::size_t i = 3; i < rgba.size(); i += 4) {
        if (rgba[i] != 0) {
            return true;
        }
    }
    return false;
}

} // namespace lanremote
