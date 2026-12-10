#pragma once

#include "core/types.hpp"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

struct EncoderConfig {
    int width{};
    int height{};
    int fps{60};
    int bitrate_kbps{8000};
    // BGRA uses the full RGB range. NV12 uses limited-range YUV.
    PixelFormat input_format{PixelFormat::BGRA};
    ColorMatrix color_matrix{ColorMatrix::Unknown};
    int input_width{};
    int input_height{};
    bool wan_mode{false};
    std::string preferred_backend{};
    bool prefer_speed{false};
};

class Encoder {
public:
    explicit Encoder(const EncoderConfig& config, const RawVideoFrame* native = nullptr);
    ~Encoder();

    std::string_view backendName() const noexcept;
    bool supportsLiveBitrateUpdate() const noexcept;
    // Updates target bitrate and VBV parameters without recreating the encoder.
    // Returns false when the active backend requires coarse-grained reconfiguration.
    bool updateBitrate(int bitrate_kbps);
    // Delayed backends may return no packet until a subsequent encode() or flush().
    std::vector<EncodedVideoPacket> encode(const RawVideoFrame& frame, bool force_idr = false);
    // Refresh the static picture with an IDR on the active encoder.
    std::vector<EncodedVideoPacket> encodeStaticFrame(const RawVideoFrame& frame);
    std::vector<EncodedVideoPacket> flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
