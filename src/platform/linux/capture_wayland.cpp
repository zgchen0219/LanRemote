#include "platform/interfaces.hpp"
#include "core/cursor_shape.hpp"
#include "core/stream_resolution.hpp"
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
#include "platform/linux/vaapi_dmabuf.hpp"
#include <drm_fourcc.h>
#endif
#include "platform/linux/wayland_portal.hpp"

#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/param.h>
#include <spa/param/video/format-utils.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

namespace lanremote::wayland {
namespace {

using Clock = std::chrono::steady_clock;
constexpr unsigned maximumDimension = 8192;

void check(int code, const char* operation) {
    if (code < 0) {
        throw std::system_error(-code, std::generic_category(), operation);
    }
}

template<class T>
T* require(T* value, const char* operation) {
    if (!value) {
        throw std::system_error(errno ? errno : EIO, std::generic_category(), operation);
    }
    return value;
}

class MappedPlane {
public:
    explicit MappedPlane(const spa_data& data) {
        if (data.maxsize == 0 || !data.chunk || (data.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) ||
            (data.type != SPA_DATA_MemPtr && data.type != SPA_DATA_MemFd)) {
            return;
        }
        if (data.data) {
            bytes_ = static_cast<const std::uint8_t*>(data.data);
        } else if (data.type == SPA_DATA_MemFd) {
            map(data);
        }
        if (bytes_) {
            capacity_ = data.maxsize;
            offset_ = data.chunk->offset % data.maxsize;
            length_ = std::min(data.chunk->size, data.maxsize);
            stride_ = data.chunk->stride;
        }
    }

    ~MappedPlane() {
        if (mapping_ != MAP_FAILED) {
            ::munmap(mapping_, mappingLength_);
        }
    }

    MappedPlane(const MappedPlane&) = delete;
    MappedPlane& operator=(const MappedPlane&) = delete;

    std::size_t pitch(std::size_t fallback) const {
        const auto stride = static_cast<std::int64_t>(stride_);
        return stride == 0 ? fallback : static_cast<std::size_t>(stride < 0 ? -stride : stride);
    }

    bool copyRows(std::size_t offset, std::size_t pitch, std::size_t sourceRows, std::size_t outputRows,
                  std::size_t rowBytes, std::uint8_t* output, std::size_t x, std::size_t y) const {
        if (!bytes_ || offset > length_ || x > pitch || rowBytes > pitch - x || outputRows == 0 ||
            y > sourceRows || outputRows > sourceRows - y) {
            return false;
        }
        const auto lastRow = stride_ < 0 ? sourceRows - 1 - y : y + outputRows - 1;
        const auto available = length_ - offset;
        if (x + rowBytes > available || lastRow > (available - x - rowBytes) / pitch) {
            return false;
        }
        for (std::size_t row = 0; row < outputRows; ++row) {
            const auto sourceRow = stride_ < 0 ? sourceRows - 1 - y - row : y + row;
            const auto position = (offset_ + offset + sourceRow * pitch + x) % capacity_;
            const auto first = std::min(rowBytes, capacity_ - position);
            std::memcpy(output, bytes_ + position, first);
            if (first < rowBytes) {
                std::memcpy(output + first, bytes_, rowBytes - first);
            }
            output += rowBytes;
        }
        return true;
    }

private:
    void map(const spa_data& data) {
        const long page = ::sysconf(_SC_PAGESIZE);
        if (page <= 0 || data.fd < 0 || data.fd > std::numeric_limits<int>::max()) {
            return;
        }
        const auto fd = static_cast<int>(data.fd);
        const auto offset = static_cast<std::size_t>(data.mapoffset);
        const auto offsetInPage = offset % static_cast<std::size_t>(page);
        struct stat info{};
        if (::fstat(fd, &info) != 0 || info.st_size < 0 ||
            static_cast<std::uint64_t>(offset) + data.maxsize > static_cast<std::uint64_t>(info.st_size)) {
            return;
        }
        mappingLength_ = offsetInPage + data.maxsize;
        mapping_ = ::mmap(nullptr, mappingLength_, PROT_READ, MAP_SHARED, fd, static_cast<off_t>(offset - offsetInPage));
        if (mapping_ != MAP_FAILED) {
            bytes_ = static_cast<const std::uint8_t*>(mapping_) + offsetInPage;
        }
    }

    void* mapping_{MAP_FAILED};
    std::size_t mappingLength_{};
    const std::uint8_t* bytes_{};
    std::size_t capacity_{};
    std::size_t offset_{};
    std::size_t length_{};
    std::int32_t stride_{};
};

ColorMatrix colorMatrix(spa_video_color_matrix matrix) {
    if (matrix == SPA_VIDEO_COLOR_MATRIX_BT709) {
        return ColorMatrix::Bt709;
    }
    if (matrix == SPA_VIDEO_COLOR_MATRIX_BT601) {
        return ColorMatrix::Bt601;
    }
    return ColorMatrix::Unknown;
}

void limitNv12Range(RawVideoFrame& frame) {
    const auto luma = static_cast<std::size_t>(frame.width) * static_cast<std::size_t>(frame.height);
    for (std::size_t i = 0; i < frame.data.size(); ++i) {
        const int scale = i < luma ? 219 : 224;
        frame.data[i] = static_cast<std::uint8_t>(16 + (frame.data[i] * scale + 127) / 255);
    }
}

WaylandCrop frameCrop(const spa_buffer& buffer, const spa_video_info_raw& format) {
    WaylandCrop crop{};
    const auto* meta = static_cast<const spa_meta_region*>(
        spa_buffer_find_meta_data(&buffer, SPA_META_VideoCrop, sizeof(spa_meta_region)));
    if (meta && meta->region.size.width <= maximumDimension && meta->region.size.height <= maximumDimension) {
        crop = {meta->region.position.x, meta->region.position.y,
                static_cast<int>(meta->region.size.width), static_cast<int>(meta->region.size.height)};
    }
    return waylandFrameCrop(static_cast<int>(format.size.width), static_cast<int>(format.size.height),
                            crop, format.format == SPA_VIDEO_FORMAT_NV12);
}

std::optional<RawVideoFrame> copyFrame(const spa_buffer& buffer, const spa_video_info_raw& format,
                                       WaylandCrop crop, Clock::time_point now, FrameBufferPool& buffers) {
    if (buffer.n_datas == 0 || !buffer.datas || crop.width <= 0 || crop.height <= 0) {
        return std::nullopt;
    }

    const auto width = static_cast<std::size_t>(crop.width);
    const auto height = static_cast<std::size_t>(crop.height);
    const auto x = static_cast<std::size_t>(crop.x);
    const auto y = static_cast<std::size_t>(crop.y);
    const auto pts = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    RawVideoFrame frame{pts, static_cast<int>(width), static_cast<int>(height), PixelFormat::BGRA, {}};
    frame.color_matrix = colorMatrix(format.color_matrix);
    const MappedPlane first(buffer.datas[0]);
    if (format.format == SPA_VIDEO_FORMAT_NV12) {
        frame.format = PixelFormat::NV12;
        const auto luma = width * height;
        frame.data = buffers.acquire(luma + luma / 2);
        const auto minimumPitch = static_cast<std::size_t>((format.size.width + 1u) & ~1u);
        const auto yPitch = first.pitch(minimumPitch);
        if (!first.copyRows(0, yPitch, format.size.height, height, width, frame.data.data(), x, y)) {
            return std::nullopt;
        }

        const auto uvSourceRows = (static_cast<std::size_t>(format.size.height) + 1) / 2;
        auto* uv = frame.data.data() + luma;
        if (buffer.n_datas > 1) {
            const MappedPlane second(buffer.datas[1]);
            if (!second.copyRows(0, second.pitch(minimumPitch), uvSourceRows, height / 2, width, uv, x, y / 2)) {
                return std::nullopt;
            }
        } else if (!first.copyRows(yPitch * format.size.height, yPitch, uvSourceRows, height / 2, width, uv, x, y / 2)) {
            return std::nullopt;
        }
        if (format.color_range == SPA_VIDEO_COLOR_RANGE_0_255) {
            limitNv12Range(frame);
        }
        return frame;
    }

    const auto rowBytes = width * 4;
    const auto sourceDefaultPitch = static_cast<std::size_t>(format.size.width) * 4;
    frame.data = buffers.acquire(rowBytes * height);
    if (!first.copyRows(0, first.pitch(sourceDefaultPitch), format.size.height, height, rowBytes, frame.data.data(), x * 4, y)) {
        return std::nullopt;
    }
    if (format.format == SPA_VIDEO_FORMAT_RGBx) {
        for (std::size_t pixel = 0; pixel < frame.data.size(); pixel += 4) {
            std::swap(frame.data[pixel], frame.data[pixel + 2]);
        }
    }
    return frame;
}

class LoopLock {
public:
    explicit LoopLock(pw_thread_loop* loop) : loop_(loop) { pw_thread_loop_lock(loop_); }
    ~LoopLock() { pw_thread_loop_unlock(loop_); }
    LoopLock(const LoopLock&) = delete;
    LoopLock& operator=(const LoopLock&) = delete;
private:
    pw_thread_loop* loop_;
};

class CaptureStream {
public:
    CaptureStream(WaylandPortal& portal, std::uint32_t node, unsigned fps, IScreenCapturer::FrameCallback callback,
                  IScreenCapturer::CursorCallback cursor, int logicalWidth, bool useGpu,
                  int maxWidth, int maxHeight, std::function<void()> fallback)
        : portal_(portal), node_(node), fps_(fps), callback_(std::move(callback)), cursor_(std::move(cursor)),
          logicalWidth_(logicalWidth), useGpu_(useGpu),
          maxWidth_(maxWidth), maxHeight_(maxHeight), fallback_(std::move(fallback)) {
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        if (useGpu_) {
            gpu_ = std::make_unique<VaapiDmabuf>();
        }
#else
        static_cast<void>(maxWidth_);
        static_cast<void>(maxHeight_);
#endif
    }

    ~CaptureStream() {
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        if (gpuWorker_.joinable()) {
            {
                const LoopLock loopLock(loop_);
                std::lock_guard lock(gpuMutex_);
                gpuStopping_ = true;
                recycleGpuBuffer(gpuPending_);
            }
            gpuWorker_.request_stop();
            gpuWorker_.join();
            const LoopLock loopLock(loop_);
            std::lock_guard lock(gpuMutex_);
            recycleGpuBuffer(gpuOwned_);
            gpuWork_.reset();
        }
#endif
        if (loopStarted_) {
            pw_thread_loop_stop(loop_);
        }
        if (stream_) {
            spa_hook_remove(&listener_);
            pw_stream_destroy(stream_);
        }
        if (core_) {
            pw_core_disconnect(core_);
        }
        if (context_) {
            pw_context_destroy(context_);
        }
        if (loop_) {
            pw_thread_loop_destroy(loop_);
        }
        portal_.updateStreamGeometry(node_, 0, 0);
    }

    void connect() {
        static std::once_flag init;
        std::call_once(init, [] { pw_init(nullptr, nullptr); });
        loop_ = require(pw_thread_loop_new("lanremote-pipewire", nullptr), "Create PipeWire thread loop");
        check(pw_thread_loop_start(loop_), "Start PipeWire thread loop");
        loopStarted_ = true;

        // Request the socket before taking the PipeWire lock; D-Bus has its own worker.
        const int fd = portal_.openPipeWireRemote();
        const LoopLock lock(loop_);
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (!context_) {
            const int error = errno ? errno : EIO;
            ::close(fd);
            throw std::system_error(error, std::generic_category(), "Create PipeWire context");
        }
        core_ = require(pw_context_connect_fd(context_, fd, nullptr, 0), "Connect Portal PipeWire socket");
        auto* properties = require(pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                     PW_KEY_MEDIA_ROLE, "Screen", nullptr), "Create PipeWire properties");
        stream_ = require(pw_stream_new(core_, "LanRemote screen capture", properties), "Create PipeWire stream");
        pw_stream_add_listener(stream_, &listener_, &events(), this);

        spa_pod_builder builder{};
        alignas(std::uint64_t) std::array<std::uint8_t, 2048> podMemory{};
        spa_pod_builder_init(&builder, podMemory.data(), podMemory.size());
        const spa_rectangle preferredSize{1920, 1080};
        const spa_rectangle minimumSize{2, 2};
        const spa_rectangle maximumSize{maximumDimension, maximumDimension};
        const spa_fraction preferredRate{fps_, 1};
        const spa_fraction unknownRate{0, 1};
        const spa_fraction minRate{1, 1};
        std::array<const spa_pod*, 3> formats{};
        unsigned count{};
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        if (gpu_) {
            for (const auto pixelFormat : {SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA}) {
                spa_pod_frame gpuFormat{};
                check(spa_pod_builder_push_object(&builder, &gpuFormat, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat),
                      "Start PipeWire DMA-BUF format");
                check(spa_pod_builder_add(&builder,
                    SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                    SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                    SPA_FORMAT_VIDEO_format, SPA_POD_Id(pixelFormat),
                    SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferredSize, &minimumSize, &maximumSize),
                    SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&unknownRate, &unknownRate, &preferredRate),
                    SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&preferredRate, &minRate, &preferredRate), 0),
                      "Build PipeWire DMA-BUF format");
                check(spa_pod_builder_prop(&builder, SPA_FORMAT_VIDEO_modifier,
                          SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE), "Add DRM modifier property");
                spa_pod_frame modifiers{};
                check(spa_pod_builder_push_choice(&builder, &modifiers, SPA_CHOICE_Enum, 0), "Start DRM modifiers");
                const std::uint64_t modifierList[] = {
                    I915_FORMAT_MOD_Y_TILED, I915_FORMAT_MOD_Y_TILED, I915_FORMAT_MOD_X_TILED,
                    I915_FORMAT_MOD_Yf_TILED,
#ifdef I915_FORMAT_MOD_4_TILED
                    I915_FORMAT_MOD_4_TILED,
#endif
                    DRM_FORMAT_MOD_LINEAR,
                    DRM_FORMAT_MOD_INVALID,
                };
                for (auto modifier : modifierList) {
                    check(spa_pod_builder_long(&builder, static_cast<std::int64_t>(modifier)), "Add DRM modifier");
                }
                spa_pod_builder_pop(&builder, &modifiers);
                formats[count++] = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &gpuFormat));
            }
        }
#endif
        spa_pod_frame formatFrame{};
        check(spa_pod_builder_push_object(&builder, &formatFrame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat),
              "Start PipeWire video format");
        check(spa_pod_builder_add(&builder,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_NV12,
                                                            SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferredSize, &minimumSize, &maximumSize),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&unknownRate, &unknownRate, &preferredRate),
            SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&preferredRate, &minRate, &preferredRate), 0),
              "Build PipeWire video format");
        const spa_pod* format = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &formatFrame));
        if (!format) {
            throw std::runtime_error("Construct PipeWire video format");
        }
        // A compositor may mark a DMA-BUF as mappable. On the GPU attempt, only
        // map MemFd buffers explicitly in the CPU fallback reader.
        const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_DONT_RECONNECT |
                                                        (useGpu_ ? 0 : PW_STREAM_FLAG_MAP_BUFFERS));
        formats[count++] = format;
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        if (gpu_) {
            gpuWorker_ = std::jthread([this](std::stop_token stop) { processGpu(stop); });
        }
#endif
        check(pw_stream_connect(stream_, PW_DIRECTION_INPUT, node_, flags, formats.data(), count),
              "Connect PipeWire capture stream");
        waitUntilConnected();
    }

private:
    static const pw_stream_events& events() {
        static const auto value = [] {
            pw_stream_events result{};
            result.version = PW_VERSION_STREAM_EVENTS;
            result.state_changed = &CaptureStream::stateChanged;
            result.param_changed = &CaptureStream::formatChanged;
            result.process = &CaptureStream::process;
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
            result.remove_buffer = [](void* data, pw_buffer* removed) {
                auto& self = *static_cast<CaptureStream*>(data);
                std::lock_guard lock(self.gpuMutex_);
                if (self.gpuPending_ == removed) self.gpuPending_ = nullptr;
                if (self.gpuOwned_ == removed) {
                    self.gpuOwned_ = nullptr;
                }
            };
#endif
            return result;
        }();
        return value;
    }

    void waitUntilConnected() const {
        timespec deadline{};
        check(pw_thread_loop_get_time(loop_, &deadline, 5'000'000'000), "Set PipeWire connection timeout");
        while (true) {
            const char* error = nullptr;
            const auto state = pw_stream_get_state(stream_, &error);
            if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
                return;
            }
            if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
                throw std::runtime_error(error ? error : "PipeWire stream disconnected");
            }
            const int result = pw_thread_loop_timed_wait_full(loop_, &deadline);
            if (result == ETIMEDOUT || result == -ETIMEDOUT) {
                throw std::runtime_error("Timed out connecting to the Portal PipeWire source");
            }
            check(result, "Wait for PipeWire capture stream");
        }
    }

    static void stateChanged(void* data, pw_stream_state previous, pw_stream_state state, const char* error) noexcept {
        auto& self = *static_cast<CaptureStream*>(data);
        if (state == PW_STREAM_STATE_ERROR ||
            (state == PW_STREAM_STATE_UNCONNECTED && previous >= PW_STREAM_STATE_PAUSED)) {
            try {
                spdlog::warn("Wayland PipeWire stream stopped: {}", error ? error : pw_stream_state_as_string(state));
                if (self.useGpu_) {
                    self.fallback_();
                }
            } catch (...) {
            }
        }
        pw_thread_loop_signal(self.loop_, false);
    }

    static void formatChanged(void* data, std::uint32_t id, const spa_pod* pod) noexcept {
        auto& self = *static_cast<CaptureStream*>(data);
        if (id != SPA_PARAM_Format) {
            return;
        }
        self.format_ = {};
        self.lastAccepted_ = {};
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        {
            std::lock_guard lock(self.gpuMutex_);
            self.recycleGpuBuffer(self.gpuPending_);
        }
#endif
        if (!pod) {
            self.portal_.updateStreamGeometry(self.node_, 0, 0);
            return;
        }

        std::uint32_t type{};
        std::uint32_t subtype{};
        spa_video_info_raw negotiated{};
        if (spa_format_parse(pod, &type, &subtype) < 0 || type != SPA_MEDIA_TYPE_video ||
            subtype != SPA_MEDIA_SUBTYPE_raw || spa_format_video_raw_parse(pod, &negotiated) < 0 ||
            negotiated.size.width < 2 || negotiated.size.height < 2 ||
            negotiated.size.width > maximumDimension || negotiated.size.height > maximumDimension ||
            (negotiated.format != SPA_VIDEO_FORMAT_BGRx && negotiated.format != SPA_VIDEO_FORMAT_BGRA &&
             negotiated.format != SPA_VIDEO_FORMAT_NV12 && negotiated.format != SPA_VIDEO_FORMAT_RGBx)) {
            pw_stream_set_error(self.stream_, -EINVAL, "%s", "Unsupported PipeWire screen format");
            return;
        }

        spa_pod_builder builder{};
        alignas(std::uint64_t) std::array<std::uint8_t, 512> podMemory{};
        spa_pod_builder_init(&builder, podMemory.data(), podMemory.size());
        const bool modifier = spa_pod_find_prop(pod, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
        const auto memoryTypes = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr) |
                                ((self.useGpu_ && modifier) ? (1 << SPA_DATA_DmaBuf) : 0);
        spa_pod_frame bufferFrame{};
        if (spa_pod_builder_push_object(&builder, &bufferFrame, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers) < 0 ||
            spa_pod_builder_add(&builder, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
                                SPA_PARAM_BUFFERS_dataType, SPA_POD_Int(memoryTypes), 0) < 0) {
            pw_stream_set_error(self.stream_, -EINVAL, "%s", "Cannot construct PipeWire buffer format");
            return;
        }
        const spa_pod* buffers = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &bufferFrame));
        spa_pod_frame metaFrame{};
        if (spa_pod_builder_push_object(&builder, &metaFrame, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta) < 0 ||
            spa_pod_builder_add(&builder, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop),
                                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_region)), 0) < 0) {
            pw_stream_set_error(self.stream_, -EINVAL, "%s", "Cannot construct PipeWire crop metadata format");
            return;
        }
        const spa_pod* meta = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &metaFrame));
        std::array<const spa_pod*, 3> params{buffers, meta, nullptr};
        unsigned count = 2;
        if (self.cursor_) {
            constexpr int headerSize = sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap);
            constexpr int allocation = headerSize + 384 * 384 * 4;
            if (spa_pod_builder_push_object(&builder, &metaFrame, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta) < 0 ||
                spa_pod_builder_add(&builder, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
                    SPA_PARAM_META_size, SPA_POD_CHOICE_RANGE_Int(allocation, headerSize, 1024 * 1024 * 4), 0) < 0) {
                pw_stream_set_error(self.stream_, -EINVAL, "%s", "Cannot construct PipeWire cursor metadata format");
                return;
            }
            params[count++] = static_cast<spa_pod*>(spa_pod_builder_pop(&builder, &metaFrame));
        }
        if (!buffers || !meta || (self.cursor_ && !params[2]) ||
            pw_stream_update_params(self.stream_, params.data(), count) < 0) {
            pw_stream_set_error(self.stream_, -EINVAL, "%s", "Cannot negotiate PipeWire memory buffers");
            return;
        }
        self.format_ = negotiated;
        self.portal_.updateStreamGeometry(self.node_, static_cast<int>(negotiated.size.width),
                                          static_cast<int>(negotiated.size.height));
    }

    void updateCursor(const spa_buffer& buffer) {
        const auto* meta = spa_buffer_find_meta(&buffer, SPA_META_Cursor);
        const auto* cursor = static_cast<const spa_meta_cursor*>(
            spa_buffer_find_meta_data(&buffer, SPA_META_Cursor, sizeof(spa_meta_cursor)));
        if (!meta || !cursor) {
            return;
        }
        bool visible = cursor->id != 0;
        if (visible && cursor->bitmap_offset != 0) {
            const auto offset = static_cast<std::size_t>(cursor->bitmap_offset);
            if (offset < sizeof(*cursor) || offset > meta->size || meta->size - offset < sizeof(spa_meta_bitmap)) {
                return;
            }
            const auto* start = reinterpret_cast<const std::uint8_t*>(cursor) + offset;
            spa_meta_bitmap bitmap{};
            std::memcpy(&bitmap, start, sizeof(bitmap));
            visible = bitmap.offset != 0;
            if (visible && !updateCursorBitmap(*cursor, bitmap, start, meta->size - offset)) {
                return;
            }
        }
        const auto id = visible ? cursorBitmap_.shape_id : 0;
        const auto state = std::pair{visible, id};
        if (state == lastCursor_) {
            return;
        }
        lastCursor_ = state;
        CursorShape shape = visible ? cursorBitmap_ : CursorShape{};
        shape.visible = visible;
        cursor_(std::move(shape));
    }

    bool updateCursorBitmap(const spa_meta_cursor& cursor, const spa_meta_bitmap& bitmap,
                            const std::uint8_t* start, std::size_t size) {
        const auto [width, height] = bitmap.size;
        const auto rowSize = static_cast<std::size_t>(width) * 4;
        const auto stride = static_cast<std::size_t>(std::abs(static_cast<std::int64_t>(bitmap.stride)));
        if (!width || !height || width > maxCursorDimension || height > maxCursorDimension ||
            stride < rowSize || bitmap.offset < sizeof(bitmap) || bitmap.offset > size ||
            stride * (height - 1) + rowSize > size - bitmap.offset) {
            return false;
        }
        unsigned red{}, green{1}, blue{2}, alpha{3};
        switch (bitmap.format) {
        case SPA_VIDEO_FORMAT_RGBA: break;
        case SPA_VIDEO_FORMAT_BGRA: red = 2; blue = 0; break;
        case SPA_VIDEO_FORMAT_ARGB: red = 1; green = 2; blue = 3; alpha = 0; break;
        default: return false;
        }
        CursorShape shape;
        shape.width = static_cast<int>(width);
        shape.height = static_cast<int>(height);
        shape.hotspot_x = std::clamp(cursor.hotspot.x, 0, shape.width - 1);
        shape.hotspot_y = std::clamp(cursor.hotspot.y, 0, shape.height - 1);
        if (logicalWidth_ > 0 && format_.size.width > 0) {
            shape.scale_factor = static_cast<float>(format_.size.width) / static_cast<float>(logicalWidth_);
        }
        shape.rgba.resize(rowSize * height);
        for (unsigned y = 0; y < height; ++y) {
            const auto* source = start + bitmap.offset + (bitmap.stride < 0 ? height - 1 - y : y) * stride;
            auto* dest = shape.rgba.data() + y * rowSize;
            for (unsigned x = 0; x < width; ++x, source += 4, dest += 4) {
                dest[0] = source[red]; dest[1] = source[green];
                dest[2] = source[blue]; dest[3] = source[alpha];
            }
        }
        unpremultiplyCursor(shape.rgba);
        shape.shape_id = cursorShapeId(shape);
        cursorBitmap_ = std::move(shape);
        return true;
    }

    static void process(void* data) noexcept {
        auto& self = *static_cast<CaptureStream*>(data);
        pw_buffer* latest = nullptr;
        const auto now = Clock::now();
        self.logCadence(now);
        for (unsigned count = 0; count < 32; ++count) {
            auto* buffer = pw_stream_dequeue_buffer(self.stream_);
            if (!buffer) {
                break;
            }
            if (self.cursor_ && buffer->buffer) {
                try {
                    self.updateCursor(*buffer->buffer);
                } catch (...) {
                    self.warnFrameFailure();
                }
            }
            const auto* spa = buffer->buffer;
            if (!spa || !spa->n_datas || !spa->datas || !spa->datas[0].chunk || !spa->datas[0].chunk->size) {
                ++self.metadataBuffers_;
                pw_stream_queue_buffer(self.stream_, buffer);
                continue;
            }
            ++self.videoBuffers_;
            if (latest) {
                ++self.supersededBuffers_;
                pw_stream_queue_buffer(self.stream_, latest);
            }
            latest = buffer;
        }
        if (!latest) {
            return;
        }

        std::optional<RawVideoFrame> frame;
        try {
            const auto interval = std::chrono::nanoseconds(1'000'000'000 / self.fps_);
            const auto minGap = interval * 3 / 4;
            if (self.lastAccepted_ != Clock::time_point{} && now < self.lastAccepted_ + minGap) {
                ++self.limitedBuffers_;
            } else if (self.format_.size.width != 0) {
                const auto crop = frameCrop(*latest->buffer, self.format_);
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
                const auto& buffer = *latest->buffer;
                if (self.gpu_ && buffer.n_datas && buffer.datas && buffer.datas[0].type == SPA_DATA_DmaBuf) {
                    std::lock_guard lock(self.gpuMutex_);
                    if (!self.gpuFailed_ && !self.gpuStopping_) {
                        if (self.gpuBusy_) {
                            ++self.busyBuffers_;
                            self.recycleGpuBuffer(self.gpuPending_);
                            self.gpuPending_ = latest;
                            self.gpuPendingTime_ = now;
                            self.lastAccepted_ = now;
                            return;
                        }
                        if (self.enqueueGpu(*latest, crop, now)) {
                            self.lastAccepted_ = now;
                            return; // The GPU worker requeues the buffer after VPP.
                        }
                        self.gpuFailed_ = true;
                        self.fallback_();
                    }
                } else
#endif
                {
                    if (!self.reportedCpu_) {
                        self.reportedCpu_ = true;
                        spdlog::info("Wayland capture using CPU-mapped PipeWire buffers");
                    }
                    frame = copyFrame(*latest->buffer, self.format_, crop, now, self.buffers_);
                }
                if (frame) {
                    self.portal_.updateStreamGeometry(self.node_, static_cast<int>(self.format_.size.width),
                                                      static_cast<int>(self.format_.size.height), crop);
                }
            }
        } catch (...) {
            self.warnFrameFailure();
        }
        pw_stream_queue_buffer(self.stream_, latest);
        if (frame) {
            self.lastAccepted_ = now;
            try {
                self.callback_(std::move(*frame));
            } catch (...) {
                self.warnFrameFailure();
            }
        }
    }

    void logCadence(Clock::time_point now) {
        if (!diagnostics_ || now - cadenceStart_ < std::chrono::seconds(1)) {
            return;
        }
        if (cadenceStart_ != Clock::time_point{}) {
            spdlog::info("PipeWire buffers video {} metadata-only/empty {} superseded {} limited {} GPU busy {}",
                         videoBuffers_, metadataBuffers_, supersededBuffers_, limitedBuffers_, busyBuffers_);
        }
        cadenceStart_ = now;
        videoBuffers_ = metadataBuffers_ = supersededBuffers_ = limitedBuffers_ = busyBuffers_ = 0;
    }

#ifdef LANREMOTE_HAS_VAAPI_DMABUF
    struct GpuWork {
        pw_buffer* buffer{};
        std::shared_ptr<int> descriptor;
        unsigned offset{};
        unsigned stride{};
        spa_video_info_raw format;
        WaylandCrop crop;
        Clock::time_point captured;
    };

    // The PipeWire loop lock is always acquired before gpuMutex_ when both are needed.
    void recycleGpuBuffer(pw_buffer*& buffer) {
        if (buffer) pw_stream_queue_buffer(stream_, std::exchange(buffer, nullptr));
    }

    void promotePendingGpuBuffer() noexcept {
        gpuBusy_ = false;
        if (!gpuPending_) return;
        auto* pending = std::exchange(gpuPending_, nullptr);
        try {
            if (enqueueGpu(*pending, frameCrop(*pending->buffer, format_), gpuPendingTime_)) return;
        } catch (...) {
            warnFrameFailure();
        }
        recycleGpuBuffer(pending);
        gpuFailed_ = true;
        fallback_();
    }

    bool enqueueGpu(pw_buffer& buffer, WaylandCrop crop, Clock::time_point now) {
        const auto& data = *buffer.buffer;
        const auto& plane = data.datas[0];
        if (data.n_datas != 1 || !plane.chunk || plane.chunk->stride <= 0 ||
            (plane.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) || plane.fd < 0 ||
            plane.fd > std::numeric_limits<int>::max() || crop.width < 2 || crop.height < 2 ||
            plane.mapoffset > std::numeric_limits<unsigned>::max() - plane.chunk->offset) {
            return false;
        }
        auto descriptor = std::shared_ptr<int>(new int(-1), [](int* fd) {
            if (*fd >= 0) {
                ::close(*fd);
            }
            delete fd;
        });
        *descriptor = ::fcntl(static_cast<int>(plane.fd), F_DUPFD_CLOEXEC, 0);
        if (*descriptor < 0) {
            return false;
        }
        gpuOwned_ = &buffer;
        gpuBusy_ = true;
        gpuWork_ = GpuWork{&buffer, std::move(descriptor), plane.mapoffset + plane.chunk->offset,
                           static_cast<unsigned>(plane.chunk->stride), format_, crop, now};
        gpuReady_.notify_one();
        return true;
    }

    void processGpu(std::stop_token stop) {
        while (true) {
            GpuWork work{};
            bool stillOwned{};
            {
                std::unique_lock lock(gpuMutex_);
                if (!gpuReady_.wait(lock, stop, [this] { return gpuWork_.has_value(); }) || stop.stop_requested()) {
                    return;
                }
                work = std::move(*gpuWork_);
                gpuWork_.reset();
                stillOwned = gpuOwned_ == work.buffer;
            }
            auto frame = stillOwned ? convertGpu(work) : std::nullopt;
            {
                const LoopLock loopLock(loop_);
                std::lock_guard lock(gpuMutex_);
                if (gpuOwned_ == work.buffer) {
                    recycleGpuBuffer(gpuOwned_);
                } else {
                    frame.reset();
                }
                if (gpuFailed_ || gpuStopping_) {
                    recycleGpuBuffer(gpuPending_);
                    gpuBusy_ = false;
                    frame.reset();
                } else {
                    promotePendingGpuBuffer();
                }
            }
            if (frame && !stop.stop_requested()) {
                try {
                    portal_.updateStreamGeometry(node_, static_cast<int>(work.format.size.width),
                                                 static_cast<int>(work.format.size.height), work.crop);
                    callback_(std::move(*frame));
                } catch (const std::exception& error) {
                    spdlog::warn("Wayland GPU frame delivery failed: {}", error.what());
                }
            }
        }
    }

    std::optional<RawVideoFrame> convertGpu(const GpuWork& work) {
        const auto& crop = work.crop;
        std::optional<RawVideoFrame> frame;
        try {
            const auto [width, height] = computeStreamResolution(crop.width, crop.height, maxWidth_,
                                                                 maxHeight_);
            const auto pts = std::chrono::duration_cast<std::chrono::microseconds>(work.captured.time_since_epoch());
            const auto start = Clock::now();
            frame = gpu_->convert(*work.descriptor, work.offset, work.stride, work.format.modifier,
                work.format.format == SPA_VIDEO_FORMAT_BGRA, work.format.size.width,
                work.format.size.height, crop, width, height, pts.count());
            gpuTime_ += Clock::now() - start;
            ++gpuCount_;
            if (lastGpuLog_ == Clock::time_point{} || Clock::now() - lastGpuLog_ >= std::chrono::seconds(1)) {
                if (gpuCount_ == 1 && lastGpuLog_ == Clock::time_point{}) {
                    spdlog::info("Wayland DMA-BUF + VAAPI GPU {}x{} -> {}x{}, DRM modifier 0x{:x}",
                                 work.format.size.width, work.format.size.height, width, height,
                                 work.format.modifier);
                }
                if (std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS")) {
                    spdlog::info("VAAPI VPP {:.2f} ms ({} frames)",
                        std::chrono::duration<double, std::milli>(gpuTime_).count() / gpuCount_,
                        gpuCount_);
                }
                lastGpuLog_ = Clock::now();
                gpuCount_ = 0;
                gpuTime_ = {};
            }
        } catch (const std::exception& error) {
            {
                std::lock_guard lock(gpuMutex_);
                gpuFailed_ = true;
            }
            spdlog::warn("Wayland DMA-BUF unavailable: {}", error.what());
            fallback_();
        }
        return frame;
    }
#endif

    void warnFrameFailure() noexcept {
        if (!frameFailureLogged_) {
            frameFailureLogged_ = true;
            try {
                spdlog::warn("Wayland capture could not deliver a frame");
            } catch (...) {
            }
        }
    }

    WaylandPortal& portal_;
    std::uint32_t node_;
    unsigned fps_;
    IScreenCapturer::FrameCallback callback_;
    IScreenCapturer::CursorCallback cursor_;
    int logicalWidth_;
    CursorShape cursorBitmap_;
    std::optional<std::pair<bool, std::uint64_t>> lastCursor_;
    pw_thread_loop* loop_{};
    bool loopStarted_{};
    pw_context* context_{};
    pw_core* core_{};
    pw_stream* stream_{};
    spa_hook listener_{};
    spa_video_info_raw format_{};
    FrameBufferPool buffers_;
    Clock::time_point lastAccepted_{};
    const bool diagnostics_ = std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS") != nullptr;
    Clock::time_point cadenceStart_{};
    unsigned videoBuffers_{}, metadataBuffers_{}, supersededBuffers_{}, limitedBuffers_{}, busyBuffers_{};
    bool frameFailureLogged_{};
    bool reportedCpu_{};
    bool useGpu_{};
    int maxWidth_{};
    int maxHeight_{};
    std::function<void()> fallback_;
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
    std::unique_ptr<VaapiDmabuf> gpu_;
    std::mutex gpuMutex_;
    std::condition_variable_any gpuReady_;
    std::optional<GpuWork> gpuWork_;
    pw_buffer* gpuOwned_{};
    pw_buffer* gpuPending_{};
    Clock::time_point gpuPendingTime_{};
    bool gpuStopping_{};
    bool gpuBusy_{};
    std::jthread gpuWorker_;
    bool gpuFailed_{};
    unsigned gpuCount_{};
    Clock::duration gpuTime_{};
    Clock::time_point lastGpuLog_{};
#endif
};

class ScreenCapturer final : public IScreenCapturer {
public:
    explicit ScreenCapturer(std::shared_ptr<WaylandPortal> portal) : portal_(std::move(portal)) {}

    std::vector<DisplayInfo> displays() const override {
        std::vector<DisplayInfo> displays;
        for (const auto& stream : portal_->streams()) {
            displays.push_back({stream.nodeId, "Wayland Display " + std::to_string(displays.size() + 1),
                                stream.width, stream.height, 1, displays.empty()});
        }
        return displays;
    }

    ~ScreenCapturer() override { stop(); }
    bool supportsCursorOffload() const override { return portal_->cursorMode() == PortalCursorMode::Metadata; }
    bool embedsCursor() const override { return portal_->cursorMode() == PortalCursorMode::Embedded; }
    void setCursorCallback(CursorCallback callback) override { cursor_ = std::move(callback); }

    void start(std::uint32_t display, unsigned fps, FrameCallback callback) override {
        start(display, fps, 0, 0, std::move(callback));
    }

    void start(std::uint32_t display, unsigned fps, int maxWidth, int maxHeight, FrameCallback callback) override {
        if (fps == 0 || fps > 240 || !callback) {
            throw std::invalid_argument("Invalid Wayland capture settings");
        }
        stop();
        const auto available = portal_->streams();
        const auto selected = std::ranges::find(available, display, &PortalStream::nodeId);
        if (selected == available.end()) {
            throw std::runtime_error("Selected Wayland stream is unavailable");
        }
        const auto connect = [this, display, fps, maxWidth, maxHeight, callback = std::move(callback),
                              cursor = supportsCursorOffload() ? cursor_ : CursorCallback{},
                              logicalWidth = selected->width](bool gpu) {
            auto capture = std::make_unique<CaptureStream>(*portal_, display, fps, callback,
                cursor, logicalWidth, gpu, maxWidth, maxHeight, [this] { disableHardwareCapture(); });
            capture->connect();
            capture_ = std::move(capture);
        };
#ifdef LANREMOTE_HAS_VAAPI_DMABUF
        const char* disable = std::getenv("LANREMOTE_DISABLE_DMABUF");
        if (!disable || std::string_view(disable) != "1") {
            {
                std::lock_guard lock(fallbackMutex_);
                gpuAttempt_ = true;
                fallbackRequested_ = false;
            }
            try {
                connect(true);
                restart_ = std::jthread([this, connect](std::stop_token stop) {
                    {
                        std::unique_lock lock(fallbackMutex_);
                        if (!fallbackReady_.wait(lock, stop, [this] { return fallbackRequested_; }) ||
                            stop.stop_requested()) {
                            return;
                        }
                    }
                    try {
                        capture_.reset();
                        spdlog::info("Restarting PipeWire capture with CPU buffers");
                        connect(false);
                    } catch (const std::exception& error) {
                        spdlog::warn("CPU capture restart failed: {}", error.what());
                    }
                });
                return;
            } catch (const std::exception& error) {
                capture_.reset();
                spdlog::info("Starting PipeWire with CPU buffers: {}", error.what());
                std::lock_guard lock(fallbackMutex_);
                gpuAttempt_ = false;
            }
        }
#endif
        connect(false);
    }

    bool disableHardwareCapture() override {
        std::lock_guard lock(fallbackMutex_);
        if (!gpuAttempt_) {
            return false;
        }
        fallbackRequested_ = true;
        fallbackReady_.notify_one();
        return true;
    }

    void stop() override {
        if (restart_.joinable()) {
            restart_.request_stop();
            restart_.join();
        }
        capture_.reset();
        std::lock_guard lock(fallbackMutex_);
        gpuAttempt_ = false;
        fallbackRequested_ = false;
    }

    void endSession() noexcept override { portal_->close(); }

private:
    std::shared_ptr<WaylandPortal> portal_;
    CursorCallback cursor_;
    std::unique_ptr<CaptureStream> capture_;
    std::mutex fallbackMutex_;
    std::condition_variable_any fallbackReady_;
    std::jthread restart_;
    bool gpuAttempt_{};
    bool fallbackRequested_{};
};

} // namespace

std::unique_ptr<IScreenCapturer> createScreenCapturer(std::shared_ptr<WaylandPortal> portal) {
    return std::make_unique<ScreenCapturer>(std::move(portal));
}

} // namespace lanremote::wayland
