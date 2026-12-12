#pragma once

#include "core/frame_pacing.hpp"

#include <spdlog/spdlog.h>
#include <cstdlib>

namespace lanremote {

struct PresentationStats {
    using Clock = ActiveFrameIntervals::Clock;
    const bool enabled = std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS") != nullptr;
    Clock::time_point start = enabled ? Clock::now() : Clock::time_point{};
    ActiveFrameIntervals intervals;
    std::size_t frames{}, dropped{}, uploads{};
    double uploadMs{};

    void presented(const char* backend, const char* dropMetric, Clock::time_point now) {
        intervals.record(now);
        ++frames;
        const double seconds = std::chrono::duration<double>(now - start).count();
        if (seconds < 1) return;
        const auto p = summarizeFrameIntervals(intervals.samples);
        spdlog::info("{} present_fps={:.1f} active_intervals={} P50_ms={:.2f} P95_ms={:.2f} P99_ms={:.2f} "
                     "over_50ms_pct={:.2f} {}={} avg_upload_ms={:.2f}",
                     backend, frames / seconds, intervals.samples.size(), p[0], p[1], p[2],
                     intervals.slowPercent(), dropMetric, dropped, uploads ? uploadMs / uploads : 0.0);
        intervals.samples.clear();
        start = now;
        frames = dropped = uploads = 0;
        uploadMs = 0;
    }
};

} // namespace lanremote
