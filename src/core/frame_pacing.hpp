#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace lanremote {

inline std::array<double, 4> summarizeFrameIntervals(std::vector<double>& milliseconds) {
    if (milliseconds.empty()) {
        return {};
    }
    std::ranges::sort(milliseconds);
    const auto at = [&](double fraction) {
        const auto rank = static_cast<std::size_t>(std::ceil(fraction * milliseconds.size()));
        return milliseconds[rank - 1];
    };
    return {at(.50), at(.95), at(.99), milliseconds.back()};
}

} // namespace lanremote
