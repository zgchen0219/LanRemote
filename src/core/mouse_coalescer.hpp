#pragma once

#include "core/types.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

namespace lanremote {

class MouseMoveCoalescer {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto interval = std::chrono::milliseconds(8);

    explicit MouseMoveCoalescer(std::chrono::milliseconds coalesce_interval = interval) noexcept
        : interval_(coalesce_interval) {}

    void submit(MouseEvent event, Clock::time_point now, const auto& send) {
        if (event.event_kind != MouseEventKind::Move) {
            flush(now, send);
            send(event);
            return;
        }
        if (pending_ && pending_->display_id != event.display_id) {
            flush(now, send);
        }
        pending_ = event;
        if (!deadline() || *deadline() <= now) {
            flush(now, send);
        }
    }

    std::optional<Clock::time_point> deadline() const {
        if (pending_ && lastSent_) {
            return *lastSent_ + interval_;
        }
        return std::nullopt;
    }

    void flush(Clock::time_point now, const auto& send) {
        if (auto event = std::exchange(pending_, std::nullopt)) {
            lastSent_ = now;
            send(*event);
        }
    }

private:
    std::chrono::milliseconds interval_;
    std::optional<Clock::time_point> lastSent_;
    std::optional<MouseEvent> pending_;
};

class MousePositionDelta {
public:
    std::pair<long long, long long> update(std::uint32_t display, double x, double y) {
        std::pair<long long, long long> result{};
        if (display_ == display) {
            result = {std::llround(x - x_), std::llround(y - y_)};
        }
        display_ = display;
        x_ = x;
        y_ = y;
        return result;
    }
    void reset() { display_.reset(); }

private:
    std::optional<std::uint32_t> display_;
    double x_{};
    double y_{};
};

} // namespace lanremote
