#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <utility>

namespace lanremote {

// The caller serializes access. The slot owns at most one unconsumed frame.
template<class Frame>
class VideoMailbox {
public:
    using Clock = std::chrono::steady_clock;

    std::optional<Frame> submit(Frame frame, Clock::time_point now) {
        last_submit_ = now;
        return std::exchange(pending_, std::move(frame));
    }

    bool hasPending() const noexcept { return pending_.has_value(); }
    bool idle(Clock::time_point now) const noexcept {
        return last_submit_ && now - *last_submit_ >= std::chrono::milliseconds{500};
    }
    std::uint64_t generation() const noexcept { return generation_; }

    std::optional<Frame> take(bool hasPermit) {
        if (!hasPermit) return std::nullopt;
        return std::exchange(pending_, std::nullopt);
    }

    void restore(Frame&& frame, std::uint64_t generation) {
        if (generation == generation_ && !pending_) pending_.emplace(std::move(frame));
    }

    std::optional<Frame> clear() {
        ++generation_;
        last_submit_.reset();
        return take(true);
    }

private:
    std::optional<Frame> pending_;
    std::optional<Clock::time_point> last_submit_;
    std::uint64_t generation_{};
};

} // namespace lanremote
