#include "platform/macos/event_tag.hpp"
#import <AppKit/AppKit.h>
#import <dispatch/dispatch.h>

#include "platform/factory.hpp"
#include "core/protocol.hpp"
#include "platform/macos/display_coordinates.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace lanremote::macos {

struct NativeDrop {
    std::mutex mutex;
    std::condition_variable_any ready;
    std::optional<DropDeliveryResult> result;
    CGPoint start{};
    CGPoint target{};
    CGPoint last{};
    bool pressed{};
    bool dragging{};
    std::int64_t eventTag{};
    std::vector<DraggedFileMeta> files;

    bool postMouse(CGEventType type, CGPoint point) {
        auto event = CGEventCreateMouseEvent(nullptr, type, point, kCGMouseButtonLeft);
        if (!event) return false;
        if (type == kCGEventLeftMouseDragged) {
            CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, std::llround(point.x - last.x));
            CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, std::llround(point.y - last.y));
        }
        CGEventSetIntegerValueField(event, kCGEventSourceUserData, eventTag);
        CGEventSetIntegerValueField(event, kCGMouseEventClickState, 1);
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
        last = point;
        return true;
    }

    void finish(DropDeliveryStatus status, std::string detail) {
        std::lock_guard lock(mutex);
        if (result) return;
        if (pressed) {
            if (dragging) {
                // Cancel native tracking before releasing a button over a possibly valid drop target.
                for (bool down : {true, false}) {
                    if (auto escape = CGEventCreateKeyboardEvent(nullptr, 53, down)) {
                        lanremote::macos::markMacInjectedEvent(escape);
                        CGEventPost(kCGHIDEventTap, escape);
                        CFRelease(escape);
                    }
                }
            }
            postMouse(kCGEventLeftMouseUp, last);
            pressed = false;
        }
        result = DropDeliveryResult{status, std::move(detail)};
        ready.notify_all();
    }
};

} // namespace lanremote::macos

using lanremote::DropDeliveryStatus;
using lanremote::macos::NativeDrop;

@interface LRDropView : NSView<NSDraggingSource> {
    std::shared_ptr<NativeDrop> active_;
    __weak NSDraggingSession* nativeSession_;
}
- (void)arm:(std::shared_ptr<NativeDrop>)drop;
- (void)disarm:(const std::shared_ptr<NativeDrop>&)drop;
@end

@implementation LRDropView

- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    static_cast<void>(event);
    return YES;
}

- (BOOL)shouldDelayWindowOrderingForEvent:(NSEvent*)event {
    static_cast<void>(event);
    return YES;
}

- (void)arm:(std::shared_ptr<NativeDrop>)drop {
    active_ = std::move(drop);
    nativeSession_ = nil;
}

- (void)disarm:(const std::shared_ptr<NativeDrop>&)drop {
    if (active_ == drop) {
        [self.window orderOut:nil];
        active_.reset();
        nativeSession_ = nil;
    }
}

- (void)mouseDown:(NSEvent*)event {
    const auto drop = active_;
    if (!drop || !event.CGEvent || CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUserData) != drop->eventTag) {
        return;
    }
    {
        std::lock_guard lock(drop->mutex);
        if (drop->result || !drop->pressed || drop->dragging) return;
    }
    @try {
        auto items = [[NSMutableArray<NSDraggingItem*> alloc] initWithCapacity:drop->files.size()];
        for (const auto& file : drop->files) {
            NSURL* url = [NSURL fileURLWithFileSystemRepresentation:file.path.c_str() isDirectory:NO relativeToURL:nil];
            if (!url) continue;
            NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
            NSImage* icon = [[NSWorkspace sharedWorkspace] iconForFile:url.path];
            const auto point = [self convertPoint:event.locationInWindow fromView:nil];
            [item setDraggingFrame:NSMakeRect(point.x - 12, point.y - 12, 24, 24) contents:icon];
            [items addObject:item];
        }
        if (items.count != drop->files.size()) {
            drop->finish(DropDeliveryStatus::Failed, "Could not create native file URLs");
            [self disarm:drop];
            return;
        }

        {
            std::lock_guard lock(drop->mutex);
            if (drop->result || !drop->pressed) return;
            drop->dragging = true;
        }
        nativeSession_ = [self beginDraggingSessionWithItems:items event:event source:self];
        [self.window orderOut:nil];
        if (!nativeSession_) {
            drop->finish(DropDeliveryStatus::Failed, "Could not begin AppKit dragging session");
            [self disarm:drop];
            return;
        }
        nativeSession_.animatesToStartingPositionsOnCancelOrFail = NO;
        for (int step = 1; step <= 3; ++step) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * step * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
                std::lock_guard lock(drop->mutex);
                if (drop->result || !drop->pressed) return;
                const auto fraction = step / 3.0;
                const auto point = CGPointMake(drop->start.x + (drop->target.x - drop->start.x) * fraction,
                                               drop->start.y + (drop->target.y - drop->start.y) * fraction);
                drop->postMouse(kCGEventLeftMouseDragged, point);
            });
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 160 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            std::lock_guard lock(drop->mutex);
            if (!drop->result && drop->pressed && drop->postMouse(kCGEventLeftMouseUp, drop->target)) {
                drop->pressed = false;
            }
        });
    } @catch (NSException* error) {
        const auto* detail = error.reason.UTF8String;
        drop->finish(DropDeliveryStatus::Failed, detail ? detail : "AppKit delivery failed");
        [self disarm:drop];
    }
}

- (NSDragOperation)draggingSession:(NSDraggingSession*)session
    sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    static_cast<void>(session);
    static_cast<void>(context);
    return NSDragOperationCopy;
}

- (void)draggingSession:(NSDraggingSession*)session endedAtPoint:(NSPoint)point operation:(NSDragOperation)operation {
    static_cast<void>(point);
    if (session != nativeSession_ || !active_) return;
    const auto drop = active_;
    drop->finish(operation == NSDragOperationNone ? DropDeliveryStatus::Failed : DropDeliveryStatus::Delivered,
                 operation == NSDragOperationNone ? "The target did not accept the file drop" : "");
    [self disarm:drop];
}

@end

@interface LRDropProxy : NSObject {
    NSPanel* panel_;
    LRDropView* view_;
}
- (void)start:(const std::shared_ptr<NativeDrop>&)drop;
- (void)cancel:(const std::shared_ptr<NativeDrop>&)drop;
@end

@implementation LRDropProxy

- (void)start:(const std::shared_ptr<NativeDrop>&)drop {
    @try {
        {
            std::lock_guard lock(drop->mutex);
            if (drop->result) return;
            if (!panel_) {
                panel_ = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 10, 10)
                    styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                    backing:NSBackingStoreBuffered defer:NO];
                panel_.level = NSScreenSaverWindowLevel;
                panel_.alphaValue = 0.01;
                panel_.opaque = NO;
                panel_.backgroundColor = NSColor.blackColor;
                panel_.hasShadow = NO;
                panel_.ignoresMouseEvents = NO;
                panel_.hidesOnDeactivate = NO;
                panel_.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                            NSWindowCollectionBehaviorFullScreenAuxiliary |
                                            NSWindowCollectionBehaviorStationary;
                view_ = [[LRDropView alloc] initWithFrame:NSMakeRect(0, 0, 10, 10)];
                panel_.contentView = view_;
            }
            const auto cocoaY = CGRectGetMaxY(CGDisplayBounds(CGMainDisplayID())) - drop->start.y;
            [panel_ setFrameOrigin:NSMakePoint(drop->start.x - 5, cocoaY - 5)];
            [view_ arm:drop];
            [panel_ orderFrontRegardless];
        }
        const auto pending = drop;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            {
                std::lock_guard lock(pending->mutex);
                if (pending->result) return;
                if (self->panel_.visible && !CGEventSourceButtonState(kCGEventSourceStateHIDSystemState,
                                                                      kCGMouseButtonLeft) &&
                    pending->postMouse(kCGEventLeftMouseDown, pending->start)) {
                    pending->pressed = true;
                    return;
                }
            }
            pending->finish(DropDeliveryStatus::Failed, "Could not press the native drag proxy");
            [self cancel:pending];
        });
    } @catch (NSException* error) {
        const auto* detail = error.reason.UTF8String;
        drop->finish(DropDeliveryStatus::Failed, detail ? detail : "AppKit proxy failed");
        [self cancel:drop];
    }
}

- (void)cancel:(const std::shared_ptr<NativeDrop>&)drop {
    [view_ disarm:drop];
}

@end

namespace lanremote::macos {
namespace {

using namespace std::chrono_literals;

template<class Read>
auto readOnMain(Read read, std::chrono::milliseconds timeout) -> decltype(read()) {
    if (NSThread.isMainThread) return read();
    using Result = decltype(read());
    const auto task = std::make_shared<std::packaged_task<Result()>>(std::move(read));
    auto future = task->get_future();
    dispatch_async(dispatch_get_main_queue(), ^{ (*task)(); });
    if (future.wait_for(timeout) == std::future_status::ready) return future.get();
    return {};
}

struct DragPasteboardSnapshot {
    NSInteger change{-1};
    std::vector<DraggedFileMeta> files;
};

DragPasteboardSnapshot readDragPasteboard(NSInteger baseline) {
    @try {
        NSPasteboard* pasteboard = [NSPasteboard pasteboardWithName:NSPasteboardNameDrag];
        if (!pasteboard) return {};
        DragPasteboardSnapshot snapshot{pasteboard.changeCount, {}};
        if (baseline < 0 || snapshot.change == baseline) return snapshot;
        NSArray<NSURL*>* urls = [pasteboard readObjectsForClasses:@[NSURL.class]
            options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
        for (NSURL* url in urls) {
            if (snapshot.files.size() == dragFileLimit) break;
            const auto* name = url.fileSystemRepresentation;
            if (!url.isFileURL || !name || (url.host.length && ![url.host isEqualToString:@"localhost"])) continue;
            const std::filesystem::path path(name);
            std::error_code error;
            if (!path.is_absolute() || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) continue;
            const auto size = std::filesystem::file_size(path, error);
            if (!error) snapshot.files.push_back({path, path.filename().string(), size});
        }
        if (pasteboard.changeCount != snapshot.change) snapshot.files.clear();
        return snapshot;
    } @catch (NSException*) {
        return {};
    }
}

class CocoaBackend final : public IDragDropBackend {
public:
    CocoaBackend() : proxy_([[LRDropProxy alloc] init]) {}

    std::string_view backendName() const noexcept override { return "macos"; }
    bool supportsOutboundDelivery() const noexcept override { return true; }
    bool supportsReverseCapture() const noexcept override { return true; }
    bool supportsTargetHint() const noexcept override { return true; }

    std::optional<DragTargetHint> probeDropTarget(std::uint32_t display, double x, double y) override {
        const auto point = displayPoint(display, x, y);
        if (!point) return {};
        const auto screen = CGDisplayBounds(display);
        @autoreleasepool {
            NSArray<NSDictionary*>* windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
                kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
            for (NSDictionary* window in windows) {
                const auto alpha = [window[(__bridge NSString*)kCGWindowAlpha] doubleValue];
                const bool ownWindow = [window[(__bridge NSString*)kCGWindowOwnerPID] intValue] ==
                                       NSProcessInfo.processInfo.processIdentifier;
                if ([window[(__bridge NSString*)kCGWindowLayer] intValue] != 0 || alpha <= 0 ||
                    (ownWindow && alpha <= 0.05)) {
                    continue;
                }
                CGRect frame{};
                auto* dictionary = (__bridge CFDictionaryRef)window[(__bridge NSString*)kCGWindowBounds];
                if (!dictionary || !CGRectMakeWithDictionaryRepresentation(dictionary, &frame) ||
                    !CGRectContainsPoint(frame, *point)) continue;
                const auto clipped = CGRectIntersection(frame, screen);
                if (CGRectIsEmpty(clipped)) continue;
                NSString* owner = window[(__bridge NSString*)kCGWindowOwnerName];
                NSString* name = window[(__bridge NSString*)kCGWindowName];
                NSString* title = owner.length && name.length
                    ? [NSString stringWithFormat:@"%@ · %@", owner, name] : (owner.length ? owner : name);
                const auto* utf8 = title.UTF8String;
                return DragTargetHint{{}, display, true, (clipped.origin.x - screen.origin.x) / screen.size.width,
                                      (clipped.origin.y - screen.origin.y) / screen.size.height,
                                      clipped.size.width / screen.size.width, clipped.size.height / screen.size.height,
                                      true, utf8 ? truncateDragTargetTitle(utf8) : std::string{}};
            }
        }
        return DragTargetHint{{}, display, false, x, y, 0, 0, false, {}};
    }

    void recordDragStart() override {
        // A delayed read from an earlier press must not replace this press's baseline.
        const auto change = std::make_shared<std::atomic<NSInteger>>(-1);
        pressChange_ = change;
        dispatch_async(dispatch_get_main_queue(), ^{
            change->store(readDragPasteboard(-1).change);
        });
    }

    std::vector<DraggedFileMeta> captureActiveDrag(std::uint32_t display, double x, double y) override {
        const auto point = displayPoint(display, x, y);
        const auto baseline = pressChange_->exchange(-1);
        if (!point || baseline < 0 || !CGPreflightPostEventAccess() ||
            !CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) return {};
        auto snapshot = readOnMain([baseline] { return readDragPasteboard(baseline); }, 125ms);
        if (snapshot.files.empty() ||
            !CGEventSourceButtonState(kCGEventSourceStateCombinedSessionState, kCGMouseButtonLeft)) return {};

        constexpr CGKeyCode escapeKey = 0x35; // kVK_Escape
        const auto down = CGEventCreateKeyboardEvent(nullptr, escapeKey, true);
        const auto up = CGEventCreateKeyboardEvent(nullptr, escapeKey, false);
        const auto release = CGEventCreateMouseEvent(nullptr, kCGEventLeftMouseUp, *point, kCGMouseButtonLeft);
        const bool complete = down && up && release;
        for (auto event : {down, up, release}) {
            if (!event) continue;
            if (complete) {
                markMacInjectedEvent(event);
                CGEventPost(kCGHIDEventTap, event);
            }
            CFRelease(event);
        }
        return complete ? std::move(snapshot.files) : std::vector<DraggedFileMeta>{};
    }

    DropDeliveryResult deliverDrop(std::uint32_t display, double x, double y,
                                   const std::vector<DraggedFileMeta>& files, std::stop_token stop) override {
        const auto target = displayPoint(display, x, y);
        if (!target || files.empty() || !CGPreflightPostEventAccess()) {
            return {DropDeliveryStatus::Unsupported, "Drop display, files or Accessibility permission unavailable"};
        }
        if (NSThread.isMainThread || stop.stop_requested()) {
            return {DropDeliveryStatus::Failed, "Native drop requires an active worker"};
        }
        const auto bounds = CGDisplayBounds(display);
        auto drop = std::make_shared<NativeDrop>();
        drop->files = files;
        drop->target = *target;
        const auto offset = [](double point, double min, double extent) {
            if (extent <= 12) return min + extent / 2;
            const auto direction = point + 38 < min + extent ? 1 : -1;
            return std::clamp(point + direction * 36, min + 6, min + extent - 6);
        };
        drop->start = CGPointMake(offset(target->x, bounds.origin.x, bounds.size.width),
                                  offset(target->y, bounds.origin.y, bounds.size.height));
        static std::atomic<std::uint16_t> nextTag{};
        drop->eventTag = macDragEventUserData(++nextTag);
        const auto proxy = proxy_;
        const std::stop_callback cancel(stop, [proxy, drop] {
            drop->finish(DropDeliveryStatus::Failed, "AppKit drag cancelled");
            dispatch_async(dispatch_get_main_queue(), ^{ [proxy cancel:drop]; });
        });
        dispatch_async(dispatch_get_main_queue(), ^{ [proxy start:drop]; });

        std::unique_lock lock(drop->mutex);
        if (!drop->ready.wait_for(lock, 5s, [&] { return drop->result.has_value(); })) {
            lock.unlock();
            drop->finish(DropDeliveryStatus::Failed, "AppKit drag timed out");
            dispatch_async(dispatch_get_main_queue(), ^{ [proxy cancel:drop]; });
            lock.lock();
        }
        return *drop->result;
    }

private:
    LRDropProxy* proxy_;
    std::shared_ptr<std::atomic<NSInteger>> pressChange_{std::make_shared<std::atomic<NSInteger>>(-1)};
};

} // namespace

std::unique_ptr<IDragDropBackend> createDragDropBackend() { return std::make_unique<CocoaBackend>(); }

} // namespace lanremote::macos
