#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <optional>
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

struct ActiveFrameIntervals {
    using Clock = std::chrono::steady_clock;
    std::optional<Clock::time_point> previous;
    std::vector<double> samples;

    void record(Clock::time_point now) {
        if (previous && now - *previous <= std::chrono::milliseconds(250)) {
            samples.push_back(std::chrono::duration<double, std::milli>(now - *previous).count());
        }
        previous = now;
    }

    double slowPercent() const {
        return samples.empty() ? 0.0 : 100.0 * std::ranges::count_if(samples,
            [](double ms) { return ms > 50; }) / samples.size();
    }
};

} // namespace lanremote
