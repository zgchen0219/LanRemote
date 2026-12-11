#pragma once

#include "core/types.hpp"
#include "core/wayland_support.hpp"

#include <cstdint>
#include <memory>

namespace lanremote::wayland {

class VaapiDmabuf {
public:
    VaapiDmabuf();
    ~VaapiDmabuf();
    RawVideoFrame convert(int fd, unsigned offset, unsigned pitch, std::uint64_t modifier, bool alpha,
                          int width, int height, WaylandCrop crop, int outputWidth, int outputHeight,
                          std::int64_t pts);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote::wayland
