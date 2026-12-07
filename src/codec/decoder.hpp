#pragma once

#include "core/types.hpp"
#include <memory>
#include <optional>
#include <string_view>

namespace lanremote {

class Decoder {
public:
    explicit Decoder(PixelFormat output_format = PixelFormat::YUV420P);
    explicit Decoder(std::optional<PixelFormat> output_format);
    ~Decoder();

    std::string_view backendName() const noexcept;

    std::vector<RawVideoFrame> decode(const EncodedVideoPacket& packet);
    std::vector<RawVideoFrame> flush();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
