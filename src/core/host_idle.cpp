#include "core/host_idle.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <vector>

namespace lanremote {
namespace {

// Sample fixed, evenly-spaced words across the packed buffer, including Y and
// chroma. Hash work is bounded even for Retina or 4K capture frames.
std::uint64_t sampledDigest(const std::vector<std::uint8_t>& data) {
    constexpr std::size_t maxSamples = 4096;
    constexpr std::size_t wordSize = sizeof(std::uint64_t);
    constexpr std::uint64_t fnvPrime = 1099511628211ULL;
    std::uint64_t hash = 14695981039346656037ULL;
    if (data.size() < wordSize) {
        for (const auto byte : data) {
            hash = (hash ^ byte) * fnvPrime;
        }
        return hash;
    }

    const auto last = data.size() - wordSize;
    const auto samples = std::clamp(data.size() / wordSize, std::size_t{2}, maxSamples);
    const auto step = last / (samples - 1);
    const auto remainder = last % (samples - 1);
    for (std::size_t i = 0; i < samples; ++i) {
        const auto offset = step * i + (remainder * i) / (samples - 1);
        std::uint64_t word{};
        std::memcpy(&word, data.data() + offset, wordSize);
        hash = (hash ^ word) * fnvPrime;
    }
    return hash;
}

} // namespace

HostIdleScheduler::HostIdleScheduler(HostIdleConfig config) : config_(config) {
    if (config_.static_threshold_ms.count() < 0 || config_.idle_keepalive_ms.count() < 0 ||
        (config_.static_refine_frames && config_.static_refine_interval_ms.count() <= 0)) {
        throw std::invalid_argument("Idle intervals cannot be negative");
    }
}

IdleFrameAction HostIdleScheduler::consider(const RawVideoFrame& frame, bool user_activity, Clock::time_point now, bool captured) {
    const bool hardware = frame.vaapi_nv12 || frame.macos_pixel_buffer;
    const Signature current{frame.width, frame.height, frame.format, frame.color_matrix,
                            frame.data.size(), hardware ? 0 : sampledDigest(frame.data)};
    if (user_activity || (captured && hardware) || current != previous_) {
        previous_ = current;
        changed_ = now;
        sent_ = now;
        idle_ = false;
        refine_remaining_ = 0;
        return IdleFrameAction::Encode;
    }

    if (!idle_) {
        sent_ = now;
        if (now - changed_ >= config_.static_threshold_ms) {
            idle_ = true;
            refine_remaining_ = config_.static_refine_frames;
            if (last_refresh_ && now - *last_refresh_ < config_.min_refresh_interval_ms) {
                return IdleFrameAction::Encode;
            }
            last_refresh_ = now;
            return IdleFrameAction::Refresh;
        }
        return IdleFrameAction::Encode;
    }

    if (refine_remaining_ != 0) {
        if (now - sent_ < config_.static_refine_interval_ms) return IdleFrameAction::Skip;
        --refine_remaining_;
        sent_ = now;
        return IdleFrameAction::Encode;
    }

    if (config_.idle_keepalive_ms.count() != 0 && now - sent_ >= config_.idle_keepalive_ms) {
        sent_ = now;
        return IdleFrameAction::Encode;
    }
    return IdleFrameAction::Skip;
}

void HostIdleScheduler::noteActivity(Clock::time_point now) noexcept {
    changed_ = now;
    idle_ = false;
    refine_remaining_ = 0;
}

std::optional<HostIdleScheduler::Clock::time_point> HostIdleScheduler::nextDeadline() const {
    if (!previous_) {
        return std::nullopt;
    }
    if (!idle_) {
        return changed_ + config_.static_threshold_ms;
    }
    if (refine_remaining_ != 0) return sent_ + config_.static_refine_interval_ms;
    if (config_.idle_keepalive_ms.count() != 0) {
        return sent_ + config_.idle_keepalive_ms;
    }
    return std::nullopt;
}

void HostIdleScheduler::reset() noexcept {
    previous_.reset();
    last_refresh_.reset();
    idle_ = false;
    refine_remaining_ = 0;
}

} // namespace lanremote
