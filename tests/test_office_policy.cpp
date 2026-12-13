#include "codec/decoder.hpp"
#include "codec/encoder.hpp"
#include "core/cursor_visibility.hpp"
#include "core/frame_pacer.hpp"
#include "core/host_idle.hpp"
#include "core/mouse_coalescer.hpp"
#include "core/keycode_map.hpp"
#include "core/office_keys.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"
#include "ui/video_mailbox.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Action = IdleFrameAction;

RawVideoFrame colorFrame(int width, int height) {
    RawVideoFrame frame{0, width, height, PixelFormat::BGRA, {}};
    frame.data.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::size_t i = 0; i < frame.data.size(); ++i) {
        frame.data[i] = static_cast<std::uint8_t>((i % 4 == 3) ? 255 : i / 9 % 239);
    }
    return frame;
}

TEST(VideoFramePacerPolicy, SteadyStreamHasZeroAddedDelayAndBurstsPaceFreshFrames) {
    VideoFramePacer pacer(16'667us, 2);
    const VideoFramePacer::Clock::time_point t0{};
    auto mk = [](std::int64_t pts) {
        return RawVideoFrame{pts, 64, 64, PixelFormat::NV12, {}, ColorMatrix::Bt709};
    };

    // Steady 60 fps stream: immediate zero-delay presentation.
    auto f0 = pacer.push(mk(0), t0);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->pts_us, 0);
    pacer.markPresented(t0);
    EXPECT_FALSE(pacer.delayUntilDue(t0).has_value());

    auto f1 = pacer.push(mk(1), t0 + 16ms);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->pts_us, 1);
    pacer.markPresented(t0 + 16ms);

    // WAN burst: 4 frames arrive in 2ms -> keep only the 2 freshest frames and pace across refreshes.
    EXPECT_FALSE(pacer.push(mk(2), t0 + 17ms).has_value());
    EXPECT_FALSE(pacer.push(mk(3), t0 + 17'500us).has_value());
    EXPECT_FALSE(pacer.push(mk(4), t0 + 18ms).has_value());
    EXPECT_FALSE(pacer.push(mk(5), t0 + 18'500us).has_value());
    EXPECT_EQ(pacer.pendingCount(), 2U);
    const auto wait1 = pacer.delayUntilDue(t0 + 18'500us);
    ASSERT_TRUE(wait1.has_value());
    EXPECT_GT(wait1->count(), 0);
    EXPECT_FALSE(pacer.popDue(t0 + 25ms).has_value());

    auto paced1 = pacer.popDue(t0 + 33ms);
    ASSERT_TRUE(paced1.has_value());
    EXPECT_EQ(paced1->pts_us, 4);
    pacer.markPresented(t0 + 33ms);
    EXPECT_EQ(pacer.pendingCount(), 1U);

    auto paced2 = pacer.popDue(t0 + 50ms);
    ASSERT_TRUE(paced2.has_value());
    EXPECT_EQ(paced2->pts_us, 5);
    pacer.markPresented(t0 + 50ms);
    EXPECT_EQ(pacer.pendingCount(), 0U);
    EXPECT_FALSE(pacer.delayUntilDue(t0 + 50ms).has_value());
}

TEST(VideoFramePacerPolicy, SkippedPresentRetriesTailFrameAndPrefersNewerFrame) {
    VideoFramePacer pacer(16'667us, 2);
    const VideoFramePacer::Clock::time_point t0{};
    auto mk = [](std::int64_t pts) {
        return RawVideoFrame{pts, 64, 64, PixelFormat::NV12, {}, ColorMatrix::Bt709};
    };

    ASSERT_TRUE(pacer.push(mk(10), t0).has_value());
    pacer.markSkipped(t0);
    EXPECT_TRUE(pacer.retryPending());
    const auto delay = pacer.delayUntilDue(t0);
    ASSERT_TRUE(delay.has_value());
    EXPECT_GE(delay->count(), 4);
    EXPECT_FALSE(pacer.consumeRetryDue(t0 + 2ms));
    EXPECT_TRUE(pacer.consumeRetryDue(t0 + 9ms));
    pacer.markPresented(t0 + 9ms);
    EXPECT_FALSE(pacer.retryPending());

    // If a newer frame arrives during a skip retry window, prefer the newer frame instead of retrying stale frame.
    ASSERT_TRUE(pacer.push(mk(11), t0 + 30ms).has_value());
    pacer.markSkipped(t0 + 30ms);
    EXPECT_FALSE(pacer.push(mk(12), t0 + 32ms).has_value());
    EXPECT_FALSE(pacer.retryPending());
    EXPECT_FALSE(pacer.consumeRetryDue(t0 + 40ms));
    auto newer = pacer.popDue(t0 + 47ms);
    ASSERT_TRUE(newer.has_value());
    EXPECT_EQ(newer->pts_us, 12);
}

TEST(VideoFramePacerPolicy, AnchoredPacingEliminatesTimerJitterDrift) {
    constexpr auto refresh = 16'667us;
    constexpr auto jitter = 2'500us;
    const VideoFramePacer::Clock::time_point start{};
    VideoFramePacer pacer(refresh, 2);
    auto make = [](std::int64_t pts) {
        return RawVideoFrame{pts, 64, 64, PixelFormat::NV12, {}, ColorMatrix::Bt709};
    };
    ASSERT_TRUE(pacer.push(make(0), start));
    pacer.markPresented(start);

    const auto firstPresented = start + refresh + jitter;
    auto presented = start;
    for (int frame = 1; frame <= 60; ++frame) {
        SCOPED_TRACE(frame);
        const auto due = start + frame * refresh;
        const auto arrival = due - refresh + 5ms;
        EXPECT_FALSE(pacer.push(make(frame), arrival));
        EXPECT_FALSE(pacer.popDue(due - 1'001us));
        presented = due + jitter;
        const auto next = pacer.popDue(presented);
        ASSERT_TRUE(next);
        EXPECT_EQ(next->pts_us, frame);
        pacer.markPresented(presented);
        EXPECT_EQ(pacer.pendingCount(), 0u);
    }
    const auto elapsed = presented - start;
    EXPECT_GE(elapsed, 1s);
    EXPECT_LT(elapsed - 1s, 3ms);
    EXPECT_NEAR(59.0 / std::chrono::duration<double>(presented - firstPresented).count(), 60.0, 0.01);

    EXPECT_FALSE(pacer.push(make(61), presented + 1ms));
    EXPECT_FALSE(pacer.push(make(62), presented + 2ms));
    const auto resumed = presented + 200ms;
    const auto first = pacer.popDue(resumed);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->pts_us, 61);
    pacer.markPresented(resumed);
    EXPECT_FALSE(pacer.popDue(resumed));
    EXPECT_FALSE(pacer.popDue(resumed + refresh - 1'001us));
    const auto second = pacer.popDue(resumed + refresh);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->pts_us, 62);
}

TEST(VideoFramePacerPolicy, PendingPaintCoalescesToNewestAndKeepsTail) {
    const VideoFramePacer::Clock::time_point start{};
    VideoFramePacer pacer;
    auto make = [](std::int64_t pts) {
        return RawVideoFrame{pts, 64, 64, PixelFormat::NV12, {}};
    };
    ASSERT_TRUE(pacer.push(make(0), start));
    EXPECT_FALSE(pacer.push(make(1), start + 17ms, true));
    EXPECT_FALSE(pacer.push(make(2), start + 34ms, true));
    EXPECT_EQ(pacer.pendingCount(), 1u);
    pacer.markPresented(start + 35ms);
    EXPECT_FALSE(pacer.popDue(start + 50ms));
    const auto tail = pacer.popDue(start + 52ms);
    ASSERT_TRUE(tail);
    EXPECT_EQ(tail->pts_us, 2);
}

TEST(VideoFramePacerPolicy, ExistingSteadyAndSkipTestsPass) {
    const VideoFramePacer::Clock::time_point start{};
    VideoFramePacer pacer(16'667us);
    auto make = [](std::int64_t pts) {
        return RawVideoFrame{pts, 64, 64, PixelFormat::NV12, {}};
    };
    ASSERT_TRUE(pacer.push(make(0), start));
    pacer.markPresented(start);
    ASSERT_TRUE(pacer.push(make(1), start + 17ms));
    pacer.markSkipped(start + 17ms);
    EXPECT_FALSE(pacer.push(make(2), start + 19ms));
    EXPECT_FALSE(pacer.consumeRetryDue(start + 26ms));
    const auto replacement = pacer.popDue(start + 26ms);
    ASSERT_TRUE(replacement);
    EXPECT_EQ(replacement->pts_us, 2);
    pacer.markPresented(start + 26ms);
    EXPECT_TRUE(pacer.push(make(3), start + 43ms));
}

TEST(VideoMailboxPolicy, KeepsNewestFrameDuringBackpressureAndStopsAtIdle) {
    VideoMailbox<int> mailbox;
    const VideoMailbox<int>::Clock::time_point start{};
    mailbox.submit(0, start);
    for (int frame = 1; frame <= 100; ++frame) {
        EXPECT_EQ(mailbox.submit(frame, start + 1ms), frame - 1);
    }
    EXPECT_FALSE(mailbox.take(false));
    EXPECT_TRUE(mailbox.hasPending());
    EXPECT_FALSE(mailbox.idle(start + 500ms));
    EXPECT_TRUE(mailbox.idle(start + 501ms));
    EXPECT_EQ(mailbox.take(true), 100);
    EXPECT_FALSE(mailbox.take(true));
}

TEST(VideoMailboxPolicy, ClearInvalidatesInFlightRetryAcrossRepeatedLifecycles) {
    const VideoMailbox<int>::Clock::time_point start{};
    for (int run = 0; run < 100; ++run) {
        VideoMailbox<int> mailbox;
        const auto generation = mailbox.generation();
        mailbox.submit(1, start);
        ASSERT_EQ(mailbox.take(true), 1);
        mailbox.submit(2, start);
        mailbox.restore(1, generation);
        EXPECT_EQ(mailbox.clear(), 2);
        mailbox.restore(1, generation);
        EXPECT_FALSE(mailbox.hasPending());
        EXPECT_FALSE(mailbox.idle(start + 500ms));
        mailbox.submit(3, start + 501ms);
        ASSERT_EQ(mailbox.take(true), 3);
        mailbox.restore(3, mailbox.generation());
        EXPECT_EQ(mailbox.take(true), 3);
    }
}

TEST(HostIdlePolicy, NativeMacFramesRespectRefreshCooldownAndRefine) {
    HostIdleScheduler idle({300ms, 0ms, 1, 80ms, 2500ms});
    RawVideoFrame frame{0, 64, 64, PixelFormat::NV12, {}, ColorMatrix::Bt601, {}, std::make_shared<int>()};
    const HostIdleScheduler::Clock::time_point start{};
    auto action = [&](auto time, bool captured) { return idle.consider(frame, false, start + time, captured); };
    EXPECT_EQ(action(0ms, true), Action::Encode);
    EXPECT_EQ(action(300ms, true), Action::Encode);
    EXPECT_EQ(action(600ms, false), Action::Refresh);
    EXPECT_EQ(action(680ms, false), Action::Encode);
    EXPECT_EQ(action(681ms, false), Action::Skip);
    EXPECT_EQ(action(700ms, true), Action::Encode);
    EXPECT_EQ(action(1000ms, false), Action::Encode);
    EXPECT_TRUE(idle.isIdle());
    EXPECT_EQ(action(1080ms, false), Action::Encode);
    EXPECT_EQ(action(1081ms, false), Action::Skip);
    EXPECT_EQ(action(2800ms, true), Action::Encode);
    EXPECT_EQ(action(3100ms, false), Action::Refresh);
}

TEST(CursorVisibility, OnlyHidesOverAnActiveVideoFrame) {
    EXPECT_TRUE(shouldHideLocalCursor(true, true, true, true));
    EXPECT_FALSE(shouldHideLocalCursor(true, true, false, true)); // Black bars or pointer left.
    EXPECT_FALSE(shouldHideLocalCursor(true, true, true, false)); // Focus lost.
    EXPECT_FALSE(shouldHideLocalCursor(false, true, true, true)); // Toolbar disabled.
    EXPECT_FALSE(shouldHideLocalCursor(true, false, true, true)); // Display reset or disconnected.
    EXPECT_TRUE(shouldHideLocalCursor(true, true, true, true)); // Focus and picture restored.
}

TEST(CursorVisibility, OffloadModeSelectsRemoteShapeAndRestoresOutside) {
    using enum CursorVisibility;
    EXPECT_EQ(cursorVisibility(true, true, true, true, true, false, true), UseRemoteShape);
    EXPECT_EQ(cursorVisibility(true, true, true, true, true, false, false), HideLocal);
    EXPECT_EQ(cursorVisibility(true, true, false, true, true, false, true), UseLocalDefault);
    EXPECT_EQ(cursorVisibility(true, true, true, false, true, false, true), UseLocalDefault);
    EXPECT_EQ(cursorVisibility(true, false, true, true, true, false, true), UseLocalDefault);
    EXPECT_EQ(cursorVisibility(true, true, true, true, false, true, true), HideLocal);
    EXPECT_EQ(cursorVisibility(false, true, true, true, false, true, true), UseLocalDefault);
    EXPECT_EQ(cursorVisibility(true, true, true, true, false, false, true), UseLocalDefault);
}

TEST(MouseMoveCoalescer, KeepsFinalPositionAndFlushesBeforeOrderingBoundaries) {
    MouseMoveCoalescer coalescer;
    std::vector<MouseEvent> sent;
    const auto send = [&](const MouseEvent& event) { sent.push_back(event); };
    const MouseMoveCoalescer::Clock::time_point start{};
    auto move = [](float x, std::uint32_t display = 1) {
        return MouseEvent{display, MouseEventKind::Move, x, .5f, MouseButton::None, 0, 0, false};
    };
    coalescer.submit(move(.1f), start, send);
    coalescer.submit(move(.2f), start + 2ms, send);
    coalescer.submit(move(.3f), start + 3ms, send);
    ASSERT_EQ(sent.size(), 1U);
    ASSERT_EQ(coalescer.deadline(), start + 8ms);
    coalescer.flush(start + 8ms, send);
    EXPECT_EQ(sent.back(), move(.3f));
    EXPECT_FALSE(coalescer.deadline());

    auto time = start + 8ms;
    for (auto kind : {MouseEventKind::ButtonDown, MouseEventKind::ButtonUp, MouseEventKind::Scroll}) {
        coalescer.submit(move(.6f), time + 1ms, send);
        auto event = move(.8f);
        event.event_kind = kind;
        coalescer.submit(event, time + 2ms, send);
        EXPECT_EQ(sent[sent.size()-2], move(.6f));
        EXPECT_EQ(sent.back(), event);
        time += 2ms;
    }
    coalescer.submit(move(.7f), time + 1ms, send);
    coalescer.submit(move(.4f, 2), time + 2ms, send);
    EXPECT_EQ(sent.back(), move(.7f));
    coalescer.flush(time + 10ms, send);
    EXPECT_EQ(sent.back(), move(.4f, 2));
}

TEST(MouseMoveCoalescer, UsesFourMillisecondDeadlineWhenConfigured) {
    MouseMoveCoalescer coalescer(4ms);
    const MouseMoveCoalescer::Clock::time_point start{};
    std::vector<MouseEvent> sent;
    const auto send = [&](const MouseEvent& event) { sent.push_back(event); };
    MouseEvent move{1, MouseEventKind::Move, .1f, .5f, MouseButton::None, 0, 0, false};
    coalescer.submit(move, start, send);
    move.norm_x = .2f;
    coalescer.submit(move, start + 3ms, send);
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(coalescer.deadline(), start + 4ms);
    move.norm_x = .3f;
    coalescer.submit(move, start + 4ms, send);
    ASSERT_EQ(sent.size(), 2U);
    EXPECT_EQ(sent.back(), move);
    EXPECT_FALSE(coalescer.deadline());
}

TEST(MousePositionDelta, MeasuresDragDisplacementsAndResetsAtDisplayChanges) {
    MousePositionDelta tracker;
    EXPECT_EQ(tracker.update(7, 100, 200), std::make_pair(0LL, 0LL));
    EXPECT_EQ(tracker.update(7, 112.25, 195.8), std::make_pair(12LL, -4LL));
    EXPECT_EQ(tracker.update(7, 111, 197.7), std::make_pair(-1LL, 2LL));
    EXPECT_EQ(tracker.update(8, 700, 680), std::make_pair(0LL, 0LL));
    tracker.reset();
    EXPECT_EQ(tracker.update(8, 100, 80), std::make_pair(0LL, 0LL));
}

TEST(HostIdlePolicy, HardwareUpdatesDoNotHashPixelsAndRetainedSurfaceRefreshes) {
    HostIdleScheduler scheduler({300ms, 1s});
    RawVideoFrame frame{0, 640, 360, PixelFormat::NV12, {}, ColorMatrix::Bt709, std::make_shared<int>(0)};
    const HostIdleScheduler::Clock::time_point start{};
    EXPECT_EQ(scheduler.consider(frame, false, start, true), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 299ms, true), Action::Encode);
    EXPECT_EQ(scheduler.nextDeadline(), start + 599ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 599ms, false), Action::Refresh);
    EXPECT_EQ(scheduler.consider(frame, false, start + 700ms, false), Action::Skip);
}

TEST(HostIdlePolicy, StaticIdrSchedulesTwoRefinementsBeforeKeepalive) {
    HostIdleScheduler scheduler({300ms, 1s, 2, 80ms});
    const auto frame = colorFrame(320, 180);
    const HostIdleScheduler::Clock::time_point start{};
    EXPECT_EQ(scheduler.consider(frame, false, start), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 300ms), Action::Refresh);
    EXPECT_EQ(scheduler.nextDeadline(), start + 380ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 379ms, false), Action::Skip);
    EXPECT_EQ(scheduler.consider(frame, false, start + 380ms, false), Action::Encode);
    EXPECT_EQ(scheduler.nextDeadline(), start + 460ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 459ms, false), Action::Skip);
    EXPECT_EQ(scheduler.consider(frame, false, start + 460ms, false), Action::Encode);
    EXPECT_EQ(scheduler.nextDeadline(), start + 1460ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1459ms, false), Action::Skip);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1460ms, false), Action::Encode);

    scheduler.reset();
    EXPECT_EQ(scheduler.consider(frame, false, start), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 300ms), Action::Refresh);
    scheduler.noteActivity(start + 320ms);
    EXPECT_FALSE(scheduler.isIdle());
    EXPECT_EQ(scheduler.nextDeadline(), start + 620ms);
}

TEST(HostIdlePolicy, TwentyStaticFramesProduceOneRefreshAndWakeImmediately) {
    HostIdleScheduler scheduler({60ms, 1000ms});
    auto frame = colorFrame(320, 180);
    const HostIdleScheduler::Clock::time_point start{};
    int sent{};
    int refreshed{};
    EXPECT_FALSE(scheduler.nextDeadline());
    for (int i = 0; i < 20; ++i) {
        const auto action = scheduler.consider(frame, false, start + i * 10ms);
        sent += action != Action::Skip;
        refreshed += action == Action::Refresh;
        if (i == 0) {
            EXPECT_EQ(scheduler.nextDeadline(), start + 60ms);
        }
    }
    EXPECT_LT(sent, 20 / 2);
    EXPECT_EQ(refreshed, 1);
    EXPECT_EQ(scheduler.nextDeadline(), start + 1060ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1059ms), Action::Skip);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1060ms), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1061ms), Action::Skip);

    frame.data.front() ^= 0xff;
    EXPECT_EQ(scheduler.consider(frame, false, start + 1070ms), Action::Encode);
    EXPECT_EQ(scheduler.nextDeadline(), start + 1130ms);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1130ms), Action::Refresh);
    EXPECT_EQ(scheduler.consider(frame, true, start + 1131ms), Action::Encode);
    EXPECT_EQ(scheduler.nextDeadline(), start + 1191ms);
}

TEST(HostIdlePolicy, FormatChangeAndResetWakeWithoutKeepalive) {
    HostIdleScheduler scheduler({1ms, 0ms});
    auto frame = colorFrame(320, 180);
    const HostIdleScheduler::Clock::time_point start{};
    EXPECT_EQ(scheduler.consider(frame, false, start), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 1ms), Action::Refresh);
    EXPECT_FALSE(scheduler.nextDeadline());
    EXPECT_EQ(scheduler.consider(frame, false, start + 2s), Action::Skip);

    frame.color_matrix = ColorMatrix::Bt601;
    EXPECT_EQ(scheduler.consider(frame, false, start + 2s), Action::Encode);
    EXPECT_EQ(scheduler.consider(frame, false, start + 2001ms), Action::Refresh);
    auto resized = colorFrame(640, 360);
    EXPECT_EQ(scheduler.consider(resized, false, start + 2002ms), Action::Encode);
    scheduler.reset();
    EXPECT_FALSE(scheduler.nextDeadline());
    EXPECT_EQ(scheduler.consider(resized, false, start + 2003ms), Action::Encode);
}

TEST(HostIdlePolicy, Reports2kAnd4kChangeSamplingTime) {
    for (const auto& [width, height] : {std::pair{2560, 1440}, std::pair{3840, 2160}}) {
        HostIdleScheduler scheduler;
        auto first = colorFrame(width, height);
        auto second = first;
        second.data.back() ^= 0x77;
        constexpr int iterations = 200;
        const auto start = HostIdleScheduler::Clock::now();
        for (int index = 0; index < iterations; ++index) {
            const auto& next = index % 2 == 0 ? first : second;
            ASSERT_EQ(scheduler.consider(next), Action::Encode);
        }
        const auto elapsed = std::chrono::duration<double, std::milli>(HostIdleScheduler::Clock::now() - start);
        std::cout << "Average " << width << 'x' << height << " BGRA change sampling: "
                  << elapsed.count() / iterations << " ms\n";
    }
}

bool hasIdr(const EncodedVideoPacket& packet) {
    for (std::size_t index = 0; index + 3 < packet.data.size(); ++index) {
        if (packet.data[index] == 0 && packet.data[index + 1] == 0 && packet.data[index + 2] == 1 &&
            (packet.data[index + 3] & 0x1f) == 5) {
            return true;
        }
    }
    return false;
}

TEST(HostIdlePolicy, StaticRefreshIsIndependentAndResumesWithoutDiscardingFrames) {
    auto frame = colorFrame(640, 360);
    Encoder encoder({frame.width, frame.height, 60, 8000, frame.format});
    Decoder decoder;
    std::vector<EncodedVideoPacket> active;
    for (int i = 0; i < 3; ++i) {
        frame.pts_us = 16'667 * i;
        auto packets = encoder.encode(frame, i == 0);
        std::ranges::move(packets, std::back_inserter(active));
    }
    ASSERT_FALSE(active.empty());

    frame.pts_us = 300'000;
    const auto refresh = encoder.encodeStaticFrame(frame);
    ASSERT_EQ(refresh.size(), 1U);
    EXPECT_EQ(refresh.front().pts_us, frame.pts_us);
    EXPECT_TRUE(refresh.front().is_keyframe);
    EXPECT_TRUE(hasIdr(refresh.front()));

    std::vector<EncodedVideoPacket> resumed;
    for (int i = 1; i <= 3; ++i) {
        frame.pts_us = 300'000 + 16'667 * i;
        auto packets = encoder.encode(frame);
        std::ranges::move(packets, std::back_inserter(resumed));
    }
    auto finalPackets = encoder.flush();
    std::ranges::move(finalPackets, std::back_inserter(resumed));
    ASSERT_EQ(resumed.size(), 3U);
    EXPECT_GT(resumed.front().pts_us, refresh.front().pts_us);
    EXPECT_FALSE(resumed.front().is_keyframe);
    EXPECT_FALSE(hasIdr(resumed.front()));

    std::vector<RawVideoFrame> decoded;
    for (const auto* packets : {&active, &resumed}) {
        if (packets == &resumed) {
            auto output = decoder.decode(refresh.front());
            std::ranges::move(output, std::back_inserter(decoded));
        }
        for (const auto& packet : *packets) {
            auto output = decoder.decode(packet);
            std::ranges::move(output, std::back_inserter(decoded));
        }
    }
    auto finalFrames = decoder.flush();
    std::ranges::move(finalFrames, std::back_inserter(decoded));
    EXPECT_TRUE(std::ranges::any_of(decoded, [&](const RawVideoFrame& value) {
        return value.pts_us == refresh.front().pts_us && value.width == frame.width && value.height == frame.height;
    }));
    EXPECT_TRUE(std::ranges::any_of(decoded, [&](const RawVideoFrame& value) {
        return value.pts_us == resumed.front().pts_us && !value.data.empty();
    }));
}

class IdleCapture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override {
        return {{1, "Idle display", 640, 360, 1.0f, true}};
    }

    void start(std::uint32_t, unsigned, FrameCallback callback) override {
        {
            std::lock_guard lock(mutex_);
            callback_ = std::move(callback);
        }
        changed_.notify_all();
    }

    void stop() override {
        std::lock_guard lock(mutex_);
        callback_ = {};
    }

    bool waitForStart() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 2s, [&] { return static_cast<bool>(callback_); });
    }

    void push(const RawVideoFrame& frame) {
        std::lock_guard lock(mutex_);
        callback_(frame);
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    FrameCallback callback_;
};

class IdleInput final : public IInputInjector {
public:
    void injectMouse(const MouseEvent&) override {}
    void injectKey(const KeyEvent&) override {}
};

class IdleTestDirectory {
public:
    IdleTestDirectory() : path(std::filesystem::temp_directory_path() / ("lanremote-idle-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }

    ~IdleTestDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    const std::filesystem::path path;
};

TEST(HostIdlePolicy, RealMediaSendsStaticIdrAndWakesOnDamageOrControlInput) {
    const IdleTestDirectory temp;
    TlsContext hostIdentity(temp.path / "host");
    TlsContext viewerIdentity(temp.path / "viewer");
    TrustStore trust(temp.path / "host");
    IdleCapture capture;
    IdleInput input;
    SessionHost host(capture, input, hostIdentity, trust, {60ms, 2s, 2, 80ms, 1ms});
    host.start("452892", "127.0.0.1", 0);

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<EncodedVideoPacket> received;
    const auto hostFingerprint = hostIdentity.getCertFingerprintSha256();
    const auto viewerFingerprint = viewerIdentity.getCertFingerprintSha256();
    TlsClient viewer(viewerIdentity);
    auto control = viewer.connect("127.0.0.1", host.port(), hostFingerprint);
    control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "control"}, {"device_name", "Idle viewer"}}));
    const auto challenge = session::expect(*control, MsgType::AuthChallenge);
    const auto nonce = challenge.at("nonce_hex").get<std::string>();
    control->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"hmac_hex", computeAuthHmac("452892", nonce, hostFingerprint, viewerFingerprint)},
         {"client_fingerprint", viewerFingerprint}}));
    const auto result = session::expect(*control, MsgType::AuthResult);
    ASSERT_TRUE(result.at("ok").get<bool>());

    auto media = viewer.connect("127.0.0.1", host.port(), hostFingerprint);
    media->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "media"}, {"session_id", result.at("session_id")}}));
    media->startAsync([&](Packet packet) {
        if (packet.header.type == MsgType::VideoFrame) {
            {
                std::lock_guard lock(mutex);
                received.push_back(decodeVideoFrame(packet.payload));
            }
            changed.notify_all();
        }
    });
    ASSERT_TRUE(capture.waitForStart());

    auto frame = colorFrame(640, 360);
    capture.push(frame);
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, 2s, [&] { return !received.empty(); }));
        EXPECT_TRUE(hasIdr(received.front()));
    }
    for (int index = 1; index < 20; ++index) {
        frame.pts_us = index * 16'667;
        capture.push(frame);
        std::this_thread::sleep_for(17ms);
    }
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, 700ms, [&] {
            return std::ranges::count_if(received, hasIdr) >= 2;
        }));
        EXPECT_LT(received.size(), 10U);
    }

    frame.pts_us = 1'000'000;
    frame.data.front() ^= 0xff;
    capture.push(frame);
    {
        std::unique_lock lock(mutex);
        // Detect the visual change before the two-second keepalive deadline.
        ASSERT_TRUE(changed.wait_for(lock, 700ms, [&] {
            return std::ranges::any_of(received, [&](const EncodedVideoPacket& packet) {
                return packet.pts_us == frame.pts_us;
            });
        }));
        // Wait for the newly changed frame to become idle and refresh once.
        ASSERT_TRUE(changed.wait_for(lock, 700ms, [&] {
            return !received.empty() && received.back().pts_us > frame.pts_us && hasIdr(received.back());
        }));

        const auto lastIdlePts = received.back().pts_us;
        lock.unlock();
        control->sendPacket(makePacket(MsgType::MouseEvent, 0,
            encodeMouseEvent({1, MouseEventKind::Move, 0.5f, 0.5f, MouseButton::None, 0, 0, false})));
        lock.lock();
        // An input event wakes the encoder even without another capture callback.
        EXPECT_TRUE(changed.wait_for(lock, 700ms, [&] {
            return !received.empty() && received.back().pts_us > lastIdlePts;
        }));
    }
    media->close();
    control->close();
    host.stop();
}

TEST(OfficeKeyPolicy, DeferredPrimaryModifierDoesNotLeakOnSecondaryModifierPress) {
    OfficeKeyTracker tracker(OsType::MacOS, OsType::Linux, true);
    const auto press = [&] {
        EXPECT_TRUE(tracker.process({hid::LeftMeta, true, ModLeftMeta}).empty());
        EXPECT_EQ(tracker.process({hid::LeftShift, true, ModLeftMeta | ModLeftShift}),
                  (std::vector<KeyEvent>{{hid::LeftShift, true, ModLeftShift}}));
    };
    press();
    EXPECT_EQ(tracker.reconcileModifiers(0), (std::vector<KeyEvent>{{hid::LeftShift, false, 0}}));
    EXPECT_TRUE(tracker.releaseAll().empty());
    press();
    EXPECT_EQ(tracker.process({hid::Z, true, ModLeftMeta | ModLeftShift}),
              (std::vector<KeyEvent>{{hid::Z, true, ModLeftCtrl | ModLeftShift}}));
    EXPECT_TRUE(tracker.reconcileModifiers(ModLeftMeta | ModLeftShift).empty());
    EXPECT_EQ(tracker.process({hid::Z, false, ModLeftMeta | ModLeftShift}),
              (std::vector<KeyEvent>{{hid::Z, false, ModLeftCtrl | ModLeftShift},
                                     {hid::LeftCtrl, false, ModLeftShift}}));
    tracker.process({hid::LeftShift, false, ModLeftMeta});
    tracker.process({hid::LeftMeta, false, 0});
    EXPECT_TRUE(tracker.releaseAll().empty());
}

TEST(OfficeKeyPolicy, ReconcileModifiersReleasesStaleModifiersWithoutTouchingActiveKeys) {
    OfficeKeyTracker tracker(OsType::Linux, OsType::MacOS, true);
    EXPECT_TRUE(tracker.process({hid::RightCtrl, true, ModRightCtrl}).empty());
    EXPECT_EQ(tracker.process({hid::RightShift, true, ModRightShift | ModRightCtrl}),
              (std::vector<KeyEvent>{{hid::RightShift, true, ModRightShift}}));
    tracker.process({hid::LeftAlt, true, ModRightShift | ModLeftAlt});
    EXPECT_TRUE(tracker.reconcileModifiers(ModLeftAlt, hid::RightShift).empty());
    EXPECT_EQ(tracker.reconcileModifiers(ModLeftAlt),
              (std::vector<KeyEvent>{{hid::RightShift, false, ModLeftAlt}}));
    EXPECT_TRUE(tracker.reconcileModifiers(ModLeftAlt).empty());
    EXPECT_EQ(tracker.reconcileModifiers(0), (std::vector<KeyEvent>{{hid::LeftAlt, false, 0}}));
    EXPECT_TRUE(tracker.releaseAll().empty());
}

TEST(OfficeKeyPolicy, KeyUpRetainsOriginalMappingAfterPhysicalModifierRelease) {
    OfficeKeyTracker tracker(OsType::MacOS, OsType::Linux, true);
    EXPECT_TRUE(tracker.process({hid::LeftMeta, true, ModLeftMeta}).empty());
    EXPECT_EQ(tracker.process({hid::C, true, ModLeftMeta}),
              (std::vector<KeyEvent>{{hid::C, true, ModLeftCtrl}}));
    EXPECT_TRUE(tracker.process({hid::LeftMeta, false, 0}).empty());
    EXPECT_EQ(tracker.process({hid::C, false, 0}),
              (std::vector<KeyEvent>{{hid::C, false, ModLeftCtrl}, {hid::LeftCtrl, false, 0}}));
    EXPECT_TRUE(tracker.releaseAll().empty());
}

TEST(OfficeKeyPolicy, ModeChangeAndFocusLossDrainActualKeys) {
    OfficeKeyTracker tracker(OsType::MacOS, OsType::Linux, true);
    EXPECT_EQ(tracker.process({hid::V, true, ModRightMeta}),
              (std::vector<KeyEvent>{{hid::V, true, ModRightCtrl}}));
    EXPECT_EQ(tracker.configure(OsType::MacOS, OsType::Linux, false),
              (std::vector<KeyEvent>{{hid::V, false, ModRightCtrl}, {hid::RightCtrl, false, 0}}));
    EXPECT_TRUE(tracker.process({hid::V, false, ModRightMeta}).empty());

    EXPECT_EQ(tracker.process({hid::LeftMeta, true, ModLeftMeta}),
              (std::vector<KeyEvent>{{hid::LeftMeta, true, ModLeftMeta}}));
    EXPECT_EQ(tracker.process({hid::C, true, ModLeftMeta}),
              (std::vector<KeyEvent>{{hid::C, true, ModLeftMeta}}));
    EXPECT_EQ(tracker.releaseAll(),
              (std::vector<KeyEvent>{{hid::C, false, ModLeftMeta}, {hid::LeftMeta, false, ModLeftMeta}}));
    EXPECT_TRUE(tracker.releaseAll().empty());
}

} // namespace
} // namespace lanremote
