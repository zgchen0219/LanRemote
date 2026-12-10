#include "codec/encoder.hpp"

#include "codec/ffmpeg_utils.hpp"

#ifdef __APPLE__
#include "platform/macos/pixel_buffer.hpp"
#endif

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/bsf.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

#include <spdlog/spdlog.h>

namespace lanremote {
namespace {

using namespace ffmpeg;
using BitstreamFilter = std::unique_ptr<AVBSFContext, Deleter<av_bsf_free>>;
constexpr AVRational microseconds{1, 1'000'000};

struct Backend {
    const char* name;
    AVPixelFormat format;
    AVHWDeviceType device{AV_HWDEVICE_TYPE_NONE};
};

#ifdef __APPLE__
constexpr Backend backends[] = {
    {"h264_videotoolbox", AV_PIX_FMT_NV12},
    {"libx264", AV_PIX_FMT_YUV420P},
    {"libopenh264", AV_PIX_FMT_YUV420P}
};
#else
constexpr Backend backends[] = {
    {"h264_vaapi", AV_PIX_FMT_VAAPI, AV_HWDEVICE_TYPE_VAAPI},
    {"h264_nvenc", AV_PIX_FMT_NV12, AV_HWDEVICE_TYPE_CUDA},
    {"libx264", AV_PIX_FMT_YUV420P},
    {"libopenh264", AV_PIX_FMT_YUV420P}
};
#endif

bool setPrivateOption(AVCodecContext& context, const char* key, const char* value) {
    return context.priv_data && av_opt_find(context.priv_data, key, nullptr, 0, 0) &&
           av_opt_set(context.priv_data, key, value, 0) >= 0;
}

void applyRateControl(AVCodecContext& context, std::string_view backendName, int bitrate_kbps, bool wan_mode) {
    context.bit_rate = static_cast<std::int64_t>(bitrate_kbps) * 1000;
    if (backendName != "libopenh264") {
        context.rc_max_rate = wan_mode ? (context.bit_rate * 5 / 4) : (context.bit_rate * 3 / 2);
        context.rc_buffer_size = static_cast<int>(std::min<std::int64_t>(INT_MAX, wan_mode ? context.bit_rate * 2 / 3 : context.bit_rate));
    }
}

bool backendSupportsLiveBitrate(std::string_view backendName) noexcept {
    return backendName == "libx264" || backendName == "h264_nvenc";
}

Context openBackend(const Backend& backend, const EncoderConfig& config, const AVFrame* native, bool quality_options = true, bool tryLowPower = true) {
    const auto* codec = avcodec_find_encoder_by_name(backend.name);
    if (!codec) {
        throw std::runtime_error("Encoder is unavailable in this FFmpeg build");
    }
    auto context = allocated(Context(avcodec_alloc_context3(codec)));
    context->width = config.width;
    context->height = config.height;
    context->pix_fmt = backend.format;
    context->time_base = microseconds;
    context->framerate = {config.fps, 1};
    applyRateControl(*context, backend.name, config.bitrate_kbps, config.wan_mode);
    context->gop_size = config.fps * 2;
    context->max_b_frames = 0;
    context->color_range = AVCOL_RANGE_MPEG;
    context->colorspace = avColorSpace(config.color_matrix, config.width, config.height);
    context->flags |= AV_CODEC_FLAG_LOW_DELAY;

    if (native) {
        context->hw_frames_ctx = ffmpeg::allocated(Buffer(av_buffer_ref(native->hw_frames_ctx))).release();
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(native->hw_frames_ctx->data);
        context->hw_device_ctx = ffmpeg::allocated(Buffer(av_buffer_ref(frames->device_ref))).release();
    } else if (backend.device != AV_HWDEVICE_TYPE_NONE) {
        AVBufferRef* device = nullptr;
        check(av_hwdevice_ctx_create(&device, backend.device, nullptr, nullptr, 0),
              "Initialize hardware encoding device");
        context->hw_device_ctx = device;
        if (backend.format == AV_PIX_FMT_VAAPI) {
            auto frames = allocated(Buffer(av_hwframe_ctx_alloc(device)));
            auto* properties = reinterpret_cast<AVHWFramesContext*>(frames->data);
            properties->format = AV_PIX_FMT_VAAPI;
            properties->sw_format = AV_PIX_FMT_NV12;
            properties->width = config.width;
            properties->height = config.height;
            properties->initial_pool_size = 12;
            check(av_hwframe_ctx_init(frames.get()), "Initialize VAAPI frame pool");
            context->hw_frames_ctx = frames.release();
        }
    }
    const std::string_view name = backend.name;
    bool lowPower = false;
    if (name == "libx264") {
        setPrivateOption(*context, "preset", config.prefer_speed ? "ultrafast" : "veryfast");
        setPrivateOption(*context, "tune", "zerolatency");
        setPrivateOption(*context, "forced-idr", "1");
        setPrivateOption(*context, "profile", "high");
        if (!setPrivateOption(*context, "sliced-threads", "1")) {
            setPrivateOption(*context, "x264-params", "sliced-threads=1");
        }
        if (!config.prefer_speed) {
            setPrivateOption(*context, "aq-mode", "2");
        }
    } else if (name == "h264_videotoolbox") {
        setPrivateOption(*context, "realtime", "1");
        setPrivateOption(*context, "prioritize_encoding_speed", "1");
        setPrivateOption(*context, "allow_sw", "0");
        setPrivateOption(*context, "profile", "high");
    } else if (name == "h264_nvenc") {
        if (!setPrivateOption(*context, "preset", config.prefer_speed || !quality_options ? "p1" : "p2")) {
            setPrivateOption(*context, "preset", "p1");
        }
        setPrivateOption(*context, "tune", "ull");
        setPrivateOption(*context, "zerolatency", "1");
        setPrivateOption(*context, "forced-idr", "1");
        setPrivateOption(*context, "delay", "0");
        setPrivateOption(*context, "profile", "high");
        if (!setPrivateOption(*context, "spatial_aq", "1")) setPrivateOption(*context, "spatial-aq", "1");
    } else if (name == "h264_vaapi") {
        // Always enforce single-frame async depth so interactive drag/click stops never stall in FFmpeg's VAAPI queue.
        setPrivateOption(*context, "async_depth", "1");
        if (quality_options) {
            lowPower = tryLowPower && setPrivateOption(*context, "low_power", "1");
            setPrivateOption(*context, "profile", "high");
            setPrivateOption(*context, "rc_mode", "VBR");
            const int compressionLevel = config.prefer_speed ? 7 : 6;
            if (!setPrivateOption(*context, "compression_level", config.prefer_speed ? "7" : "6") &&
                av_opt_find(context.get(), "compression_level", nullptr, 0, 0)) {
                av_opt_set_int(context.get(), "compression_level", compressionLevel, 0);
            }
        }
    }

    const int opened = avcodec_open2(context.get(), codec, nullptr);
    if (opened < 0 && quality_options &&
        (name == "h264_vaapi" || (name == "h264_nvenc" && !config.prefer_speed))) {
        // The AVOptions can exist even when the driver rejects this combination.
        context.reset();
        return openBackend(backend, config, native, lowPower, false);
    }
    check(opened, "Open H.264 encoder");
    if (name == "h264_vaapi") spdlog::info("VAAPI encoder low_power={}", lowPower);
    return context;
}

BitstreamFilter annexB(const AVCodecContext& context) {
    const auto* filter = av_bsf_get_by_name("h264_mp4toannexb");
    if (!filter) {
        throw std::runtime_error("FFmpeg h264_mp4toannexb filter is unavailable");
    }
    AVBSFContext* raw = nullptr;
    check(av_bsf_alloc(filter, &raw), "Allocate Annex-B filter");
    BitstreamFilter result(raw);
    check(avcodec_parameters_from_context(result->par_in, &context), "Copy H.264 parameters");
    result->time_base_in = context.time_base;
    check(av_bsf_init(result.get()), "Initialize Annex-B filter");
    return result;
}

} // namespace

struct Encoder::Impl {
    explicit Impl(const EncoderConfig& value, const RawVideoFrame* first)
        : config(value), packet(allocated(ffmpeg::Packet(av_packet_alloc()))) {
        if (config.width <= 0 || config.height <= 0 || config.width % 2 != 0 || config.height % 2 != 0 ||
            config.fps <= 0 || config.fps > INT_MAX / 2 || config.bitrate_kbps <= 0 ||
            (config.input_format != PixelFormat::BGRA && config.input_format != PixelFormat::NV12)) {
            throw std::invalid_argument("Invalid H.264 encoder configuration");
        }
        input_width = config.input_width ? config.input_width : config.width;
        input_height = config.input_height ? config.input_height : config.height;
        const auto inputFormat = pixelFormat(config.input_format);
        input_size = av_image_get_buffer_size(inputFormat, input_width, input_height, 1);
        check(input_size, "Validate encoder image geometry");
        const auto* native = first ? static_cast<const AVFrame*>(first->vaapi_nv12.get()) : nullptr;
        nativeInput = native != nullptr;
        std::string failures;
        for (auto candidate : backends) {
#ifdef __APPLE__
            if (first && first->macos_pixel_buffer) {
                if (std::string_view(candidate.name) != "h264_videotoolbox") continue;
                if (config.width != input_width || config.height != input_height)
                    throw std::runtime_error("Native VideoToolbox input requires capture-side scaling");
                candidate.format = AV_PIX_FMT_VIDEOTOOLBOX;
            }
#endif
            if (native && candidate.format != AV_PIX_FMT_VAAPI) {
                continue;
            }
            if (!config.preferred_backend.empty() && config.preferred_backend != candidate.name) {
                continue;
            }
            try {
                auto selected = openBackend(candidate, config, native);
                auto filter = annexB(*selected);
                const auto softwareFormat = candidate.format == AV_PIX_FMT_VAAPI
                                                ? AV_PIX_FMT_NV12 : candidate.format;
                if (candidate.format != AV_PIX_FMT_VIDEOTOOLBOX &&
                    (inputFormat != softwareFormat || input_width != config.width || input_height != config.height)) {
                    converted = image(softwareFormat, config.width, config.height);
                }
                context = std::move(selected);
                bsf = std::move(filter);
                backend = candidate.name;
                spdlog::info("H.264 encoder backend: {}", backend);
                return;
            } catch (const std::runtime_error& error) {
                spdlog::debug("Skipping {}: {}", candidate.name, error.what());
                failures += std::string(candidate.name) + ": " + error.what() + "\n";
            }
        }
        throw std::runtime_error("No H.264 encoder could be initialized:\n" + failures);
    }

    std::vector<EncodedVideoPacket> encode(const RawVideoFrame& frame, bool force_idr) {
        if (flushed) {
            throw std::logic_error("Encoder has already been flushed");
        }
#ifdef __APPLE__
        if (context->pix_fmt == AV_PIX_FMT_VIDEOTOOLBOX) {
            auto pb = static_cast<CVPixelBufferRef>(frame.macos_pixel_buffer.get());
            if (!macos::isNv12(pb, config.width, config.height)) throw std::invalid_argument("Invalid VideoToolbox surface");
            auto surface = allocated(ffmpeg::Frame(av_frame_alloc()));
            surface->format = context->pix_fmt;
            surface->width = config.width;
            surface->height = config.height;
            surface->data[3] = reinterpret_cast<uint8_t*>(pb);
            CVPixelBufferRetain(pb);
            surface->buf[0] = av_buffer_create(surface->data[3], sizeof(void*), [](void* opaque, uint8_t*) {
                CVPixelBufferRelease(static_cast<CVPixelBufferRef>(opaque));
            }, pb, AV_BUFFER_FLAG_READONLY);
            if (!surface->buf[0]) {
                CVPixelBufferRelease(pb);
                throw std::bad_alloc();
            }
            return submit(*surface, frame.pts_us, force_idr);
        }
#endif
        if (nativeInput) {
            const auto* surface = static_cast<const AVFrame*>(frame.vaapi_nv12.get());
            if (!surface || surface->format != AV_PIX_FMT_VAAPI || surface->width != config.width ||
                surface->height != config.height ||
                surface->hw_frames_ctx->data != context->hw_frames_ctx->data) {
                throw std::invalid_argument("Mismatched VAAPI capture surface");
            }
            auto copy = allocated(ffmpeg::Frame(av_frame_clone(surface)));
            return submit(*copy, frame.pts_us, force_idr);
        }
        if (frame.width != input_width || frame.height != input_height || frame.format != config.input_format ||
            frame.data.size() != static_cast<std::size_t>(input_size)) {
            throw std::invalid_argument("Raw frame does not match encoder configuration");
        }

        AVFrame input{};
        input.format = pixelFormat(frame.format);
        if (frame.format == PixelFormat::BGRA && converted &&
            (converted->format == AV_PIX_FMT_NV12 || converted->format == AV_PIX_FMT_YUV420P)) {
            input.format = AV_PIX_FMT_BGR0;
        }
        input.width = input_width;
        input.height = input_height;
        check(av_image_fill_arrays(input.data, input.linesize, frame.data.data(),
                                   static_cast<AVPixelFormat>(input.format), input.width, input.height, 1),
              "Read raw frame planes");
        auto* source = &input;
        if (converted) {
            check(av_frame_make_writable(converted.get()), "Prepare converted frame");
            if (frame.data.capacity() - frame.data.size() < AV_INPUT_BUFFER_PADDING_SIZE) {
                if (!paddedInput) {
                    paddedInput = image(static_cast<AVPixelFormat>(input.format), input.width, input.height);
                }
                check(av_frame_copy(paddedInput.get(), &input), "Pad encoder input");
                source = paddedInput.get();
            }
            const bool scaling = input_width != config.width || input_height != config.height;
            const int flags = scaling && !config.prefer_speed ? SWS_BILINEAR : SWS_FAST_BILINEAR;
            convert(scaler, *source, *converted, context->colorspace, flags);
            source = converted.get();
        }
        ffmpeg::Frame hardware;
        if (context->hw_frames_ctx) {
            hardware = allocated(ffmpeg::Frame(av_frame_alloc()));
            check(av_hwframe_get_buffer(context->hw_frames_ctx, hardware.get(), 0), "Allocate VAAPI frame");
            check(av_hwframe_transfer_data(hardware.get(), source, 0), "Upload VAAPI frame");
            source = hardware.get();
        }
        return submit(*source, frame.pts_us, force_idr);
    }

    std::vector<EncodedVideoPacket> submit(AVFrame& frame, std::int64_t pts, bool force_idr) {
        frame.pts = pts;
        frame.color_range = context->color_range;
        frame.colorspace = context->colorspace;
        frame.pict_type = force_idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        check(avcodec_send_frame(context.get(), &frame), "Send H.264 encoder frame");
        return receive();
    }

    void receiveFiltered(std::vector<EncodedVideoPacket>& output) {
        int result;
        while ((result = av_bsf_receive_packet(bsf.get(), packet.get())) == 0) {
            const auto pts = packet->pts == AV_NOPTS_VALUE ? 0
                : av_rescale_q(packet->pts, bsf->time_base_out, microseconds);
            output.push_back({pts, (packet->flags & AV_PKT_FLAG_KEY) != 0,
                              config.width, config.height, "h264",
                              {packet->data, packet->data + packet->size}});
            av_packet_unref(packet.get());
        }
        if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
            check(result, "Read Annex-B packet");
        }
    }

    std::vector<EncodedVideoPacket> receive() {
        std::vector<EncodedVideoPacket> output;
        int result;
        while ((result = avcodec_receive_packet(context.get(), packet.get())) == 0) {
            check(av_bsf_send_packet(bsf.get(), packet.get()), "Send packet to Annex-B filter");
            receiveFiltered(output);
        }
        if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
            check(result, "Read H.264 encoder packet");
        }
        return output;
    }

    std::vector<EncodedVideoPacket> drain() {
        if (flushed) {
            return {};
        }
        check(avcodec_send_frame(context.get(), nullptr), "Flush H.264 encoder");
        auto output = receive();
        check(av_bsf_send_packet(bsf.get(), nullptr), "Flush Annex-B filter");
        receiveFiltered(output);
        flushed = true;
        return output;
    }

    EncoderConfig config;
    int input_size{};
    int input_width{};
    int input_height{};
    const char* backend{};
    ffmpeg::Context context;
    BitstreamFilter bsf;
    ffmpeg::Packet packet;
    ffmpeg::Frame converted;
    ffmpeg::Frame paddedInput;
    ffmpeg::Scaler scaler{nullptr, sws_freeContext};
    bool flushed{};
    bool nativeInput{};
};

Encoder::Encoder(const EncoderConfig& config, const RawVideoFrame* native)
    : impl_(std::make_unique<Impl>(config, native)) {}
Encoder::~Encoder() = default;

std::string_view Encoder::backendName() const noexcept { return impl_->backend; }

bool Encoder::supportsLiveBitrateUpdate() const noexcept {
    return backendSupportsLiveBitrate(impl_->backend);
}

bool Encoder::updateBitrate(int bitrate_kbps) {
    if (impl_->flushed || bitrate_kbps <= 0 || !supportsLiveBitrateUpdate()) {
        return false;
    }
    applyRateControl(*impl_->context, impl_->backend, bitrate_kbps, impl_->config.wan_mode);
    impl_->config.bitrate_kbps = bitrate_kbps;
    return true;
}

std::vector<EncodedVideoPacket> Encoder::encode(const RawVideoFrame& frame, bool force_idr) {
    return impl_->encode(frame, force_idr);
}

std::vector<EncodedVideoPacket> Encoder::encodeStaticFrame(const RawVideoFrame& frame) {
    return encode(frame, true);
}

std::vector<EncodedVideoPacket> Encoder::flush() {
    return impl_->drain();
}

} // namespace lanremote
