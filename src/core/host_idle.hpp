#pragma once

#include "core/types.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace lanremote {

struct HostIdleConfig {
    std::chrono::milliseconds static_threshold_ms{300};
    // Zero disables idle keepalive frames.
    std::chrono::milliseconds idle_keepalive_ms{1000};
    unsigned static_refine_frames{0};
    std::chrono::milliseconds static_refine_interval_ms{80};
    std::chrono::milliseconds min_refresh_interval_ms{0};
};

enum class IdleFrameAction { Encode, Refresh, Skip };

class HostIdleScheduler {
public:
    using Clock = std::chrono::steady_clock;

    explicit HostIdleScheduler(HostIdleConfig config = {});
    IdleFrameAction consider(const RawVideoFrame& frame, bool user_activity = false,
                             Clock::time_point now = Clock::now(), bool captured = true);
    void noteActivity(Clock::time_point now = Clock::now()) noexcept;
    std::optional<Clock::time_point> nextDeadline() const;
    bool isIdle() const noexcept { return idle_; }
    void reset() noexcept;

private:
    struct Signature {
        int width;
        int height;
        PixelFormat format;
        ColorMatrix matrix;
        std::size_t size;
        std::uint64_t digest;
        bool operator==(const Signature&) const = default;
    };

    HostIdleConfig config_;
    std::optional<Signature> previous_;
    Clock::time_point changed_{};
    Clock::time_point sent_{};
    std::optional<Clock::time_point> last_refresh_;
    bool idle_{};
    unsigned refine_remaining_{};
};

} // namespace lanremote
