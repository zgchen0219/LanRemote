#pragma once

#include "net/channel.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <deque>
#include <functional>
#include <optional>
#include <utility>

namespace lanremote {

enum class VideoQualityMode { Clarity, Smooth };

inline int relayBitrateLimit(const TransportMetrics& transport, int userMax) {
    if (transport.kind != TransportKind::WanQuicRelay || !transport.relay_max_kbps) return userMax;
    // Reserve space for QUIC headers, ACKs and retransmissions.
    const auto cap = std::max<std::uint64_t>(1200, transport.relay_max_kbps * 85ULL / 100);
    return static_cast<int>(std::min<std::uint64_t>(userMax, cap));
}

struct WanAbrConfig {
    int initial_bitrate_kbps{8000};
    int min_bitrate_kbps{1500};
    int max_bitrate_kbps{14000};
    std::chrono::milliseconds sample_interval{500};
    std::chrono::milliseconds drop_hold{2000};
    std::chrono::milliseconds ramp_hold{8000};
    double drop_factor{0.72};
    double ramp_factor{1.15};
    double loss_drop_threshold{0.02};
    double loss_ramp_threshold{0.005};
    double rtt_drop_delta_ms{45.0};
    double rtt_ramp_delta_ms{15.0};
    double bandwidth_headroom{0.80};
    int downscale_threshold_kbps{3500};
    std::chrono::milliseconds downscale_hold{6000};
    int upscale_threshold_kbps{6000};
    std::chrono::milliseconds upscale_hold{15000};
    std::chrono::milliseconds resolution_cooldown{15000};
    std::chrono::milliseconds coarse_cooldown{10000};
    std::chrono::milliseconds base_rtt_window{30000};
    int smooth_downscale_threshold_kbps{3500};
    std::size_t local_queue_drop_bytes{160 * 1024};
    std::chrono::milliseconds queue_drop_hold{600};
};

struct WanAbrDecision {
    bool active{false};
    int bitrate_kbps{8000};
    int target_bitrate_kbps{8000};
    int recommended_max_width{2560};
    int recommended_max_height{1440};
    bool bitrate_changed{false};
    bool resolution_changed{false};
    bool coarse_mode{false};
    double base_rtt_ms{0.0};
    int recommended_max_fps{60};
};

class WanAbrController {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;

    static constexpr std::array<int, 8> coarseTiers{1500, 2500, 4000, 6000, 9000, 14000, 20000, 28000};

    explicit WanAbrController(WanAbrConfig config = {}, Now clock = Clock::now)
        : config_(config),
          now_(clock ? std::move(clock) : Now(Clock::now)),
          target_bitrate_kbps_(std::clamp(config_.initial_bitrate_kbps, config_.min_bitrate_kbps, config_.max_bitrate_kbps)),
          output_bitrate_kbps_(target_bitrate_kbps_) {}

    void setCoarseMode(bool enabled) noexcept {
        coarse_mode_ = enabled;
        if (!coarse_mode_) {
            output_bitrate_kbps_ = target_bitrate_kbps_;
        }
    }

    void setBitrateBounds(int min_kbps, int max_kbps) {
        min_kbps = std::max(1, min_kbps);
        max_kbps = std::max(min_kbps, max_kbps);
        if (max_kbps > config_.max_bitrate_kbps && healthy_since_) {
            expedite_ramp_ = true;
        }
        config_.min_bitrate_kbps = min_kbps;
        config_.max_bitrate_kbps = max_kbps;
        target_bitrate_kbps_ = std::clamp(target_bitrate_kbps_, min_kbps, max_kbps);
        const auto bounded = std::clamp(output_bitrate_kbps_, min_kbps, max_kbps);
        if (coarse_mode_ && bounded != output_bitrate_kbps_) last_coarse_change_ = now_();
        output_bitrate_kbps_ = bounded;
    }

    void setMaxBitrateKbps(int max_kbps) { setBitrateBounds(config_.min_bitrate_kbps, max_kbps); }

    void setQualityMode(VideoQualityMode quality, int requested_fps = 60) noexcept {
        requested_fps_ = requested_fps;
        if (quality == quality_) return;
        quality_ = quality;
        below_downscale_since_.reset();
        above_upscale_since_.reset();
    }

    int recommendedMaxFps() const noexcept {
        if (quality_ == VideoQualityMode::Smooth) return output_bitrate_kbps_ < 2000 ? std::min(30, requested_fps_) : requested_fps_;
        if (output_bitrate_kbps_ < 3000) return 20;
        return output_bitrate_kbps_ < 6000 ? 30 : 60;
    }

    bool coarseMode() const noexcept { return coarse_mode_; }
    int bitrateKbps() const noexcept { return output_bitrate_kbps_; }
    int targetBitrateKbps() const noexcept { return target_bitrate_kbps_; }
    bool isDownscaled() const noexcept { return downscaled_; }
    double baseRttMs() const noexcept { return base_rtt_ms_; }
    std::chrono::milliseconds sampleInterval() const noexcept { return config_.sample_interval; }

    void reset() {
        target_bitrate_kbps_ = std::clamp(config_.initial_bitrate_kbps, config_.min_bitrate_kbps, config_.max_bitrate_kbps);
        output_bitrate_kbps_ = target_bitrate_kbps_;
        downscaled_ = false;
        expedite_ramp_ = false;
        base_rtt_ms_ = 0.0;
        rtt_window_.clear();
        last_sample_.reset();
        queue_since_.reset();
        congested_since_.reset();
        healthy_since_.reset();
        below_downscale_since_.reset();
        above_upscale_since_.reset();
        last_resolution_change_.reset();
        last_coarse_change_.reset();
    }

    WanAbrDecision sample(const TransportMetrics& metrics, bool app_limited = false) {
        if (metrics.kind == TransportKind::LanTls) {
            return makeDecision(false, false, false);
        }

        const auto now = now_();
        if (last_sample_ && now - *last_sample_ < config_.sample_interval) {
            return makeDecision(true, false, false);
        }
        last_sample_ = now;

        updateBaseRtt(now, metrics.smoothed_rtt_ms);

        const double current_bps = static_cast<double>(target_bitrate_kbps_) * 1000.0;
        const bool loss_congested = metrics.loss_rate > config_.loss_drop_threshold;
        const bool rtt_congested = base_rtt_ms_ > 0.0 &&
            metrics.smoothed_rtt_ms > base_rtt_ms_ + config_.rtt_drop_delta_ms;
        const bool pacing_congested = !app_limited && metrics.pacing_rate_bps > 0 &&
            static_cast<double>(metrics.pacing_rate_bps) * config_.bandwidth_headroom < current_bps;
        const bool networkCongested = loss_congested || rtt_congested || pacing_congested;
        const bool localQueueCongested = metrics.local_unsent_bytes > 0 &&
            (metrics.local_unsent_bytes > config_.local_queue_drop_bytes || metrics.local_unsent_packets >= 2);
        const bool congested = networkCongested || localQueueCongested;

        const bool low_loss = metrics.loss_rate < config_.loss_ramp_threshold;
        const bool rtt_stable = base_rtt_ms_ <= 0.0 ||
            metrics.smoothed_rtt_ms < base_rtt_ms_ + config_.rtt_ramp_delta_ms;
        const bool split_queue = metrics.in_flight_packets > 0 || metrics.local_unsent_bytes > 0 ||
            metrics.local_unsent_packets > 0;
        const bool queue_drained = split_queue
            ? metrics.local_unsent_packets == 0 && metrics.local_unsent_bytes <= config_.local_queue_drop_bytes / 4 &&
                (metrics.max_queued_bytes == 0 || metrics.queued_bytes <= metrics.max_queued_bytes)
            : metrics.max_queued_bytes == 0 || metrics.queued_bytes <= metrics.max_queued_bytes / 2;
        const bool pacing_headroom = app_limited || metrics.pacing_rate_bps == 0 ||
            static_cast<double>(metrics.pacing_rate_bps) * config_.bandwidth_headroom >= current_bps;
        const bool healthy = !congested && low_loss && rtt_stable && queue_drained && pacing_headroom;

        if (congested) {
            healthy_since_.reset();
            // Independent holds prevent a brief queue spike inheriting an earlier loss episode.
            if (!networkCongested) congested_since_.reset();
            else if (!congested_since_) congested_since_ = now;
            if (!localQueueCongested) queue_since_.reset();
            else if (!queue_since_) queue_since_ = now;
            if ((congested_since_ && now - *congested_since_ >= config_.drop_hold) ||
                (queue_since_ && now - *queue_since_ >= config_.queue_drop_hold)) {
                const int reduced = static_cast<int>(std::lround(static_cast<double>(target_bitrate_kbps_) * config_.drop_factor));
                target_bitrate_kbps_ = std::clamp(reduced, config_.min_bitrate_kbps, config_.max_bitrate_kbps);
                if (networkCongested) congested_since_ = now;
                if (localQueueCongested) queue_since_ = now;
            }
        } else {
            queue_since_.reset();
            congested_since_.reset();
            if (healthy) {
                if (!healthy_since_) {
                    healthy_since_ = now;
                } else if (expedite_ramp_ || now - *healthy_since_ >= config_.ramp_hold) {
                    int probed = static_cast<int>(std::lround(static_cast<double>(target_bitrate_kbps_) * config_.ramp_factor));
                    if (!app_limited && metrics.pacing_rate_bps > 0) {
                        const int pacing_cap = static_cast<int>(
                            static_cast<double>(metrics.pacing_rate_bps) * config_.bandwidth_headroom / 1000.0);
                        probed = std::min(probed, std::max(config_.min_bitrate_kbps, pacing_cap));
                    }
                    target_bitrate_kbps_ = std::clamp(std::max(target_bitrate_kbps_, probed),
                                                      config_.min_bitrate_kbps, config_.max_bitrate_kbps);
                    healthy_since_ = now;
                }
            } else {
                healthy_since_.reset();
            }
        }

        expedite_ramp_ = false;
        bool bitrate_changed = false;
        if (!coarse_mode_) {
            if (output_bitrate_kbps_ != target_bitrate_kbps_) {
                output_bitrate_kbps_ = target_bitrate_kbps_;
                bitrate_changed = true;
            }
        } else {
            const int desired_tier = target_bitrate_kbps_ == config_.max_bitrate_kbps
                ? config_.max_bitrate_kbps
                : std::clamp(snapToCoarseTier(target_bitrate_kbps_), config_.min_bitrate_kbps, config_.max_bitrate_kbps);
            const bool target_moved = target_bitrate_kbps_ != output_bitrate_kbps_;
            if (target_moved && desired_tier != output_bitrate_kbps_ &&
                (!last_coarse_change_ || now - *last_coarse_change_ >= config_.coarse_cooldown)) {
                output_bitrate_kbps_ = desired_tier;
                last_coarse_change_ = now;
                bitrate_changed = true;
            }
        }

        bool resolution_changed = false;
        const bool resolution_ready = !last_resolution_change_ ||
            now - *last_resolution_change_ >= config_.resolution_cooldown;
        if (!downscaled_) {
            above_upscale_since_.reset();
            const int threshold = quality_ == VideoQualityMode::Smooth ? config_.smooth_downscale_threshold_kbps
                                                                        : config_.downscale_threshold_kbps;
            if (target_bitrate_kbps_ < threshold) {
                if (!below_downscale_since_) {
                    below_downscale_since_ = now;
                } else if (now - *below_downscale_since_ >= config_.downscale_hold && resolution_ready) {
                    downscaled_ = true;
                    last_resolution_change_ = now;
                    below_downscale_since_.reset();
                    resolution_changed = true;
                }
            } else {
                below_downscale_since_.reset();
            }
        } else {
            below_downscale_since_.reset();
            if (target_bitrate_kbps_ > config_.upscale_threshold_kbps) {
                if (!above_upscale_since_) {
                    above_upscale_since_ = now;
                } else if (now - *above_upscale_since_ >= config_.upscale_hold && resolution_ready) {
                    downscaled_ = false;
                    last_resolution_change_ = now;
                    above_upscale_since_.reset();
                    resolution_changed = true;
                }
            } else {
                above_upscale_since_.reset();
            }
        }

        return makeDecision(true, bitrate_changed, resolution_changed);
    }

    static int snapToCoarseTier(int kbps) noexcept {
        for (std::size_t i = 1; i < coarseTiers.size(); ++i) {
            if (kbps < (coarseTiers[i - 1] + coarseTiers[i]) / 2) return coarseTiers[i - 1];
        }
        return coarseTiers.back();
    }

private:
    void updateBaseRtt(Clock::time_point now, double rtt_ms) {
        if (rtt_ms > 0.0) {
            while (!rtt_window_.empty() && rtt_window_.back().second >= rtt_ms) {
                rtt_window_.pop_back();
            }
            rtt_window_.emplace_back(now, rtt_ms);
        }
        while (!rtt_window_.empty() && now - rtt_window_.front().first > config_.base_rtt_window) {
            rtt_window_.pop_front();
        }
        base_rtt_ms_ = rtt_window_.empty() ? 0.0 : rtt_window_.front().second;
    }

    WanAbrDecision makeDecision(bool active, bool bitrate_changed, bool resolution_changed) const noexcept {
        return {
            active,
            output_bitrate_kbps_,
            target_bitrate_kbps_,
            downscaled_ ? 1920 : 2560,
            downscaled_ ? 1080 : 1440,
            bitrate_changed,
            resolution_changed,
            coarse_mode_,
            base_rtt_ms_,
            recommendedMaxFps(),
        };
    }

    WanAbrConfig config_;
    Now now_;
    int target_bitrate_kbps_;
    int output_bitrate_kbps_;
    int requested_fps_{60};
    VideoQualityMode quality_{VideoQualityMode::Clarity};
    bool expedite_ramp_{};
    bool coarse_mode_{false};
    bool downscaled_{false};
    double base_rtt_ms_{0.0};
    std::deque<std::pair<Clock::time_point, double>> rtt_window_;
    std::optional<Clock::time_point> last_sample_;
    std::optional<Clock::time_point> congested_since_;
    std::optional<Clock::time_point> queue_since_;
    std::optional<Clock::time_point> healthy_since_;
    std::optional<Clock::time_point> below_downscale_since_;
    std::optional<Clock::time_point> above_upscale_since_;
    std::optional<Clock::time_point> last_resolution_change_;
    std::optional<Clock::time_point> last_coarse_change_;
};

} // namespace lanremote
