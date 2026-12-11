#include "platform/linux/vaapi_dmabuf.hpp"

#include "codec/ffmpeg_utils.hpp"

extern "C" {
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>
}
#include <drm_fourcc.h>
#include <xf86drm.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

namespace lanremote::wayland {
namespace {

void checkVa(VAStatus status, const char* action) {
    if (status != VA_STATUS_SUCCESS) {
        throw std::runtime_error(std::string(action) + ": " + vaErrorStr(status));
    }
}

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {
        if (fd_ < 0) {
            throw std::runtime_error("Cannot open or duplicate VAAPI descriptor");
        }
    }
    ~Descriptor() { ::close(fd_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

struct ImportedSurface {
    VADisplay display{};
    VASurfaceID id{VA_INVALID_ID};
    ~ImportedSurface() {
        if (id != VA_INVALID_ID) {
            vaDestroySurfaces(display, &id, 1);
        }
    }
};

struct PipelineBuffer {
    VADisplay display{};
    VABufferID id{VA_INVALID_ID};
    ~PipelineBuffer() {
        if (id != VA_INVALID_ID) {
            vaDestroyBuffer(display, id);
        }
    }
};

} // namespace

struct VaapiDmabuf::Impl {
    const bool fastScaling = [] {
        const char* mode = std::getenv("LANREMOTE_VAAPI_SCALING");
        return mode && std::string_view(mode) == "fast";
    }();
    ffmpeg::Buffer device;
    ffmpeg::Buffer frames;
    VADisplay display{};
    VAConfigID config{VA_INVALID_ID};
    VAContextID context{VA_INVALID_ID};
    int width{};
    int height{};

    ~Impl() {
        if (context != VA_INVALID_ID) {
            vaDestroyContext(display, context);
        }
        if (config != VA_INVALID_ID) {
            vaDestroyConfig(display, config);
        }
    }

    void open() {
        namespace fs = std::filesystem;
        std::vector<fs::path> nodes;
        if (const char* preferred = std::getenv("LANREMOTE_VAAPI_DEVICE"); preferred && *preferred) {
            nodes.emplace_back(preferred);
        } else {
            std::error_code error;
            for (fs::directory_iterator it("/dev/dri", error), end; !error && it != end; it.increment(error)) {
                if (it->path().filename().native().starts_with("renderD")) nodes.push_back(it->path());
            }
            std::ranges::sort(nodes);
        }
        for (const auto& node : nodes) {
            const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            const Descriptor render(fd);
            if (drmGetNodeTypeFromFd(render.get()) != DRM_NODE_RENDER) continue;

            AVBufferRef* ref{};
            const int status = av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, node.c_str(), nullptr, 0);
            ffmpeg::Buffer candidate(ref);
            if (status < 0) continue;
            auto* properties = reinterpret_cast<AVHWDeviceContext*>(candidate->data);
            const auto candidateDisplay = static_cast<AVVAAPIDeviceContext*>(properties->hwctx)->display;
            const int maxEntrypoints = vaMaxNumEntrypoints(candidateDisplay);
            if (maxEntrypoints <= 0) continue;
            std::vector<VAEntrypoint> entrypoints(static_cast<std::size_t>(maxEntrypoints));
            const auto supports = [&](VAProfile profile, const auto& matches) {
                int count{};
                return vaQueryConfigEntrypoints(candidateDisplay, profile, entrypoints.data(), &count) == VA_STATUS_SUCCESS &&
                       count > 0 && count <= maxEntrypoints &&
                       std::any_of(entrypoints.begin(), entrypoints.begin() + count, matches);
            };
            if (!supports(VAProfileNone, [](auto entry) { return entry == VAEntrypointVideoProc; })) {
                continue;
            }
            constexpr std::array profiles{VAProfileH264High, VAProfileH264Main, VAProfileH264ConstrainedBaseline};
            const bool encodesH264 = std::ranges::any_of(profiles, [&](auto profile) {
                return supports(profile, [](auto entry) {
                    return entry == VAEntrypointEncSlice || entry == VAEntrypointEncSliceLP;
                });
            });
            if (encodesH264 || !device) {
                device = std::move(candidate);
                display = candidateDisplay;
            }
            if (encodesH264) break;
        }
        if (!device) {
            throw std::runtime_error("No DRM render node supports VAAPI video processing");
        }
        checkVa(vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config),
                "Create VAAPI VPP configuration");
        spdlog::info("Wayland VAAPI DMA-BUF VPP scaling={}", fastScaling ? "fast" : "default(vebox)");
    }

    void configure(int w, int h) {
        if (context != VA_INVALID_ID && width == w && height == h) {
            return;
        }
        if (context != VA_INVALID_ID) {
            vaDestroyContext(display, context);
            context = VA_INVALID_ID;
        }
        frames = ffmpeg::allocated(ffmpeg::Buffer(av_hwframe_ctx_alloc(device.get())));
        auto* params = reinterpret_cast<AVHWFramesContext*>(frames->data);
        params->format = AV_PIX_FMT_VAAPI;
        params->sw_format = AV_PIX_FMT_NV12;
        params->width = w;
        params->height = h;
        params->initial_pool_size = 8;
        ffmpeg::check(av_hwframe_ctx_init(frames.get()), "Initialize VAAPI VPP output surfaces");
        checkVa(vaCreateContext(display, config, w, h, VA_PROGRESSIVE, nullptr, 0, &context),
                "Create VAAPI VPP context");
        width = w;
        height = h;
    }
};

VaapiDmabuf::VaapiDmabuf() : impl_(std::make_unique<Impl>()) { impl_->open(); }
VaapiDmabuf::~VaapiDmabuf() = default;

RawVideoFrame VaapiDmabuf::convert(int fd, unsigned offset, unsigned pitch, std::uint64_t modifier, bool alpha,
                                 int width, int height, WaylandCrop crop, int outputWidth, int outputHeight,
                                 std::int64_t pts) {
    if (width <= 0 || height <= 0 || crop.width < 2 || crop.height < 2 ||
        pitch < static_cast<unsigned>(width) * 4) {
        throw std::runtime_error("Invalid packed DMA-BUF geometry");
    }
    const auto allocation = ::lseek(fd, 0, SEEK_END);
    const auto needed = std::uint64_t{offset} + std::uint64_t{pitch} * (height - 1) + 4u * width;
    if (allocation <= 0 || static_cast<std::uint64_t>(allocation) < needed ||
        static_cast<std::uint64_t>(allocation) > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("Invalid DMA-BUF object size");
    }
    impl_->configure(outputWidth, outputHeight);
    const auto display = impl_->display;
    VADRMPRIMESurfaceDescriptor prime{};
    prime.fourcc = alpha ? VA_FOURCC_BGRA : VA_FOURCC_BGRX;
    prime.width = width;
    prime.height = height;
    prime.num_objects = 1;
    prime.objects[0] = {fd, static_cast<std::uint32_t>(allocation), modifier};
    prime.num_layers = 1;
    prime.layers[0].drm_format = alpha ? DRM_FORMAT_ARGB8888 : DRM_FORMAT_XRGB8888;
    prime.layers[0].num_planes = 1;
    prime.layers[0].offset[0] = offset;
    prime.layers[0].pitch[0] = pitch;

    VASurfaceAttrib attributes[3]{};
    attributes[0] = {VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_SETTABLE, {}};
    attributes[0].value.type = VAGenericValueTypeInteger;
    attributes[0].value.value.i = static_cast<int>(prime.fourcc);
    attributes[1] = {VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_SETTABLE, {}};
    attributes[1].value.type = VAGenericValueTypeInteger;
    attributes[1].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attributes[2] = {VASurfaceAttribExternalBufferDescriptor, VA_SURFACE_ATTRIB_SETTABLE, {}};
    attributes[2].value.type = VAGenericValueTypePointer;
    attributes[2].value.value.p = &prime;
    ImportedSurface source{display};
    checkVa(vaCreateSurfaces(display, VA_RT_FORMAT_RGB32, width, height, &source.id, 1, attributes, 3),
            "Import PipeWire DMA-BUF");

    auto output = ffmpeg::allocated(ffmpeg::Frame(av_frame_alloc()));
    ffmpeg::check(av_hwframe_get_buffer(impl_->frames.get(), output.get(), 0), "Allocate VPP result surface");
    const auto target = static_cast<VASurfaceID>(reinterpret_cast<std::uintptr_t>(output->data[3]));
    VARectangle region{static_cast<short>(crop.x), static_cast<short>(crop.y),
                       static_cast<unsigned short>(crop.width), static_cast<unsigned short>(crop.height)};
    VAProcPipelineParameterBuffer params{};
    params.surface = source.id;
    params.surface_region = &region;
    params.output_color_standard = VAProcColorStandardBT709;
    params.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    params.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    // On Intel iHD, FAST sends 4K-to-2K BGRA-to-NV12 through RCS, competing
    // with Mutter. Default scaling used VEBOX/SFC with 0.00 ms RCS in profiling.
    params.filter_flags = impl_->fastScaling ? VA_FILTER_SCALING_FAST : 0;
    PipelineBuffer pipeline{display};
    checkVa(vaCreateBuffer(display, impl_->context, VAProcPipelineParameterBufferType,
                           sizeof(params), 1, &params, &pipeline.id), "Build VAAPI VPP parameters");
    checkVa(vaBeginPicture(display, impl_->context, target), "Begin VAAPI VPP");
    const auto rendered = vaRenderPicture(display, impl_->context, &pipeline.id, 1);
    const auto ended = vaEndPicture(display, impl_->context);
    const auto ready = ended == VA_STATUS_SUCCESS ? vaSyncSurface(display, target) : ended;
    checkVa(rendered, "Submit VAAPI VPP");
    checkVa(ended, "End VAAPI VPP");
    checkVa(ready, "Wait for VAAPI VPP before returning the PipeWire buffer");

    return {pts, outputWidth, outputHeight, PixelFormat::NV12, {}, ColorMatrix::Bt709,
            std::shared_ptr<void>(output.release(), ffmpeg::Deleter<av_frame_free>{})};
}

} // namespace lanremote::wayland
