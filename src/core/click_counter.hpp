#pragma once

#include "core/types.hpp"
#include <chrono>
#include <cmath>

namespace lanremote {

class ClickCounter {
public:
    using Clock = std::chrono::steady_clock;
    int press(MouseButton button, double x, double y, Clock::time_point now = Clock::now()) {
        const auto dx = x - x_;
        const auto dy = y - y_;
        if (button == button_ && now >= last_ && now - last_ <= std::chrono::milliseconds(500) &&
            dx * dx + dy * dy <= 25) {
            ++count_;
        } else {
            count_ = 1;
        }
        button_ = button;
        x_ = x;
        y_ = y;
        last_ = now;
        return count_;
    }
private:
    MouseButton button_{MouseButton::None};
    double x_{};
    double y_{};
    Clock::time_point last_{};
    int count_{};
};

} // namespace lanremote
