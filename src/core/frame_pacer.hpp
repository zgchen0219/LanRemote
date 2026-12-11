#pragma once

#include "core/types.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <utility>

namespace lanremote {

class VideoFramePacer {
public:
    using Clock = std::chrono::steady_clock;

    explicit VideoFramePacer(std::chrono::microseconds refresh_interval = std::chrono::microseconds{16'667},
                             std::size_t max_buffered = 2)
        : refresh_interval_(clampRefresh(refresh_interval)),
          max_buffered_(std::max<std::size_t>(1, max_buffered)) {}

    void setRefreshInterval(std::chrono::microseconds refresh_interval) noexcept {
        const auto interval = clampRefresh(refresh_interval);
        if (interval != refresh_interval_) {
            refresh_interval_ = interval;
            next_due_.reset();
        }
    }

    std::chrono::microseconds refreshInterval() const noexcept { return refresh_interval_; }

    std::optional<RawVideoFrame> push(RawVideoFrame frame, Clock::time_point now,
                                      bool presentation_pending = false) {
        if (!presentation_pending && queue_.empty() && !retry_pending_ &&
            (!last_presented_ || now >= *last_presented_ + minDirectGap())) {
            next_due_.reset();
            return frame;
        }
        retry_pending_ = false;
        const auto capacity = presentation_pending ? std::size_t{1} : max_buffered_;
        while (queue_.size() >= capacity) {
            queue_.pop_front();
        }
        queue_.push_back(std::move(frame));
        return std::nullopt;
    }

    void markPresented(Clock::time_point now) noexcept {
        last_presented_ = now;
        retry_pending_ = false;
        retry_after_.reset();
    }

    void markSkipped(Clock::time_point now) noexcept {
        if (queue_.empty()) {
            retry_pending_ = true;
        }
        retry_after_ = now + retryGap();
    }

    std::optional<RawVideoFrame> popDue(Clock::time_point now) {
        if (queue_.empty()) {
            return std::nullopt;
        }
        if (now + std::chrono::milliseconds(1) < dueTime(now)) {
            return std::nullopt;
        }
        const auto anchor = scheduledDue(now);
        // Keep the next tick even if this pop empties the queue. The next
        // arriving frame can still belong to the same paced run.
        next_due_ = (now > anchor + refresh_interval_ * 3 / 2 ? now : anchor) + refresh_interval_;
        auto frame = std::move(queue_.front());
        queue_.pop_front();
        retry_pending_ = false;
        retry_after_.reset();
        return frame;
    }

    bool consumeRetryDue(Clock::time_point now) noexcept {
        if (!retry_pending_ || !queue_.empty()) {
            return false;
        }
        if (now + std::chrono::milliseconds(1) < dueTime(now)) {
            return false;
        }
        retry_pending_ = false;
        retry_after_.reset();
        return true;
    }

    std::optional<std::chrono::milliseconds> delayUntilDue(Clock::time_point now) const noexcept {
        if (queue_.empty() && !retry_pending_) {
            return std::nullopt;
        }
        const auto due = dueTime(now);
        if (now + std::chrono::milliseconds(1) >= due) {
            return std::chrono::milliseconds{0};
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(due - now);
        return std::max(std::chrono::milliseconds{1}, ms);
    }

    void clear() noexcept {
        queue_.clear();
        last_presented_.reset();
        next_due_.reset();
        retry_after_.reset();
        retry_pending_ = false;
    }

    std::size_t pendingCount() const noexcept { return queue_.size(); }
    bool retryPending() const noexcept { return retry_pending_; }

private:
    static std::chrono::microseconds clampRefresh(std::chrono::microseconds value) noexcept {
        return std::clamp(value, std::chrono::microseconds{4'000}, std::chrono::microseconds{33'333});
    }

    std::chrono::microseconds minDirectGap() const noexcept {
        return std::chrono::microseconds{refresh_interval_.count() * 65 / 100};
    }

    std::chrono::microseconds retryGap() const noexcept {
        return std::max(std::chrono::microseconds{4'000}, refresh_interval_ / 2);
    }

    Clock::time_point scheduledDue(Clock::time_point now) const noexcept {
        return next_due_.value_or(last_presented_ ? *last_presented_ + refresh_interval_ : now);
    }

    Clock::time_point dueTime(Clock::time_point now) const noexcept {
        if (retry_pending_ && retry_after_) {
            return *retry_after_;
        }
        const auto due = scheduledDue(now);
        if (retry_after_ && *retry_after_ > due) {
            return *retry_after_;
        }
        return due;
    }

    std::chrono::microseconds refresh_interval_;
    std::size_t max_buffered_;
    std::optional<Clock::time_point> next_due_;
    std::deque<RawVideoFrame> queue_;
    std::optional<Clock::time_point> last_presented_;
    std::optional<Clock::time_point> retry_after_;
    bool retry_pending_{};
};

} // namespace lanremote
