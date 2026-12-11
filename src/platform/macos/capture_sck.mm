#include "core/stream_resolution.hpp"
#include "core/cursor_shape.hpp"
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

#include "platform/factory.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include "platform/macos/pixel_buffer.hpp"
#include <cstdlib>
#include <memory>
#include <string_view>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {

using lanremote::CursorShape;
using lanremote::IScreenCapturer;
using lanremote::cursorBitmapVisible;
using lanremote::cursorShapeId;
using lanremote::maxCursorDimension;
using lanremote::unpremultiplyCursor;

constexpr auto enumerationTimeout = 3;
constexpr auto startTimeout = 4;
constexpr auto stopTimeout = 1;
char captureQueueKey;

NSCursor* currentCursor() {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    return NSCursor.currentSystemCursor;
#pragma clang diagnostic pop
}

CGFloat cursorScale() {
    const auto pointer = NSEvent.mouseLocation;
    for (NSScreen* screen in NSScreen.screens) {
        if (NSPointInRect(pointer, screen.frame)) return screen.backingScaleFactor;
    }
    return 1;
}

CursorShape readCursor(NSCursor* cursor, NSImage* image, NSSize logicalSize, CGFloat scale) {
    if (!cursor) {
        CursorShape hidden;
        hidden.visible = false;
        return hidden;
    }
    if (logicalSize.width <= 0 || logicalSize.height <= 0) return {};
    const auto width = static_cast<std::size_t>(std::round(logicalSize.width * scale));
    const auto height = static_cast<std::size_t>(std::round(logicalSize.height * scale));
    if (!width || !height || width > maxCursorDimension || height > maxCursorDimension) {
        return {};
    }
    CGImageRef pixels = nullptr;
    for (NSImageRep* representation in image.representations) {
        if ([representation isKindOfClass:NSBitmapImageRep.class]) {
            CGImageRef candidate = ((NSBitmapImageRep*)representation).CGImage;
            if (candidate && (!pixels || CGImageGetWidth(candidate) > CGImageGetWidth(pixels))) {
                pixels = candidate;
            }
        }
    }
    if (!pixels) {
        pixels = [image CGImageForProposedRect:nullptr context:nil hints:nil];
    }
    CursorShape shape;
    shape.width = static_cast<int>(width);
    shape.height = static_cast<int>(height);
    shape.scale_factor = static_cast<float>(width / logicalSize.width);
    shape.hotspot_x = std::clamp<int>(std::lround(cursor.hotSpot.x * shape.scale_factor), 0, shape.width - 1);
    shape.hotspot_y = std::clamp<int>(std::lround(cursor.hotSpot.y * shape.scale_factor), 0, shape.height - 1);
    shape.rgba.resize(width * height * 4);
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(shape.rgba.data(), width, height, 8, width * 4, color,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(color);
    if (!context) {
        return {};
    }
    if (pixels) {
        CGContextDrawImage(context, CGRectMake(0, 0, width, height), pixels);
    } else {
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:context flipped:NO];
        [image drawInRect:NSMakeRect(0, 0, width, height)];
        [NSGraphicsContext restoreGraphicsState];
    }
    CGContextRelease(context);
    if (!cursorBitmapVisible(shape.rgba)) {
        CursorShape hidden;
        hidden.visible = false;
        return hidden;
    }
    unpremultiplyCursor(shape.rgba);
    return shape;
}

class CursorMonitor : public std::enable_shared_from_this<CursorMonitor> {
public:
    void set(IScreenCapturer::CursorCallback callback) {
        std::lock_guard lock(mutex_);
        callback_ = std::move(callback);
        ++generation_;
        if (callback_) {
            schedule(generation_, 0);
        }
    }

private:
    void schedule(unsigned generation, std::int64_t delay) {
        const auto weak = weak_from_this();
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), dispatch_get_main_queue(), ^{
            if (const auto monitor = weak.lock()) {
                monitor->poll(generation);
            }
        });
    }

    void poll(unsigned generation) {
        IScreenCapturer::CursorCallback callback;
        {
            std::lock_guard lock(mutex_);
            if (generation != generation_) {
                return;
            }
            callback = callback_;
        }
        @autoreleasepool {
            try {
                [NSApplication sharedApplication];
                auto cursor = currentCursor();
                auto image = cursor.image;
                const auto size = image.size;
                const auto hotspot = cursor.hotSpot;
                const auto scale = cursorScale();
                const auto now = std::chrono::steady_clock::now();
                if (generation == sampledGeneration_ && cursor == cursor_ && image == image_ &&
                    NSEqualSizes(size, size_) && NSEqualPoints(hotspot, hotspot_) && scale == scale_ &&
                    now - sampledAt_ < std::chrono::seconds(1)) {
                    schedule(generation, 33 * NSEC_PER_MSEC);
                    return;
                }
                if (generation != sampledGeneration_) last.reset();
                auto shape = readCursor(cursor, image, size, scale);
                sampledGeneration_ = generation;
                cursor_ = cursor;
                image_ = image;
                size_ = size;
                hotspot_ = hotspot;
                scale_ = scale;
                sampledAt_ = now;
                if (!last || shape.visible != last->visible || shape.width != last->width ||
                    shape.height != last->height || shape.hotspot_x != last->hotspot_x ||
                    shape.hotspot_y != last->hotspot_y || shape.scale_factor != last->scale_factor ||
                    shape.rgba != last->rgba) {
                    shape.shape_id = cursorShapeId(shape);
                    callback(shape);
                    last = std::move(shape);
                }
            } catch (const std::exception& error) {
                NSLog(@"LanRemote cursor capture: %s", error.what());
            }
        }
        schedule(generation, 33 * NSEC_PER_MSEC);
    }

    std::mutex mutex_;
    unsigned generation_{};
    // Sampled only on the main queue.
    unsigned sampledGeneration_{};
    NSCursor* cursor_{};
    NSImage* image_{};
    NSSize size_{};
    NSPoint hotspot_{};
    CGFloat scale_{};
    std::chrono::steady_clock::time_point sampledAt_{};
    std::optional<CursorShape> last;
    IScreenCapturer::CursorCallback callback_;
};

std::string errorText(NSError* error, const char* fallback) {
    const char* text = error.localizedDescription.UTF8String;
    return text ? text : fallback;
}

dispatch_time_t deadline(int seconds) {
    return dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(seconds) * NSEC_PER_SEC);
}

class PixelBufferLock {
public:
    explicit PixelBufferLock(CVPixelBufferRef buffer)
        : buffer_(buffer), locked_(CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) ==
                                    kCVReturnSuccess) {}

    ~PixelBufferLock() {
        if (locked_) {
            CVPixelBufferUnlockBaseAddress(buffer_, kCVPixelBufferLock_ReadOnly);
        }
    }

    PixelBufferLock(const PixelBufferLock&) = delete;
    PixelBufferLock& operator=(const PixelBufferLock&) = delete;

    bool locked() const noexcept { return locked_; }

private:
    CVPixelBufferRef buffer_;
    bool locked_;
};

std::int64_t presentationTime(CMSampleBufferRef sample) {
    const auto time = CMSampleBufferGetPresentationTimeStamp(sample);
    if (CMTIME_IS_NUMERIC(time)) {
        return CMTimeConvertScale(time, 1'000'000, kCMTimeRoundingMethod_Default).value;
    }
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

lanremote::ColorMatrix colorMatrix(CVPixelBufferRef buffer, std::size_t height) {
    const auto fallback = height >= 720 ? lanremote::ColorMatrix::Bt709 : lanremote::ColorMatrix::Bt601;
    if (@available(macOS 12.0, *)) {
        if (const auto attachment = CVBufferCopyAttachment(buffer, kCVImageBufferYCbCrMatrixKey, nullptr)) {
            auto matrix = fallback;
            if (CFEqual(attachment, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
                matrix = lanremote::ColorMatrix::Bt709;
            } else if (CFEqual(attachment, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
                matrix = lanremote::ColorMatrix::Bt601;
            }
            CFRelease(attachment);
            return matrix;
        }
    }
    return fallback;
}

bool copyPlane(CVPixelBufferRef buffer, std::size_t plane, std::size_t bytesPerRow,
               std::size_t rows, std::uint8_t* destination) {
    const auto* source = static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(buffer, plane));
    const auto stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
    if (!source || stride < bytesPerRow || CVPixelBufferGetHeightOfPlane(buffer, plane) < rows) {
        return false;
    }
    for (std::size_t y = 0; y < rows; ++y) {
        std::memcpy(destination + y * bytesPerRow, source + y * stride, bytesPerRow);
    }
    return true;
}

} // namespace

API_AVAILABLE(macos(12.3))
@interface LRScreenStreamOutput : NSObject <SCStreamOutput, SCStreamDelegate> {
@public
    lanremote::IScreenCapturer::FrameCallback callback;
    lanremote::FrameBufferPool buffers;
    std::atomic_bool enabled;
    std::shared_ptr<std::atomic_bool> native;
}
@end

@implementation LRScreenStreamOutput
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
    (void)stream;
    enabled.store(false);
    NSLog(@"LanRemote screen capture stopped: %@", error.localizedDescription);
}

- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample
        ofType:(SCStreamOutputType)type {
    (void)stream;
    if (!enabled.load() || type != SCStreamOutputTypeScreen ||
        !CMSampleBufferIsValid(sample) || !CMSampleBufferDataIsReady(sample)) {
        return;
    }

    NSArray* attachments = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSDictionary* metadata = attachments.firstObject;
    NSNumber* status = metadata[SCStreamFrameInfoStatus];
    if (status && status.integerValue != SCFrameStatusComplete) {
        return;
    }

    CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
    if (!buffer || CVPixelBufferGetPlaneCount(buffer) != 2 ||
        CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        return;
    }

    const auto width = CVPixelBufferGetWidth(buffer) & ~std::size_t{1};
    const auto height = CVPixelBufferGetHeight(buffer) & ~std::size_t{1};
    if (width == 0 || height == 0 || width > std::numeric_limits<int>::max() ||
        height > std::numeric_limits<int>::max() ||
        width > (std::numeric_limits<std::size_t>::max() / 2) / height ||
        CVPixelBufferGetWidthOfPlane(buffer, 0) < width ||
        CVPixelBufferGetWidthOfPlane(buffer, 1) < width / 2) {
        return;
    }

    try {
        if (native->load() && width == CVPixelBufferGetWidth(buffer) && height == CVPixelBufferGetHeight(buffer)) {
            callback({presentationTime(sample), static_cast<int>(width), static_cast<int>(height),
                      lanremote::PixelFormat::NV12, {}, colorMatrix(buffer, height), {},
                      lanremote::macos::retainPixelBuffer(buffer)});
            return;
        }
        const auto lumaSize = width * height;
        lanremote::RawVideoFrame frame{presentationTime(sample), static_cast<int>(width),
                                      static_cast<int>(height), lanremote::PixelFormat::NV12,
                                      buffers.acquire(lumaSize + lumaSize / 2),
                                      colorMatrix(buffer, height)};
        {
            const PixelBufferLock lock(buffer);
            if (!lock.locked() || !copyPlane(buffer, 0, width, height, frame.data.data()) ||
                !copyPlane(buffer, 1, width, height / 2, frame.data.data() + lumaSize)) {
                return;
            }
        }
        if (enabled.load()) {
            callback(std::move(frame));
        }
    } catch (...) {
        // A C++ exception must not escape into the screen-capture callback.
        NSLog(@"LanRemote could not deliver a captured frame");
    }
}
@end

namespace lanremote::macos {
namespace {

API_AVAILABLE(macos(12.3))
SCShareableContent* shareableContent() {
    auto signal = dispatch_semaphore_create(0);
    __block SCShareableContent* content = nil;
    __block NSError* error = nil;
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
        completionHandler:^(SCShareableContent* result, NSError* problem) {
        content = result;
        error = problem;
        dispatch_semaphore_signal(signal);
    }];
    if (dispatch_semaphore_wait(signal, deadline(enumerationTimeout)) != 0) {
        throw std::runtime_error("ScreenCaptureKit display enumeration timed out");
    }
    if (!content) {
        throw std::runtime_error(errorText(error, "ScreenCaptureKit display enumeration failed"));
    }
    return content;
}

API_AVAILABLE(macos(12.3))
DisplayInfo displayInfo(SCDisplay* screen) {
    const auto id = screen.displayID;
    auto width = CGDisplayPixelsWide(id);
    auto height = CGDisplayPixelsHigh(id);
    if (const auto mode = CGDisplayCopyDisplayMode(id)) {
        width = CGDisplayModeGetPixelWidth(mode);
        height = CGDisplayModeGetPixelHeight(mode);
        CGDisplayModeRelease(mode);
    }
    const auto scale = screen.width > 0
        ? static_cast<float>(width) / static_cast<float>(screen.width) : 1.0f;
    std::string name = CGDisplayIsBuiltin(id) ? "Built-in display" : "Display " + std::to_string(id);
    return {id, std::move(name), static_cast<int>(width), static_cast<int>(height),
            scale, static_cast<bool>(CGDisplayIsMain(id))};
}

class ScreenCapturer final : public IScreenCapturer {
public:
    ScreenCapturer() {
        const auto flag = std::getenv("LANREMOTE_DISABLE_MACOS_ZEROCOPY");
        native_->store(!flag || std::string_view(flag) != "1");
    }
    bool disableHardwareCapture() override {
        native_->store(false);
        return true;
    }
    ~ScreenCapturer() override { stop(); }
    bool supportsCursorOffload() const override { return true; }
    void setCursorCallback(CursorCallback callback) override { cursor_->set(std::move(callback)); }

    std::vector<DisplayInfo> displays() const override {
        @autoreleasepool {
            if (@available(macOS 12.3, *)) {
                if (!CGPreflightScreenCaptureAccess()) {
                    return {};
                }
                std::vector<DisplayInfo> result;
                for (SCDisplay* screen in shareableContent().displays) {
                    result.push_back(displayInfo(screen));
                }
                return result;
            }
            return {};
        }
    }

    void start(std::uint32_t displayId, unsigned maxFps, FrameCallback callback) override {
        start(displayId, maxFps, 0, 0, std::move(callback));
    }

    void start(std::uint32_t displayId, unsigned maxFps, int maxWidth, int maxHeight,
               FrameCallback callback) override {
        @autoreleasepool {
            if (@available(macOS 12.3, *)) {
                if (!CGPreflightScreenCaptureAccess()) {
                    throw std::runtime_error("Screen Recording permission is required");
                }
                if (!callback || maxFps == 0 || maxFps > std::numeric_limits<int>::max()) {
                    throw std::invalid_argument("Invalid ScreenCaptureKit callback or frame rate");
                }
                std::lock_guard lock(streamMutex_);
                stop();
                startCapture(displayId, maxFps, maxWidth, maxHeight, std::move(callback));
                return;
            }
            throw std::runtime_error("ScreenCaptureKit requires macOS 12.3 or later");
        }
    }

    void stop() override {
        std::lock_guard lock(streamMutex_);
        @autoreleasepool {
            if (@available(macOS 12.3, *)) {
                if (!stream_) {
                    return;
                }
                output_->enabled.store(false);
                auto signal = dispatch_semaphore_create(0);
                [stream_ stopCaptureWithCompletionHandler:^(NSError* error) {
                    if (error) {
                        NSLog(@"LanRemote could not stop ScreenCaptureKit cleanly: %@", error.localizedDescription);
                    }
                    dispatch_semaphore_signal(signal);
                }];
                const auto result = dispatch_semaphore_wait(signal, deadline(stopTimeout));
                if (result != 0) {
                    NSLog(@"LanRemote ScreenCaptureKit stop timed out");
                }
                [stream_ removeStreamOutput:output_ type:SCStreamOutputTypeScreen error:nullptr];
                if (!dispatch_get_specific(&captureQueueKey)) {
                    dispatch_sync(queue_, ^{});
                }
                stream_ = nil;
                output_ = nil;
                queue_ = nil;
            }
        }
    }

    void setExcludedWindowIds(std::vector<std::uint32_t> ids) override {
        if (dispatch_get_specific(&captureQueueKey)) {
            throw std::runtime_error("ScreenCaptureKit filter changes require a worker thread");
        }
        std::lock_guard lock(streamMutex_);
        if (ids.empty()) {
            // An ordered-out curtain can still be visible until WindowServer
            // commits the hide. Keep the current stream exclusion through that
            // transition, and clear the window IDs used by future streams.
            excludedWindowIds_.clear();
            return;
        }
        if (NSThread.isMainThread) throw std::runtime_error("ScreenCaptureKit filter changes require a worker thread");
        @autoreleasepool {
            if (@available(macOS 12.3, *)) {
                if (stream_) {
                    auto* stream = stream_;
                    const auto display = selectedDisplay_.displayID;
                    bool applied = false;
                    // Newly ordered NSWindows can take a frame to appear in SCShareableContent.
                    for (int attempt = 0; attempt < 8 && !applied; ++attempt) {
                        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds{40});
                        auto signal = dispatch_semaphore_create(0);
                        __block bool matched = false;
                        __block bool updated = false;
                        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO
                            completionHandler:^(SCShareableContent* content, NSError* error) {
                                if (!error) {
                                    for (SCDisplay* selected in content.displays) {
                                        if (selected.displayID != display) continue;
                                        auto* excluded = matchingWindows(content, ids);
                                        if (!excluded) break;
                                        matched = true;
                                        auto* filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:excluded];
                                        [stream updateContentFilter:filter completionHandler:^(NSError* updateError) {
                                            updated = updateError == nil;
                                            dispatch_semaphore_signal(signal);
                                        }];
                                        return;
                                    }
                                }
                                dispatch_semaphore_signal(signal);
                            }];
                        if (dispatch_semaphore_wait(signal, deadline(2)) != 0) break;
                        if (updated) {
                            applied = true;
                        } else if (matched) {
                            break;
                        }
                    }
                    if (!applied) {
                        throw std::runtime_error("ScreenCaptureKit could not confirm the privacy filter");
                    }
                }
                excludedWindowIds_ = std::move(ids);
            }
        }
    }

private:
    API_AVAILABLE(macos(12.3))
    static NSArray<SCWindow*>* matchingWindows(SCShareableContent* content, const std::vector<std::uint32_t>& ids) {
        auto* windows = [NSMutableArray<SCWindow*> array];
        for (SCWindow* window in content.windows) {
            if (std::ranges::find(ids, window.windowID) != ids.end()) [windows addObject:window];
        }
        return windows.count == ids.size() ? windows : nil;
    }

    API_AVAILABLE(macos(12.3))
    void startCapture(std::uint32_t displayId, unsigned maxFps, int maxWidth, int maxHeight, FrameCallback callback) {
        SCDisplay* selected = nil;
        SCShareableContent* content = shareableContent();
        for (SCDisplay* screen in content.displays) {
            if (screen.displayID == displayId) {
                selected = screen;
                break;
            }
        }
        if (!selected) {
            throw std::runtime_error("Requested display is unavailable");
        }
        const auto info = displayInfo(selected);
        if (info.width < 2 || info.height < 2) {
            throw std::runtime_error("Requested display has invalid dimensions");
        }

        auto* configuration = [[SCStreamConfiguration alloc] init];
        const auto [width, height] = lanremote::computeStreamResolution(info.width, info.height, maxWidth, maxHeight);
        configuration.width = static_cast<std::size_t>(width);
        configuration.height = static_cast<std::size_t>(height);
        configuration.minimumFrameInterval = CMTimeMake(1, static_cast<int>(maxFps));
        configuration.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        configuration.colorMatrix = configuration.height >= 720
            ? kCVImageBufferYCbCrMatrix_ITU_R_709_2 : kCVImageBufferYCbCrMatrix_ITU_R_601_4;
        configuration.queueDepth = native_->load() ? 6 : 3;
        configuration.showsCursor = NO;

        auto* excluded = matchingWindows(content, excludedWindowIds_);
        if (!excluded) throw std::runtime_error("ScreenCaptureKit lost the privacy window exclusion");
        auto* filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:excluded];
        auto* output = [[LRScreenStreamOutput alloc] init];
        output->callback = std::move(callback);
        output->native = native_;
        output->enabled.store(true);
        auto queue = dispatch_queue_create("lanremote.screen-capture", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(queue, &captureQueueKey, &captureQueueKey, nullptr);
        auto* stream = [[SCStream alloc] initWithFilter:filter configuration:configuration delegate:output];
        NSError* attachmentError = nil;
        if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:queue
                              error:&attachmentError]) {
            throw std::runtime_error(errorText(attachmentError, "Could not add ScreenCaptureKit stream output"));
        }
        queue_ = queue;
        output_ = output;
        selectedDisplay_ = selected;
        stream_ = stream;

        auto signal = dispatch_semaphore_create(0);
        __block NSError* startError = nil;
        [stream startCaptureWithCompletionHandler:^(NSError* error) {
            startError = error;
            dispatch_semaphore_signal(signal);
        }];
        if (dispatch_semaphore_wait(signal, deadline(startTimeout)) != 0) {
            stop();
            throw std::runtime_error("ScreenCaptureKit start timed out");
        }
        if (startError) {
            std::string message = errorText(startError, "ScreenCaptureKit start failed");
            stop();
            throw std::runtime_error(message);
        }
    }

    std::recursive_mutex streamMutex_;
    std::vector<std::uint32_t> excludedWindowIds_;
    SCDisplay* selectedDisplay_{};
    SCStream* stream_{};
    std::shared_ptr<std::atomic_bool> native_ = std::make_shared<std::atomic_bool>();
    std::shared_ptr<CursorMonitor> cursor_ = std::make_shared<CursorMonitor>();
    LRScreenStreamOutput* output_{};
    dispatch_queue_t queue_{};
};

} // namespace

std::unique_ptr<IScreenCapturer> createScreenCapturer() { return std::make_unique<ScreenCapturer>(); }

} // namespace lanremote::macos
