#pragma once

#include "core/types.hpp"
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace lanremote {

namespace detail {
inline bool hardwareDecodeStalled(unsigned& consecutiveEmpty, bool empty) noexcept {
    if (empty) return ++consecutiveEmpty >= 2;
    consecutiveEmpty = 0;
    return false;
}
} // namespace detail

class Decoder {
public:
    explicit Decoder(PixelFormat output_format = PixelFormat::YUV420P);
    explicit Decoder(std::optional<PixelFormat> output_format, bool zero_copy_output = false);
    ~Decoder();

    std::string_view backendName() const noexcept;

    std::vector<RawVideoFrame> decode(const EncodedVideoPacket& packet, bool emit_output = true);
    std::vector<RawVideoFrame> flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
