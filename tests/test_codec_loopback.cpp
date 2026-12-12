#include "codec/decoder.hpp"
#include "codec/encoder.hpp"
#include "core/frame_pacing.hpp"

#ifdef __APPLE__
#include "platform/macos/pixel_buffer.hpp"
#include <cstring>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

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

#ifdef __APPLE__
TEST(CodecLoopback, VideoToolboxSurfaceRoundTripMatchesPackedOutput) {
    const void* key = kCVPixelBufferIOSurfacePropertiesKey;
    auto empty = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* value = empty;
    auto attributes = CFDictionaryCreate(nullptr, &key, &value, 1,
                                         &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CVPixelBufferRef pb{};
    const auto status = CVPixelBufferCreate(nullptr, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                            attributes, &pb);
    CFRelease(attributes);
    CFRelease(empty);
    ASSERT_EQ(status, kCVReturnSuccess);
    RawVideoFrame source{123456, width, height, PixelFormat::NV12, {}, ColorMatrix::Bt601, {},
                         macos::retainPixelBuffer(pb)};
    CVPixelBufferRelease(pb);
    ASSERT_NE(CVPixelBufferGetIOSurface(pb), nullptr);
    ASSERT_EQ(CVPixelBufferLockBaseAddress(pb, 0), kCVReturnSuccess);
    for (unsigned plane = 0; plane < 2; ++plane) {
        std::memset(CVPixelBufferGetBaseAddressOfPlane(pb, plane), plane ? 128 : 96,
                    CVPixelBufferGetBytesPerRowOfPlane(pb, plane) * CVPixelBufferGetHeightOfPlane(pb, plane));
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    Encoder encoder({width, height, 60, 4000, PixelFormat::NV12, ColorMatrix::Bt601}, &source);
    ASSERT_EQ(encoder.backendName(), "h264_videotoolbox");
    auto packets = encoder.encode(source, true);
    source.macos_pixel_buffer.reset();
    auto delayed = encoder.flush();
    std::ranges::move(delayed, std::back_inserter(packets));
    ASSERT_EQ(packets.size(), 1U);
    Decoder native(std::nullopt, true), packed(std::nullopt);
    auto surfaces = native.decode(packets.front());
    auto frames = packed.decode(packets.front());
    ASSERT_EQ(surfaces.size(), 1U);
    ASSERT_EQ(frames.size(), 1U);
    auto& result = surfaces.front();
    ASSERT_TRUE(result.macos_pixel_buffer);
    EXPECT_TRUE(result.data.empty());
    EXPECT_EQ(result.width, width);
    EXPECT_EQ(result.height, height);
    EXPECT_EQ(result.pts_us, source.pts_us);
    FrameBufferPool pool;
    ASSERT_TRUE(macos::copyNv12(static_cast<CVPixelBufferRef>(result.macos_pixel_buffer.get()), result, pool));
    ASSERT_EQ(result.data, frames.front().data);
    EXPECT_EQ(result.data.at(width * height / 2), 96);
}
#endif

TEST(CodecLoopback, HardwarePrimingAllowsOneEmptyPacketAndResetsAfterOutput) {
    unsigned empty{};
    EXPECT_FALSE(detail::hardwareDecodeStalled(empty, true));
    EXPECT_FALSE(detail::hardwareDecodeStalled(empty, false));
    EXPECT_FALSE(detail::hardwareDecodeStalled(empty, true));
    EXPECT_TRUE(detail::hardwareDecodeStalled(empty, true));
}

bool containsIdr(const std::vector<std::uint8_t>& data) {
    for (std::size_t i = 0; i + 3 < data.size(); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1 && (data[i + 3] & 0x1f) == 5) {
            return true;
        }
    }
    return false;
}

void recordDecoderBackend(const Decoder& decoder) {
    std::cout << "Selected decoder backend: " << decoder.backendName() << '\n';
    ::testing::Test::RecordProperty("decoder_backend", std::string(decoder.backendName()));
}

void verifyLoopback(PixelFormat input, std::optional<PixelFormat> output, bool preferSpeed = false,
                    std::string_view backend = {}, bool requireSoftwareDecode = false) {
    const int fps = preferSpeed ? 60 : 30;
    const auto frameInterval = 1'000'000 / fps;
    Encoder encoder({width, height, fps, 4000, input, ColorMatrix::Unknown, 0, 0, false,
                     std::string(backend), preferSpeed});
    ASSERT_FALSE(encoder.backendName().empty());
    if (!backend.empty()) {
        EXPECT_EQ(encoder.backendName(), backend);
    }
    std::cout << "Selected encoder backend: " << encoder.backendName() << '\n';
    ::testing::Test::RecordProperty("encoder_backend", std::string(encoder.backendName()));
    Decoder decoder(output);
    std::vector<EncodedVideoPacket> packets;
    for (int i = 0; i < 4; ++i) {
        auto source = colorBars(input, i);
        source.pts_us = i * frameInterval;
        if (input == PixelFormat::BGRA && preferSpeed) {
            // BGRx capture can leave the fourth byte undefined.
            for (std::size_t pixel = 3; pixel < source.data.size(); pixel += 4) {
                source.data[pixel] = 0;
            }
        }
        auto encoded = encoder.encode(source, i == 0 || i == 2);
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
        EXPECT_EQ(packets[i].pts_us, static_cast<std::int64_t>(i) * frameInterval);
        EXPECT_EQ(packets[i].width, width);
        EXPECT_EQ(packets[i].height, height);
        auto decoded = decoder.decode(packets[i]);
        ASSERT_EQ(decoded.size(), 1U);
        std::ranges::move(decoded, std::back_inserter(frames));
    }
    auto tail = decoder.flush();
    EXPECT_TRUE(tail.empty());
    std::ranges::move(tail, std::back_inserter(frames));
    ASSERT_EQ(frames.size(), packets.size());
    EXPECT_TRUE(decoder.backendName() == "h264_sw" || decoder.backendName() == "h264_videotoolbox" ||
                decoder.backendName() == "h264_vaapi" || decoder.backendName() == "h264_cuda");
    if (requireSoftwareDecode) {
        EXPECT_EQ(decoder.backendName(), "h264_sw");
    }
    recordDecoderBackend(decoder);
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
    recordDecoderBackend(decoder);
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
        const auto mean = static_cast<double>(contrast) / count;
        std::cout << "Fine stripes luma contrast: " << mean << '\n';
        EXPECT_GT(mean, 115);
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
    recordDecoderBackend(decoder);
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

class ScopedDecoderSetting {
public:
    ScopedDecoderSetting() {
        if (const char* current = std::getenv("LANREMOTE_HW_DECODE")) previous_ = current;
    }
    ~ScopedDecoderSetting() {
        if (previous_) {
            ::setenv("LANREMOTE_HW_DECODE", previous_->c_str(), 1);
        } else {
            ::unsetenv("LANREMOTE_HW_DECODE");
        }
    }

private:
    std::optional<std::string> previous_;
};

TEST(FramePacing, ActiveIntervalsExcludeIdleKeepalives) {
    using namespace std::chrono_literals;
    ActiveFrameIntervals intervals;
    const auto start = ActiveFrameIntervals::Clock::time_point{};
    for (auto offset : {0ms, 50ms, 1050ms, 1300ms, 1551ms}) intervals.record(start + offset);
    EXPECT_EQ(intervals.samples, (std::vector<double>{50, 250}));
    EXPECT_DOUBLE_EQ(intervals.slowPercent(), 50);
}

TEST(CodecLoopback, SkippedOutputPreservesPFrameReferencesAndBackend) {
    Encoder encoder({width, height, 30, 4000, PixelFormat::NV12, ColorMatrix::Unknown, 0, 0, false, "libx264"});
    Decoder reference, catchingUp;
    std::vector<EncodedVideoPacket> packets;
    for (int i = 0; i < 6; ++i) {
        auto encoded = encoder.encode(colorBars(PixelFormat::NV12, i), i == 0);
        std::ranges::move(encoded, std::back_inserter(packets));
    }
    auto tail = encoder.flush();
    std::ranges::move(tail, std::back_inserter(packets));
    ASSERT_EQ(packets.size(), 6u);
    std::string backend;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        ASSERT_EQ(packets[i].is_keyframe, i == 0);
        const bool emitOutput = i == 0 || i + 1 == packets.size();
        const auto expected = reference.decode(packets[i]);
        const auto actual = catchingUp.decode(packets[i], emitOutput);
        if (i == 0) backend = catchingUp.backendName();
        EXPECT_EQ(catchingUp.backendName(), backend);
        ASSERT_EQ(expected.size(), 1u);
        if (!emitOutput) {
            EXPECT_TRUE(actual.empty());
            continue;
        }
        ASSERT_EQ(actual.size(), 1u);
        EXPECT_EQ(actual.front().pts_us, packets[i].pts_us);
        ASSERT_FALSE(actual.front().data.empty());
        EXPECT_TRUE(std::ranges::equal(actual.front().data, expected.front().data));
    }
    EXPECT_TRUE(catchingUp.flush().empty());
}

TEST(CodecLoopback, DefaultDecoderHasNoFrameDelay) {
    const ScopedDecoderSetting restore;
    ASSERT_EQ(::unsetenv("LANREMOTE_HW_DECODE"), 0);
    verifyLoopback(PixelFormat::BGRA, std::nullopt);
}

TEST(CodecLoopback, ForcedSoftwareDecoderHasNoFrameDelay) {
    const ScopedDecoderSetting restore;
    ASSERT_EQ(::setenv("LANREMOTE_HW_DECODE", "0", 1), 0);
    verifyLoopback(PixelFormat::BGRA, std::nullopt, false, {}, true);
}

TEST(CodecLoopback, SmoothPlatformEncoderHasNoDecodeDelay) {
    verifyLoopback(PixelFormat::BGRA, std::nullopt, true);
}

TEST(CodecLoopback, SmoothLibx264EncoderHasNoDecodeDelay) {
    verifyLoopback(PixelFormat::BGRA, std::nullopt, true, "libx264");
}

TEST(CodecLoopback, BgraToYuv420p) { verifyLoopback(PixelFormat::BGRA, PixelFormat::YUV420P); }
TEST(CodecLoopback, Nv12ToNv12) { verifyLoopback(PixelFormat::NV12, PixelFormat::NV12); }
TEST(CodecLoopback, NativeYuvOutput) { verifyLoopback(PixelFormat::NV12, std::nullopt); }
TEST(CodecLoopback, BgraToBgra) { verifyLoopback(PixelFormat::BGRA, PixelFormat::BGRA); }

} // namespace
} // namespace lanremote
