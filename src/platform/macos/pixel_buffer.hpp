#pragma once

#include "core/types.hpp"

#include <CoreVideo/CoreVideo.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

namespace lanremote::macos {

inline bool isNv12(CVPixelBufferRef pb, int width, int height) {
    if (!pb || width <= 0 || height <= 0 || width % 2 || height % 2) return false;
    const auto format = CVPixelBufferGetPixelFormatType(pb);
    return (format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
           CVPixelBufferGetPlaneCount(pb) == 2 &&
           CVPixelBufferGetWidth(pb) == static_cast<std::size_t>(width) &&
           CVPixelBufferGetHeight(pb) == static_cast<std::size_t>(height);
}

inline std::shared_ptr<void> retainPixelBuffer(CVPixelBufferRef pb) {
    return {CVPixelBufferRetain(pb), [](void* ptr) { CVPixelBufferRelease(static_cast<CVPixelBufferRef>(ptr)); }};
}

inline bool copyNv12(CVPixelBufferRef pb, RawVideoFrame& frame, FrameBufferPool& pool) {
    if (!isNv12(pb, frame.width, frame.height)) return false;
    const auto width = static_cast<std::size_t>(frame.width);
    const auto height = static_cast<std::size_t>(frame.height);
    auto bytes = pool.acquire(width * height * 3 / 2);
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
    bool valid = true;
    auto* output = bytes.data();
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto* source = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, plane));
        const auto stride = CVPixelBufferGetBytesPerRowOfPlane(pb, plane);
        const auto rows = plane ? height / 2 : height;
        if (!source || stride < width || CVPixelBufferGetHeightOfPlane(pb, plane) < rows) {
            valid = false;
            break;
        }
        for (std::size_t row = 0; row < rows; ++row) {
            std::memcpy(output, source + row * stride, width);
            output += width;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (valid) {
        frame.data = std::move(bytes);
        frame.macos_pixel_buffer.reset();
    }
    return valid;
}

} // namespace lanremote::macos
