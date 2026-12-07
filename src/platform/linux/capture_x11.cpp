#include "platform/linux/x11_backend.hpp"

#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xfixes.h>
#undef CursorShape
#include "core/cursor_shape.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string_view>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <thread>
#include <utility>

namespace lanremote::x11 {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void log(std::string_view text) {
    std::fprintf(stderr, "LanRemote X11 capture: %.*s\n", static_cast<int>(text.size()), text.data());
}

// Xlib reports request failures through a process-wide handler. Serialize the
// traps and consume only errors for this thread and its private display.
class RequestErrorTrap {
public:
    explicit RequestErrorTrap(Display* display) : display_(display), lock_(mutex_) {
        previous_.store(XSetErrorHandler(&handle));
        active_ = this;
    }

    ~RequestErrorTrap() {
        XSetErrorHandler(previous_.load());
        active_ = nullptr;
    }

    bool sync() const {
        XSync(display_, False);
        return !failed_;
    }

    bool succeeded() const { return !failed_; }

private:
    static int handle(Display* display, XErrorEvent* event) {
        if (active_ && active_->display_ == display) {
            active_->failed_ = true;
            return 0;
        }
        if (const auto previous = previous_.load(); previous && previous != &handle) {
            return previous(display, event);
        }
        return 0;
    }

    inline static std::mutex mutex_;
    inline static std::atomic<XErrorHandler> previous_{};
    inline static thread_local RequestErrorTrap* active_{};
    Display* display_;
    std::unique_lock<std::mutex> lock_;
    bool failed_{};
};

class SharedImage {
public:
    SharedImage(Display* display, int width, int height) : display_(display) {
        const int screen = DefaultScreen(display);
        image_ = XShmCreateImage(display, DefaultVisual(display, screen), DefaultDepth(display, screen),
                                 ZPixmap, nullptr, &memory_, width, height);
        if (!image_ || image_->bytes_per_line <= 0 ||
            static_cast<std::size_t>(image_->bytes_per_line) >
                std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(height)) {
            return;
        }
        const auto size = static_cast<std::size_t>(image_->bytes_per_line) * height;
        memory_.shmid = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
        if (memory_.shmid == -1) {
            return;
        }
        const auto address = shmat(memory_.shmid, nullptr, 0);
        if (address != reinterpret_cast<void*>(-1)) {
            memory_.shmaddr = static_cast<char*>(address);
            memory_.readOnly = False;
            image_->data = memory_.shmaddr;
            const RequestErrorTrap trap(display);
            attached_ = XShmAttach(display, &memory_) && trap.sync();
        }
        // The kernel releases the segment when both processes detach.
        shmctl(memory_.shmid, IPC_RMID, nullptr);
    }

    ~SharedImage() {
        if (attached_) {
            XShmDetach(display_, &memory_);
            XSync(display_, False);
        }
        if (image_) {
            image_->data = nullptr;
            XDestroyImage(image_);
        }
        if (memory_.shmaddr) {
            shmdt(memory_.shmaddr);
        }
    }

    SharedImage(const SharedImage&) = delete;
    SharedImage& operator=(const SharedImage&) = delete;

    XImage* grab(int x, int y) const {
        if (!attached_) {
            return nullptr;
        }
        const RequestErrorTrap trap(display_);
        const bool captured = XShmGetImage(display_, DefaultRootWindow(display_), image_, x, y, AllPlanes);
        return captured && trap.succeeded() ? image_ : nullptr;
    }

    bool attached() const { return attached_; }

private:
    Display* display_;
    XImage* image_{};
    XShmSegmentInfo memory_{};
    bool attached_{};
};

class DamageTracker {
public:
    explicit DamageTracker(Display* display) : display_(display) {
        int errorBase{}, major{}, minor{};
        if (XDamageQueryExtension(display_, &eventBase_, &errorBase) &&
            XDamageQueryVersion(display_, &major, &minor)) {
            const RequestErrorTrap trap(display_);
            const auto damage = XDamageCreate(display_, DefaultRootWindow(display_), XDamageReportNonEmpty);
            if (trap.sync()) {
                damage_ = damage;
            }
        }
        if (!damage_) {
            log("XDamage is unavailable. Capturing at the requested frame rate.");
        }
    }

    ~DamageTracker() {
        if (damage_) {
            XDamageDestroy(display_, damage_);
        }
    }

    bool dirty() const {
        if (!damage_) {
            return true;
        }
        bool changed = false;
        while (XPending(display_)) {
            XEvent event{};
            XNextEvent(display_, &event);
            changed = changed || event.type == eventBase_ + XDamageNotify;
        }
        if (changed) {
            XDamageSubtract(display_, damage_, None, None);
        }
        return changed;
    }

private:
    Display* display_;
    Damage damage_{};
    int eventBase_{};
};

struct ImageCloser {
    void operator()(XImage* image) const { XDestroyImage(image); }
};
using Image = std::unique_ptr<XImage, ImageCloser>;

std::uint8_t component(unsigned long pixel, unsigned long mask) {
    if (!mask) {
        return 0;
    }
    const unsigned shift = std::countr_zero(mask);
    const auto value = (pixel & mask) >> shift;
    const auto max = mask >> shift;
    return static_cast<std::uint8_t>((value * 255 + max / 2) / max);
}

RawVideoFrame copyImage(XImage& image, Clock::time_point captured, FrameBufferPool& buffers) {
    const int width = image.width;
    const int height = image.height;
    RawVideoFrame frame{
        std::chrono::duration_cast<std::chrono::microseconds>(captured.time_since_epoch()).count(),
        width, height, PixelFormat::BGRA,
        buffers.acquire(static_cast<std::size_t>(width) * height * 4)
    };

    const bool nativeBgr = image.bits_per_pixel == 32 && image.byte_order == LSBFirst &&
        image.red_mask == 0xFF0000 && image.green_mask == 0x00FF00 && image.blue_mask == 0x0000FF;
    for (int y = 0; y < height; ++y) {
        auto* destination = frame.data.data() + static_cast<std::size_t>(y) * width * 4;
        const auto* line = reinterpret_cast<const std::uint8_t*>(image.data) +
            static_cast<std::size_t>(y) * image.bytes_per_line;
        for (int x = 0; x < width; ++x) {
            if (nativeBgr) {
                destination[0] = line[4 * x];
                destination[1] = line[4 * x + 1];
                destination[2] = line[4 * x + 2];
            } else {
                const auto pixel = XGetPixel(&image, x, y);
                destination[0] = component(pixel, image.blue_mask);
                destination[1] = component(pixel, image.green_mask);
                destination[2] = component(pixel, image.red_mask);
            }
            destination[3] = 255;
            destination += 4;
        }
    }
    return frame;
}

std::optional<DisplayTarget> captureTarget(Display* display, std::uint32_t id) {
    auto targets = displayTargets(display);
    const auto found = std::ranges::find_if(targets, [id](const DisplayTarget& target) {
        return target.info.id == id;
    });
    XWindowAttributes root{};
    if (found == targets.end() || !XGetWindowAttributes(display, DefaultRootWindow(display), &root)) {
        return std::nullopt;
    }
    auto target = *found;
    const int right = std::clamp(target.x + target.info.width, 0, root.width);
    const int bottom = std::clamp(target.y + target.info.height, 0, root.height);
    target.x = std::clamp(target.x, 0, root.width);
    target.y = std::clamp(target.y, 0, root.height);
    target.info.width = (right - target.x) & ~1;
    target.info.height = (bottom - target.y) & ~1;
    if (target.info.width < 2 || target.info.height < 2) {
        return std::nullopt;
    }
    return target;
}

bool hasCursorExtension(Display* display) {
    int event{}, error{}, major = 1, minor = 0;
    return XFixesQueryExtension(display, &event, &error) && XFixesQueryVersion(display, &major, &minor);
}

void pollCursor(Display* display, std::optional<unsigned long>& serial, const IScreenCapturer::CursorCallback& callback) {
    const std::unique_ptr<XFixesCursorImage, decltype(&XFree)> image(XFixesGetCursorImage(display), XFree);
    if (!image || serial == image->cursor_serial) {
        return;
    }
    serial = image->cursor_serial;
    CursorShape shape;
    if (image->width && image->height && image->width <= maxCursorDimension && image->height <= maxCursorDimension) {
        shape.width = image->width;
        shape.height = image->height;
        shape.hotspot_x = std::min<int>(image->xhot, shape.width - 1);
        shape.hotspot_y = std::min<int>(image->yhot, shape.height - 1);
        shape.rgba.resize(static_cast<std::size_t>(shape.width) * shape.height * 4);
        for (std::size_t i = 0; i < shape.rgba.size() / 4; ++i) {
            const auto pixel = static_cast<std::uint32_t>(image->pixels[i]);
            shape.rgba[i * 4] = static_cast<std::uint8_t>(pixel >> 16);
            shape.rgba[i * 4 + 1] = static_cast<std::uint8_t>(pixel >> 8);
            shape.rgba[i * 4 + 2] = static_cast<std::uint8_t>(pixel);
            shape.rgba[i * 4 + 3] = static_cast<std::uint8_t>(pixel >> 24);
        }
        if (cursorBitmapVisible(shape.rgba)) {
            unpremultiplyCursor(shape.rgba);
        } else {
            shape = CursorShape{};
            shape.visible = false;
        }
    }
    shape.shape_id = cursorShapeId(shape);
    callback(std::move(shape));
}

void captureLoop(Display* display, DisplayTarget target, unsigned maxFps,
                 const IScreenCapturer::FrameCallback& callback, const IScreenCapturer::CursorCallback& cursor,
                 std::stop_token stop) {
    const auto interval = std::chrono::microseconds(1'000'000 / maxFps);
    const DamageTracker damage(display);
    FrameBufferPool buffers;
    bool trySharedImage = XShmQueryExtension(display);
    if (!trySharedImage) {
        log("MIT-SHM is unavailable. Using XGetImage.");
    }
    std::unique_ptr<SharedImage> shared;
    auto nextKeepalive = Clock::time_point::min();
    auto nextGeometryCheck = Clock::time_point::min();
    const bool monitorCursor = cursor && hasCursorExtension(display);
    std::optional<unsigned long> cursorSerial;
    auto nextCursorCheck = Clock::time_point::min();
    std::condition_variable_any interruptible;
    std::mutex sleepLock;
    while (!stop.stop_requested()) {
        const auto now = Clock::now();
        if (monitorCursor && now >= nextCursorCheck) {
            nextCursorCheck = now + 33ms;
            pollCursor(display, cursorSerial, cursor);
        }
        if (now >= nextGeometryCheck) {
            nextGeometryCheck = now + 1s;
            const auto latest = captureTarget(display, target.info.id);
            if (!latest) {
                log("The requested display is no longer available.");
                return;
            }
            if (latest->info.width != target.info.width || latest->info.height != target.info.height) {
                shared.reset();
                nextKeepalive = now;
            }
            target = *latest;
        }

        if (damage.dirty() || now >= nextKeepalive) {
            if (trySharedImage && !shared) {
                shared = std::make_unique<SharedImage>(display, target.info.width, target.info.height);
                if (!shared->attached()) {
                    shared.reset();
                    trySharedImage = false;
                    log("Could not attach MIT-SHM. Using XGetImage.");
                }
            }
            XImage* image = shared ? shared->grab(target.x, target.y) : nullptr;
            Image fallback;
            if (!image) {
                const RequestErrorTrap trap(display);
                fallback.reset(XGetImage(display, DefaultRootWindow(display), target.x, target.y,
                    target.info.width, target.info.height, AllPlanes, ZPixmap));
                image = trap.succeeded() ? fallback.get() : nullptr;
            }
            if (image && !stop.stop_requested()) {
                callback(copyImage(*image, now, buffers));
                nextKeepalive = now + 1s;
            } else {
                // A resize can race our previous geometry query.
                nextGeometryCheck = now;
                nextKeepalive = now;
            }
        }
        std::unique_lock lock(sleepLock);
        interruptible.wait_until(lock, stop, now + interval, [] { return false; });
    }
}

class ScreenCapturer final : public IScreenCapturer {
public:
    ~ScreenCapturer() override { stop(); }
    bool supportsCursorOffload() const override {
        const auto display = openDisplay();
        return display && hasCursorExtension(display.get());
    }
    bool embedsCursor() const override { return false; }
    void setCursorCallback(CursorCallback callback) override { cursor_ = std::move(callback); }

    std::vector<DisplayInfo> displays() const override {
        auto display = openDisplay();
        std::vector<DisplayInfo> result;
        if (display) {
            for (auto& target : displayTargets(display.get())) {
                result.push_back(std::move(target.info));
            }
        }
        return result;
    }

    void start(std::uint32_t displayId, unsigned maxFps, FrameCallback callback) override {
        if (!callback || maxFps == 0 || maxFps > 1'000) {
            throw std::invalid_argument("Invalid X11 screen callback or frame rate");
        }
        stop();
        auto display = openDisplay();
        if (!display) {
            throw std::runtime_error("Could not open the X11 display");
        }
        auto target = captureTarget(display.get(), displayId);
        if (!target) {
            throw std::runtime_error("Requested X11 display does not exist");
        }

        worker_ = std::jthread([display = std::move(display), target = std::move(*target),
                                maxFps, callback = std::move(callback), cursor = cursor_](std::stop_token stop) {
            try {
                captureLoop(display.get(), target, maxFps, callback, cursor, stop);
            } catch (const std::exception& error) {
                log(error.what());
            } catch (...) {
                log("Unexpected failure while delivering a frame.");
            }
        });
    }

    void stop() override {
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

private:
    CursorCallback cursor_;
    std::jthread worker_;
};

} // namespace

std::unique_ptr<IScreenCapturer> createScreenCapturer() { return std::make_unique<ScreenCapturer>(); }

} // namespace lanremote::x11
