#pragma once

#include "core/types.hpp"

#include <memory>
#include <new>
#include <stdexcept>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace lanremote::ffmpeg {

template<auto Free>
struct Deleter {
    void operator()(auto* pointer) const { Free(&pointer); }
};

using Context = std::unique_ptr<AVCodecContext, Deleter<avcodec_free_context>>;
using Frame = std::unique_ptr<AVFrame, Deleter<av_frame_free>>;
using Packet = std::unique_ptr<AVPacket, Deleter<av_packet_free>>;
using Buffer = std::unique_ptr<AVBufferRef, Deleter<av_buffer_unref>>;
using Scaler = std::unique_ptr<SwsContext, decltype(&sws_freeContext)>;

inline void check(int result, const char* action) {
    if (result < 0) {
        char detail[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(result, detail, sizeof(detail));
        throw std::runtime_error(std::string(action) + ": " + detail);
    }
}

template<class Pointer>
Pointer allocated(Pointer pointer) {
    if (!pointer) {
        throw std::bad_alloc();
    }
    return pointer;
}

inline AVPixelFormat pixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::BGRA: return AV_PIX_FMT_BGRA;
    case PixelFormat::NV12: return AV_PIX_FMT_NV12;
    case PixelFormat::YUV420P: return AV_PIX_FMT_YUV420P;
    }
    throw std::invalid_argument("Unsupported pixel format");
}

inline Frame image(AVPixelFormat format, int width, int height) {
    auto frame = allocated(Frame(av_frame_alloc()));
    frame->format = format;
    frame->width = width;
    frame->height = height;
    check(av_frame_get_buffer(frame.get(), 32), "Allocate image planes");
    return frame;
}

inline AVColorSpace avColorSpace(ColorMatrix matrix, int width, int height) {
    if (matrix == ColorMatrix::Unknown) {
        matrix = (width >= 1280 || height >= 720) ? ColorMatrix::Bt709 : ColorMatrix::Bt601;
    }
    return matrix == ColorMatrix::Bt709 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
}

inline ColorMatrix colorMatrix(AVColorSpace space) {
    if (space == AVCOL_SPC_BT709) {
        return ColorMatrix::Bt709;
    }
    if (space == AVCOL_SPC_BT470BG || space == AVCOL_SPC_SMPTE170M || space == AVCOL_SPC_SMPTE240M) {
        return ColorMatrix::Bt601;
    }
    return ColorMatrix::Unknown;
}

inline void convert(Scaler& scaler, const AVFrame& source, AVFrame& destination,
                    AVColorSpace space = AVCOL_SPC_UNSPECIFIED, int flags = SWS_BILINEAR) {
    scaler.reset(sws_getCachedContext(scaler.release(), source.width, source.height,
        static_cast<AVPixelFormat>(source.format), destination.width, destination.height,
        static_cast<AVPixelFormat>(destination.format), flags, nullptr, nullptr, nullptr));
    if (!scaler) {
        throw std::runtime_error("Create FFmpeg pixel converter");
    }
    const bool rgbIn = source.format == AV_PIX_FMT_BGRA || source.format == AV_PIX_FMT_BGR0;
    const bool rgbOut = destination.format == AV_PIX_FMT_BGRA;
    if (space != AVCOL_SPC_UNSPECIFIED && rgbIn != rgbOut) {
        const int* coefficients = sws_getCoefficients(space == AVCOL_SPC_BT709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
        check(sws_setColorspaceDetails(scaler.get(), coefficients, rgbIn || source.color_range == AVCOL_RANGE_JPEG,
                                       coefficients, rgbOut, 0, 1 << 16, 1 << 16),
              "Set FFmpeg pixel conversion color matrix");
    }
    const int rows = sws_scale(scaler.get(), source.data, source.linesize, 0, source.height,
                               destination.data, destination.linesize);
    check(rows, "Convert pixel format");
    if (rows != destination.height) {
        throw std::runtime_error("Incomplete FFmpeg pixel conversion");
    }
}

} // namespace lanremote::ffmpeg
