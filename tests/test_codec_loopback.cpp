#include "codec/decoder.hpp"
#include "codec/encoder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <gtest/gtest.h>
#include <iostream>
#include <iterator>

namespace lanremote {
namespace {

constexpr int width = 640;
constexpr int height = 360;

RawVideoFrame colorBars(PixelFormat format, int frame_number) {
    const auto size = format == PixelFormat::BGRA ? width * height * 4 : width * height * 3 / 2;
    RawVideoFrame frame{frame_number * 33'333LL, width, height, format, std::vector<std::uint8_t>(size)};
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int pixel = y * width + x;
            if (format == PixelFormat::BGRA) {
                frame.data[4 * pixel] = static_cast<std::uint8_t>(32 + y * 190 / height);
                frame.data[4 * pixel + 1] = (x / 80 + frame_number) % 2 ? 200 : 32;
                frame.data[4 * pixel + 2] = static_cast<std::uint8_t>(40 + x * 180 / width);
                frame.data[4 * pixel + 3] = 255;
            } else {
                frame.data[pixel] = static_cast<std::uint8_t>(32 + (x + y) % 160);
                if (x % 2 == 0 && y % 2 == 0) {
                    const int uv = width * height + y / 2 * width + x;
                    frame.data[uv] = 80 + 10 * frame_number;
                    frame.data[uv + 1] = x < width / 2 ? 150 : 175;
                }
            }
        }
    }
    return frame;
}

bool containsIdr(const std::vector<std::uint8_t>& data) {
    for (std::size_t i = 0; i + 3 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1f) == 5) {
            return true;
        }
    }
    return false;
}

void verifyLoopback(PixelFormat input, std::optional<PixelFormat> output) {
    Encoder encoder({width, height, 30, 4000, input});
    ASSERT_FALSE(encoder.backendName().empty());
    std::cout << "Selected encoder backend: " << encoder.backendName() << '\n';
    ::testing::Test::RecordProperty("encoder_backend", std::string(encoder.backendName()));
    Decoder decoder(output);
    std::vector<EncodedVideoPacket> packets;
    for (int i = 0; i < 4; ++i) {
        auto encoded = encoder.encode(colorBars(input, i), i == 0 || i == 2);
        std::ranges::move(encoded, std::back_inserter(packets));
    }
    auto delayed = encoder.flush();
    std::ranges::move(delayed, std::back_inserter(packets));
    ASSERT_EQ(packets.size(), 4U);
    EXPECT_TRUE(packets[0].is_keyframe);
    EXPECT_TRUE(containsIdr(packets[0].data));
    EXPECT_FALSE(packets[1].is_keyframe);
    EXPECT_TRUE(packets[2].is_keyframe);
    EXPECT_TRUE(containsIdr(packets[2].data));

    std::vector<RawVideoFrame> frames;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        EXPECT_EQ(packets[i].pts_us, static_cast<std::int64_t>(i) * 33'333);
        EXPECT_EQ(packets[i].width, width);
        EXPECT_EQ(packets[i].height, height);
        auto decoded = decoder.decode(packets[i]);
        std::ranges::move(decoded, std::back_inserter(frames));
    }
    auto tail = decoder.flush();
    std::ranges::move(tail, std::back_inserter(frames));
    ASSERT_EQ(frames.size(), packets.size());
    EXPECT_TRUE(decoder.backendName() == "h264_sw" || decoder.backendName() == "h264_videotoolbox" ||
                decoder.backendName() == "h264_vaapi" || decoder.backendName() == "h264_cuda");
    std::cout << "Selected decoder backend: " << decoder.backendName() << '\n';
    ::testing::Test::RecordProperty("decoder_backend", std::string(decoder.backendName()));
    const auto expectedSize = output == PixelFormat::BGRA ? width * height * 4 : width * height * 3 / 2;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        EXPECT_EQ(frame.pts_us, packets[i].pts_us);
        EXPECT_EQ(frame.width, width);
        EXPECT_EQ(frame.height, height);
        if (output) {
            EXPECT_EQ(frame.format, *output);
        } else {
            EXPECT_TRUE(frame.format == PixelFormat::NV12 || frame.format == PixelFormat::YUV420P);
        }
        ASSERT_EQ(frame.data.size(), static_cast<std::size_t>(expectedSize));
        if (output == PixelFormat::BGRA) {
            const auto pixelRange = std::minmax({frame.data[1], frame.data[4 * 90 + 1]});
            EXPECT_GT(pixelRange.second - pixelRange.first, 50);
        } else {
            const auto luma = std::minmax_element(frame.data.begin(), frame.data.begin() + width * height);
            EXPECT_GT(*luma.second - *luma.first, 50);
        }
    }
}

TEST(CodecLoopback, ScalesPackedBgraAndContinuesAfterStaticIdr) {
    constexpr int sourceWidth = 1280;
    constexpr int sourceHeight = 720;
    FrameBufferPool buffers;
    RawVideoFrame frame{0, sourceWidth, sourceHeight, PixelFormat::BGRA,
                        buffers.acquire(sourceWidth * sourceHeight * 4)};
    for (int y = 0; y < sourceHeight; ++y) {
        for (int x = 0; x < sourceWidth; ++x) {
            const auto offset = (y * sourceWidth + x) * 4;
            std::fill_n(frame.data.data() + offset, 4, x < sourceWidth / 2 ? 32 : 232);
        }
    }
    Encoder encoder({640, 360, 60, 8000, PixelFormat::BGRA, ColorMatrix::Bt709, sourceWidth, sourceHeight});
    auto packets = encoder.encode(frame, true);
    frame.pts_us = 300000;
    auto refresh = encoder.encodeStaticFrame(frame);
    std::ranges::move(refresh, std::back_inserter(packets));
    frame.pts_us += 16667;
    auto resumed = encoder.encode(frame);
    std::ranges::move(resumed, std::back_inserter(packets));
    auto tail = encoder.flush();
    std::ranges::move(tail, std::back_inserter(packets));
    ASSERT_EQ(packets.size(), 3U);
    EXPECT_TRUE(containsIdr(packets[1].data));
    EXPECT_FALSE(packets[2].is_keyframe);
    Decoder decoder(std::nullopt);
    for (std::size_t index = 1; index < packets.size(); ++index) {
        auto output = decoder.decode(packets[index]);
        ASSERT_EQ(output.size(), 1U);
        EXPECT_EQ(output[0].width, 640);
        EXPECT_EQ(output[0].height, 360);
        ASSERT_GE(output[0].data.size(), 640U * 360U);
        EXPECT_GT(output[0].data[600] - output[0].data[40], 100);
    }
}

TEST(CodecLoopback, FineStripesStayDistinctAfterStaticIdrAndRefinementFrames) {
    constexpr int sourceWidth = 1920;
    constexpr int sourceHeight = 1080;
    constexpr int scaledWidth = 1280;
    constexpr int scaledHeight = 720;
    FrameBufferPool pool;
    RawVideoFrame source{0, sourceWidth, sourceHeight, PixelFormat::BGRA,
                         pool.acquire(sourceWidth * sourceHeight * 4), ColorMatrix::Bt709};
    for (int y = 0; y < sourceHeight; ++y) {
        for (int x = 0; x < sourceWidth; ++x) {
            // A three-pixel stroke becomes a two-pixel stroke at the target size.
            const auto intensity = static_cast<std::uint8_t>(x % 12 < 3 || y % 36 < 3 ? 24 : 235);
            auto* pixel = source.data.data() + 4 * (y * sourceWidth + x);
            std::fill_n(pixel, 3, intensity);
            pixel[3] = 255;
        }
    }
    Encoder encoder({scaledWidth, scaledHeight, 30, 3000, PixelFormat::BGRA,
                     ColorMatrix::Bt709, sourceWidth, sourceHeight, true, "libx264"});
    auto refresh = encoder.encodeStaticFrame(source);
    ASSERT_EQ(refresh.size(), 1u);
    ASSERT_TRUE(containsIdr(refresh.front().data));
    Decoder decoder(PixelFormat::YUV420P);

    const auto checkContrast = [&](const EncodedVideoPacket& packet) {
        const auto frames = decoder.decode(packet);
        ASSERT_EQ(frames.size(), 1u);
        const auto& frame = frames.front();
        ASSERT_EQ(frame.width, scaledWidth);
        ASSERT_EQ(frame.height, scaledHeight);
        EXPECT_EQ(frame.pts_us, packet.pts_us);
        ASSERT_GE(frame.data.size(), static_cast<std::size_t>(scaledWidth * scaledHeight));
        int contrast{};
        int count{};
        for (int y = 8; y < scaledHeight; y += 24) {
            for (int x = 8; x < scaledWidth - 8; x += 8) {
                contrast += int(frame.data[y * scaledWidth + x + 5]) - int(frame.data[y * scaledWidth + x + 1]);
                ++count;
            }
        }
        EXPECT_GT(static_cast<double>(contrast) / count, 115);
    };
    checkContrast(refresh.front());
    for (int i = 1; i <= 2; ++i) {
        source.pts_us = i * 80'000;
        const auto refinement = encoder.encode(source);
        ASSERT_EQ(refinement.size(), 1u);
        EXPECT_FALSE(refinement.front().is_keyframe);
        EXPECT_FALSE(containsIdr(refinement.front().data));
        checkContrast(refinement.front());
    }
}

TEST(FrameBufferPool, ReusesReleasedFramesButNeverOverwritesLiveFrames) {
    FrameBufferPool pool;
    const std::uint8_t* released{};
    {
        auto first = pool.acquire(4096);
        released = first.data();
        const auto second = pool.acquire(4096);
        EXPECT_NE(second.data(), released);
    }
    auto first = pool.acquire(4096);
    auto second = pool.acquire(4096);
    EXPECT_TRUE(first.data() == released || second.data() == released);
    EXPECT_NE(first.data(), second.data());
}

TEST(CodecLoopback, BgraToYuv420p) { verifyLoopback(PixelFormat::BGRA, PixelFormat::YUV420P); }
TEST(CodecLoopback, Nv12ToNv12) { verifyLoopback(PixelFormat::NV12, PixelFormat::NV12); }
TEST(CodecLoopback, NativeYuvOutput) { verifyLoopback(PixelFormat::NV12, std::nullopt); }
TEST(CodecLoopback, BgraToBgra) { verifyLoopback(PixelFormat::BGRA, PixelFormat::BGRA); }

} // namespace
} // namespace lanremote
