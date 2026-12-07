#pragma once

#include "net/channel.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <deque>
#include <functional>
#include <optional>
#include <utility>

namespace lanremote {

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
};

class WanAbrController {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;

    static constexpr std::array<int, 4> coarseTiers{1500, 3000, 6000, 12000};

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
        base_rtt_ms_ = 0.0;
        rtt_window_.clear();
        last_sample_.reset();
        congested_since_.reset();
        healthy_since_.reset();
        below_downscale_since_.reset();
        above_upscale_since_.reset();
        last_resolution_change_.reset();
        last_coarse_change_.reset();
    }

    WanAbrDecision sample(const TransportMetrics& metrics) {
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
        const bool pacing_congested = metrics.pacing_rate_bps > 0 &&
            static_cast<double>(metrics.pacing_rate_bps) * config_.bandwidth_headroom < current_bps;
        const bool congested = loss_congested || rtt_congested || pacing_congested;

        const bool low_loss = metrics.loss_rate < config_.loss_ramp_threshold;
        const bool rtt_stable = base_rtt_ms_ <= 0.0 ||
            metrics.smoothed_rtt_ms < base_rtt_ms_ + config_.rtt_ramp_delta_ms;
        const bool queue_drained = metrics.max_queued_bytes == 0 ||
            metrics.queued_bytes * 2 <= metrics.max_queued_bytes;
        const bool pacing_headroom = metrics.pacing_rate_bps == 0 ||
            static_cast<double>(metrics.pacing_rate_bps) * config_.bandwidth_headroom >= current_bps;
        const bool healthy = !congested && low_loss && rtt_stable && queue_drained && pacing_headroom;

        if (congested) {
            healthy_since_.reset();
            if (!congested_since_) {
                congested_since_ = now;
            } else if (now - *congested_since_ >= config_.drop_hold) {
                const int reduced = static_cast<int>(std::lround(static_cast<double>(target_bitrate_kbps_) * config_.drop_factor));
                target_bitrate_kbps_ = std::clamp(reduced, config_.min_bitrate_kbps, config_.max_bitrate_kbps);
                congested_since_ = now;
            }
        } else {
            congested_since_.reset();
            if (healthy) {
                if (!healthy_since_) {
                    healthy_since_ = now;
                } else if (now - *healthy_since_ >= config_.ramp_hold) {
                    int probed = static_cast<int>(std::lround(static_cast<double>(target_bitrate_kbps_) * config_.ramp_factor));
                    if (metrics.pacing_rate_bps > 0) {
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

        bool bitrate_changed = false;
        if (!coarse_mode_) {
            if (output_bitrate_kbps_ != target_bitrate_kbps_) {
                output_bitrate_kbps_ = target_bitrate_kbps_;
                bitrate_changed = true;
            }
        } else {
            const int desired_tier = snapToCoarseTier(target_bitrate_kbps_);
            if (desired_tier != output_bitrate_kbps_ &&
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
            if (target_bitrate_kbps_ < config_.downscale_threshold_kbps) {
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
        if (kbps >= 9000) return coarseTiers[3];
        if (kbps >= 4500) return coarseTiers[2];
        if (kbps >= 2250) return coarseTiers[1];
        return coarseTiers[0];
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
        };
    }

    WanAbrConfig config_;
    Now now_;
    int target_bitrate_kbps_;
    int output_bitrate_kbps_;
    bool coarse_mode_{false};
    bool downscaled_{false};
    double base_rtt_ms_{0.0};
    std::deque<std::pair<Clock::time_point, double>> rtt_window_;
    std::optional<Clock::time_point> last_sample_;
    std::optional<Clock::time_point> congested_since_;
    std::optional<Clock::time_point> healthy_since_;
    std::optional<Clock::time_point> below_downscale_since_;
    std::optional<Clock::time_point> above_upscale_since_;
    std::optional<Clock::time_point> last_resolution_change_;
    std::optional<Clock::time_point> last_coarse_change_;
};

} // namespace lanremote
