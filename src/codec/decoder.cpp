#include "codec/decoder.hpp"

#include "codec/ffmpeg_utils.hpp"

#ifdef __APPLE__
#include "platform/macos/pixel_buffer.hpp"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

namespace lanremote {
namespace {

using namespace ffmpeg;
constexpr AVRational microseconds{1, 1'000'000};
constexpr auto softwareBackend = "h264_sw";

struct HardwareBackend {
    AVHWDeviceType device;
    const char* name;
};

#if defined(__APPLE__)
constexpr std::array hardwareBackends{HardwareBackend{AV_HWDEVICE_TYPE_VIDEOTOOLBOX, "h264_videotoolbox"}};
#elif defined(__linux__)
constexpr std::array hardwareBackends{HardwareBackend{AV_HWDEVICE_TYPE_VAAPI, "h264_vaapi"},
                                      HardwareBackend{AV_HWDEVICE_TYPE_CUDA, "h264_cuda"}};
#else
constexpr std::array<HardwareBackend, 0> hardwareBackends{};
#endif

} // namespace

struct Decoder::Impl {
    explicit Impl(std::optional<PixelFormat> format, bool nativeOutput)
        : allow_zero_copy_output(nativeOutput), forced_format(format),
          frame(allocated(ffmpeg::Frame(av_frame_alloc()))),
          downloaded(allocated(ffmpeg::Frame(av_frame_alloc()))),
          packet(allocated(ffmpeg::Packet(av_packet_alloc()))) {
        if (!codec) {
            throw std::runtime_error("FFmpeg H.264 decoder is unavailable");
        }
        const char* hardware = std::getenv("LANREMOTE_HW_DECODE");
        if (hardware && std::string_view(hardware) == "0") {
            openSoftware();
            return;
        }
        for (const auto& backend : hardwareBackends) {
            for (int index = 0; const auto* config = avcodec_get_hw_config(codec, index); ++index) {
                if (config->device_type == backend.device && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
                    if (openHardware(backend, config->pix_fmt)) {
                        return;
                    }
                    break;
                }
            }
        }
        openSoftware();
    }

    Context newContext() const {
        auto result = allocated(Context(avcodec_alloc_context3(codec)));
        result->pkt_timebase = microseconds;
        result->flags |= AV_CODEC_FLAG_LOW_DELAY;
        return result;
    }

    bool openHardware(const HardwareBackend& backend, AVPixelFormat pixelFormat) {
        AVBufferRef* device{};
        const int status = av_hwdevice_ctx_create(&device, backend.device, nullptr, nullptr, 0);
        Buffer owned(device);
        if (status < 0) {
            return false;
        }
        auto candidate = newContext();
        hardware_format = pixelFormat;
        candidate->hw_device_ctx = owned.release();
#ifdef AV_CODEC_FLAG2_FAST
        candidate->flags2 |= AV_CODEC_FLAG2_FAST;
#endif
        candidate->thread_count = 1;
        candidate->opaque = this;
        candidate->get_format = [](AVCodecContext* context, const AVPixelFormat* formats) {
            const auto selected = static_cast<Impl*>(context->opaque)->hardware_format;
            for (auto current = formats; *current != AV_PIX_FMT_NONE; ++current) {
                if (*current == selected) {
                    return selected;
                }
            }
            return avcodec_default_get_format(context, formats);
        };
        if (avcodec_open2(candidate.get(), codec, nullptr) < 0) {
            return false;
        }
        context = std::move(candidate);
        hardware_backend = backend.name;
        return true;
    }

    void openSoftware() {
        auto candidate = newContext();
        candidate->thread_count = 0;
        candidate->thread_type = FF_THREAD_SLICE;
        check(avcodec_open2(candidate.get(), codec, nullptr), "Open software H.264 decoder");
        context = std::move(candidate);
        hardware_backend = nullptr;
        backend_name = softwareBackend;
    }

    std::vector<RawVideoFrame> receive(bool emit_output) {
        std::vector<RawVideoFrame> output;
        int result;
        while ((result = avcodec_receive_frame(context.get(), frame.get())) == 0) {
            const auto* source = frame.get();
            const bool hardware = frame->hw_frames_ctx != nullptr || frame->format == AV_PIX_FMT_VIDEOTOOLBOX;
            if (!hardware && hardware_backend) {
                // Probe failures must trigger fallback even when skipping output.
                throw std::runtime_error("Decoder returned a software frame during hardware probing");
            }
            received_frame = true;
            backend_name = hardware ? hardware_backend : softwareBackend;
            if (!emit_output) {
                av_frame_unref(frame.get());
                continue;
            }
            if (hardware) {
#ifdef __APPLE__
                auto pb = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
                if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX && forced_format.value_or(PixelFormat::NV12) == PixelFormat::NV12 &&
                    macos::isNv12(pb, frame->width, frame->height)) {
                    const auto pts = frame->best_effort_timestamp;
                    RawVideoFrame raw{pts == AV_NOPTS_VALUE ? 0 : pts, frame->width, frame->height,
                                      PixelFormat::NV12, {}, colorMatrix(frame->colorspace)};
                    if (allow_zero_copy_output) raw.macos_pixel_buffer = macos::retainPixelBuffer(pb);
                    if (raw.macos_pixel_buffer || macos::copyNv12(pb, raw, buffers)) {
                        output.push_back(std::move(raw));
                        av_frame_unref(frame.get());
                        continue;
                    }
                }
#endif
                av_frame_unref(downloaded.get());
                // Where supported, copy the mapped planes straight into the packed output.
                // CUDA and older drivers may require a transfer through a software AVFrame.
                if (hw_map_unsupported || av_hwframe_map(downloaded.get(), frame.get(), AV_HWFRAME_MAP_READ) < 0) {
                    hw_map_unsupported = true;
                    av_frame_unref(downloaded.get());
                    check(av_hwframe_transfer_data(downloaded.get(), frame.get(), 0), "Download H.264 hardware frame");
                }
                source = downloaded.get();
            }
            const auto format = forced_format.value_or(source->format == AV_PIX_FMT_NV12
                                                       ? PixelFormat::NV12 : PixelFormat::YUV420P);
            const auto target = pixelFormat(format);
            if (source->format != target) {
                if (!converted || converted->width != source->width || converted->height != source->height ||
                    converted->format != target) {
                    converted = image(target, source->width, source->height);
                }
                convert(scaler, *source, *converted, frame->colorspace);
                source = converted.get();
            }
            const auto size = av_image_get_buffer_size(target, source->width, source->height, 1);
            check(size, "Size decoded image");
            const auto pts = frame->best_effort_timestamp;
            RawVideoFrame raw{pts == AV_NOPTS_VALUE ? 0 : pts, source->width, source->height,
                              format, buffers.acquire(static_cast<std::size_t>(size)), colorMatrix(frame->colorspace)};
            check(av_image_copy_to_buffer(raw.data.data(), size, source->data, source->linesize,
                                          target, raw.width, raw.height, 1),
                  "Copy decoded image planes");
            output.push_back(std::move(raw));
            av_frame_unref(frame.get());
            av_frame_unref(downloaded.get());
        }
        if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
            check(result, "Read H.264 decoder frame");
        }
        return output;
    }

    std::vector<RawVideoFrame> submit(AVPacket* input, bool emit_output = true) {
        received_frame = false;
        check(avcodec_send_packet(context.get(), input), "Send H.264 decoder packet");
        return receive(emit_output);
    }

    bool received_frame{};
    bool hw_map_unsupported{};
    unsigned consecutive_hw_empty{};
    [[maybe_unused]] bool allow_zero_copy_output;
    FrameBufferPool buffers;
    std::optional<PixelFormat> forced_format;
    const AVCodec* codec{avcodec_find_decoder(AV_CODEC_ID_H264)};
    ffmpeg::Context context;
    ffmpeg::Frame frame;
    ffmpeg::Frame downloaded;
    ffmpeg::Frame converted;
    ffmpeg::Packet packet;
    ffmpeg::Scaler scaler{nullptr, sws_freeContext};
    AVPixelFormat hardware_format{AV_PIX_FMT_NONE};
    const char* hardware_backend{};
    const char* backend_name{softwareBackend};
    bool flushed{};
};

Decoder::Decoder(PixelFormat format) : Decoder(std::optional{format}) {}
Decoder::Decoder(std::optional<PixelFormat> format, bool zero_copy_output) : impl_(std::make_unique<Impl>(format, zero_copy_output)) {}
Decoder::~Decoder() = default;

std::string_view Decoder::backendName() const noexcept { return impl_->backend_name; }

std::vector<RawVideoFrame> Decoder::decode(const EncodedVideoPacket& encoded, bool emit_output) {
    if (impl_->flushed) {
        throw std::logic_error("Decoder has already been flushed");
    }
    if (encoded.codec != "h264" || encoded.data.empty() || encoded.data.size() > INT_MAX) {
        throw std::invalid_argument("Invalid H.264 packet");
    }
    auto* packet = impl_->packet.get();
    av_packet_unref(packet);
    check(av_new_packet(packet, static_cast<int>(encoded.data.size())), "Allocate padded H.264 packet");
    std::ranges::copy(encoded.data, packet->data);
    packet->pts = encoded.pts_us;
    try {
        auto frames = impl_->submit(packet, emit_output);
        if (impl_->hardware_backend && detail::hardwareDecodeStalled(impl_->consecutive_hw_empty, !impl_->received_frame)) {
            throw std::runtime_error("Hardware decoder buffered a low-delay H.264 packet");
        }
        return frames;
    } catch (const std::runtime_error& error) {
        if (!impl_->hardware_backend) {
            throw;
        }
        spdlog::info("H.264 decoder falling back from {}: {}", impl_->hardware_backend, error.what());
        av_frame_unref(impl_->frame.get());
        av_frame_unref(impl_->downloaded.get());
        impl_->openSoftware();
        if (!encoded.is_keyframe) {
            throw; // The caller requests an IDR to restart decoding from independent data.
        }
        return impl_->submit(packet, emit_output);
    }
}

std::vector<RawVideoFrame> Decoder::flush() {
    if (impl_->flushed) {
        return {};
    }
    impl_->flushed = true;
    return impl_->submit(nullptr);
}

} // namespace lanremote
