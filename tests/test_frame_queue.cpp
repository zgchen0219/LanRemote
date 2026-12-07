#include "net/frame_queue.hpp"

#include <atomic>
#include <gtest/gtest.h>
#include <latch>
#include <thread>

namespace lanremote {
namespace {

using namespace std::chrono_literals;

EncodedVideoPacket frame(std::int64_t pts, bool key = false) {
    return {pts, key, 640, 360, "h264", {0, 0, 1, 0x65}};
}

TEST(FrameQueue, FullQueueDropsOldestPredictiveFrameAndRequestsIdr) {
    FrameQueue queue;
    ASSERT_TRUE(queue.push(frame(1)));
    ASSERT_TRUE(queue.push(frame(2)));
    ASSERT_TRUE(queue.push(frame(3)));
    EXPECT_EQ(queue.stats().dropped_frames, 1U);
    EXPECT_TRUE(queue.consumeIdrNeeded());
    EXPECT_FALSE(queue.consumeIdrNeeded());
    EXPECT_EQ(queue.pop(0ms), frame(2));
    EXPECT_EQ(queue.pop(0ms), frame(3));
    EXPECT_FALSE(queue.pop(1ms));
}

TEST(FrameQueue, KeyframeReplacesBacklogAndQueuePreservesPendingKeyframe) {
    FrameQueue queue;
    ASSERT_TRUE(queue.push(frame(1, true)));
    ASSERT_TRUE(queue.push(frame(2)));
    ASSERT_TRUE(queue.push(frame(3)));
    EXPECT_EQ(queue.pop(0ms), frame(1, true));
    ASSERT_TRUE(queue.push(frame(4)));
    ASSERT_TRUE(queue.push(frame(5, true)));
    EXPECT_EQ(queue.stats().dropped_frames, 3U);
    EXPECT_TRUE(queue.stats().idr_needed);
    EXPECT_EQ(queue.pop(0ms), frame(5, true));
    EXPECT_FALSE(queue.pop(0ms));

    FrameQueue one(1);
    ASSERT_TRUE(one.push(frame(6, true)));
    EXPECT_FALSE(one.push(frame(7)));
    EXPECT_EQ(one.pop(0ms), frame(6, true));
    EXPECT_EQ(one.stats().dropped_frames, 1U);
}

TEST(FrameQueue, ConcurrentProducerAndConsumerDrainOnClose) {
    FrameQueue queue;
    std::atomic<std::size_t> received{};
    std::atomic<bool> ordered{true};
    std::latch consumerStarted(1);
    std::jthread consumer([&] {
        consumerStarted.count_down();
        std::int64_t last = -1;
        while (const auto item = queue.pop(5s)) {
            if (item->pts_us <= last) {
                ordered = false;
            }
            last = item->pts_us;
            ++received;
        }
    });
    std::jthread producer([&] {
        consumerStarted.wait();
        for (std::int64_t pts = 0; pts < 1000; ++pts) {
            queue.push(frame(pts));
        }
        queue.close();
    });
    producer.join();
    consumer.join();
    EXPECT_TRUE(ordered);
    EXPECT_GT(received.load(), 0U);
    EXPECT_EQ(received + queue.stats().dropped_frames, 1000U);
    EXPECT_TRUE(queue.stats().closed);
    EXPECT_FALSE(queue.push(frame(1001)));
    EXPECT_FALSE(queue.pop(0ms));
}

} // namespace
} // namespace lanremote
