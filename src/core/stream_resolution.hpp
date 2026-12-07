#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>

namespace lanremote {

constexpr std::pair<int, int> computeStreamResolution(int width, int height, int maxWidth, int maxHeight) noexcept {
    width = std::max(2, width);
    height = std::max(2, height);
    const auto boundWidth = maxWidth > 0 ? std::clamp(maxWidth, 2, width) : width;
    const auto boundHeight = maxHeight > 0 ? std::clamp(maxHeight, 2, height) : height;
    if (std::int64_t{boundWidth} * height <= std::int64_t{boundHeight} * width) {
        height = static_cast<int>(std::int64_t{boundWidth} * height / width);
        width = boundWidth;
    } else {
        width = static_cast<int>(std::int64_t{boundHeight} * width / height);
        height = boundHeight;
    }
    return {std::max(2, width & ~1), std::max(2, height & ~1)};
}

} // namespace lanremote
