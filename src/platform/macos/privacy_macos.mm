#include "core/privacy_watchdog.hpp"
#include "platform/factory.hpp"
#include "platform/macos/event_tag.hpp"
#include "platform/macos/privacy_audio.hpp"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreAudio/CoreAudio.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <thread>
#include <utility>

@interface LRPrivacyCurtainWindow : NSWindow
@end

@implementation LRPrivacyCurtainWindow
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

namespace lanremote::macos {
namespace {

using Json = nlohmann::json;
using Windows = NSDictionary<NSNumber*, LRPrivacyCurtainWindow*>;
using namespace std::chrono_literals;

constexpr AudioObjectPropertyAddress defaultOutput{
    kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
};

bool performOnMain(dispatch_block_t work) {
    if (NSThread.isMainThread) {
        work();
        return true;
    }
    auto phase = std::make_shared<std::atomic_int>(0);
    auto done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_main_queue(), ^{
        int pending = 0;
        if (phase->compare_exchange_strong(pending, 1)) work();
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC)) == 0) return true;
    int pending = 0;
    if (phase->compare_exchange_strong(pending, 2)) return false;
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return true;
}

void hideWindows(Windows* windows) {
    if (!windows.count) return;
    dispatch_block_t close = ^{
        for (NSWindow* window in windows.objectEnumerator) [window orderOut:nil];
    };
    if (NSThread.isMainThread) close();
    else dispatch_async(dispatch_get_main_queue(), close);
}

class PrivacyEventTap {
public:
    ~PrivacyEventTap() { stop(); }

    bool start(bool lockInput, bool activeTapOption, std::function<void()> escape) {
        lockInput_ = lockInput;
        activeTapOption_ = activeTapOption;
        escape_ = std::move(escape);
        triggered_ = false;
        presses_ = 0;
        started_ = false;
        thread_ = std::thread([this] { run(); });
        std::unique_lock guard(mutex_);
        ready_.wait(guard, [this] { return started_; });
        return tap_ != nullptr;
    }

    void stop() {
        {
            std::lock_guard guard(mutex_);
            if (loop_) {
                CFRunLoopPerformBlock(loop_, kCFRunLoopDefaultMode, ^{ CFRunLoopStop(CFRunLoopGetCurrent()); });
                CFRunLoopWakeUp(loop_);
            }
        }
        if (thread_.joinable()) thread_.join();
    }

private:
    void run() {
        const auto mask = CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp) |
            CGEventMaskBit(kCGEventFlagsChanged) | CGEventMaskBit(kCGEventMouseMoved) |
            CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp) |
            CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp) |
            CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp) |
            CGEventMaskBit(kCGEventLeftMouseDragged) | CGEventMaskBit(kCGEventRightMouseDragged) |
            CGEventMaskBit(kCGEventOtherMouseDragged) | CGEventMaskBit(kCGEventScrollWheel);
        auto tap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap,
                                    activeTapOption_ ? kCGEventTapOptionDefault : kCGEventTapOptionListenOnly,
                                    mask, &filter, this);
        auto source = tap ? CFMachPortCreateRunLoopSource(nullptr, tap, 0) : nullptr;
        auto loop = CFRunLoopGetCurrent();
        if (source) CFRunLoopAddSource(loop, source, kCFRunLoopDefaultMode);
        {
            std::lock_guard guard(mutex_);
            tap_ = source ? tap : nullptr;
            loop_ = source ? loop : nullptr;
            started_ = true;
        }
        ready_.notify_one();
        if (source) {
            CGEventTapEnable(tap, true);
            CFRunLoopRun();
            CFRunLoopRemoveSource(loop, source, kCFRunLoopDefaultMode);
            CFRelease(source);
        }
        {
            std::lock_guard guard(mutex_);
            tap_ = nullptr;
            loop_ = nullptr;
        }
        if (tap) CFRelease(tap);
    }

    static CGEventRef filter(CGEventTapProxy, CGEventType type, CGEventRef event, void* context) {
        auto& self = *static_cast<PrivacyEventTap*>(context);
        if (type == kCGEventTapDisabledByTimeout) {
            CGEventTapEnable(self.tap_, true);
            return event;
        }
        if (type == kCGEventTapDisabledByUserInput) {
            self.triggerEscape();
            return event;
        }
        if (isMacInjectedEvent(event)) return event;
        if (type == kCGEventKeyDown && !CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat)) {
            if (CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode) == 53) {
                const auto now = std::chrono::steady_clock::now();
                const auto mods = kCGEventFlagMaskControl | kCGEventFlagMaskAlternate | kCGEventFlagMaskCommand;
                if (self.presses_ == 0 || now - self.firstPress_ > 2s) {
                    self.presses_ = 0;
                    self.firstPress_ = now;
                }
                if (++self.presses_ >= 5 || (CGEventGetFlags(event) & mods) == mods) self.triggerEscape();
            } else {
                self.presses_ = 0;
            }
        }
        return self.lockInput_ ? nullptr : event;
    }

    void triggerEscape() {
        if (triggered_) return;
        triggered_ = true;
        const auto callback = escape_;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ callback(); });
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::thread thread_;
    CFMachPortRef tap_{};
    CFRunLoopRef loop_{};
    bool started_{};
    bool lockInput_{};
    bool activeTapOption_{};
    bool triggered_{};
    unsigned presses_{};
    std::chrono::steady_clock::time_point firstPress_{};
    std::function<void()> escape_;
};

class CurtainState : public std::enable_shared_from_this<CurtainState> {
public:
    explicit CurtainState(IScreenCapturer& capture) : capture_(capture) {}

    PrivacyApplyResult enable(const PrivacyEnableOptions& options, IPrivacyCurtain::EscapeCallback escape) {
        std::lock_guard lock(mutex_);
        disableLocked();
        const auto generation = ++generation_;
        auto weak = weak_from_this();
        auto escaped = [weak, generation] {
            if (auto self = weak.lock()) self->escape(generation);
        };
        auto fail = [this](const char* message) {
            disableLocked();
            PrivacyApplyResult result;
            result.reason = "error";
            result.message = message;
            return result;
        };
        options_ = options;
        escapeCallback_ = std::move(escape);
        try {
            bool locked = false;
            bool tapStarted = false;
            if (options.lock_local_input) {
                locked = tap_.start(true, true, escaped);
                tapStarted = locked;
                if (!tapStarted) {
                    tap_.stop();
                    tapStarted = tap_.start(false, false, escaped);
                }
            } else {
                // Accessibility grants kCGEventTapOptionDefault without requiring Input Monitoring;
                // keeping lockInput=false passes all events through untouched while still watching Escape.
                tapStarted = tap_.start(false, true, escaped);
                if (!tapStarted) {
                    tap_.stop();
                    tapStarted = tap_.start(false, false, escaped);
                }
            }
            if (!tapStarted) {
                return fail("macOS Accessibility or Input Monitoring permission is required for the local escape shortcut");
            }
            if (!refreshWindows()) return fail("macOS could not cover the selected displays");
            if (options.mute_audio) {
                audioListener_ = ^(UInt32, const AudioObjectPropertyAddress*) {
                    if (auto self = weak.lock()) self->updateAudio(generation);
                };
                observesAudio_ = AudioObjectAddPropertyListenerBlock(
                    kAudioObjectSystemObject, &defaultOutput, queue_, audioListener_) == noErr;
            }
            const bool muted = observesAudio_ && applyDefaultAudio();
            screenObserver_ = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
                object:nil queue:nil usingBlock:^(NSNotification*) {
                    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                        if (auto self = weak.lock()) self->updateDisplays(generation);
                    });
                }];
            active_.store(true);
            return {true, true, locked, muted, "macos-sck-curtain", "user_toggle",
                    options.mute_audio && !muted ? "Default output could not be muted" : ""};
        } catch (...) {
            return fail("macOS could not confirm the screen capture exclusion or audio recovery");
        }
    }

    void disable() noexcept {
        std::lock_guard lock(mutex_);
        disableLocked();
    }

    bool active() const noexcept { return active_.load(); }

private:
    bool refreshWindows() {
        __block Windows* next = nil;
        __block std::vector<std::uint32_t> ids;
        const auto options = options_;
        auto* old = windows_;
        if (!performOnMain(^{
            auto* result = [NSMutableDictionary<NSNumber*, LRPrivacyCurtainWindow*> dictionary];
            for (NSScreen* screen in NSScreen.screens) {
                NSNumber* display = screen.deviceDescription[@"NSScreenNumber"];
                if (!display || (!options.all_displays && display.unsignedIntValue != options.active_display_id)) continue;
                auto* window = old[display];
                if (window) {
                    [window setFrame:screen.frame display:YES];
                } else {
                    window = [[LRPrivacyCurtainWindow alloc] initWithContentRect:screen.frame
                        styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO screen:nil];
                    window.releasedWhenClosed = NO;
                    window.backgroundColor = NSColor.blackColor;
                    window.opaque = YES;
                    window.hasShadow = NO;
                    window.ignoresMouseEvents = YES;
                    window.level = CGShieldingWindowLevel();
                    // Keep the default read-only sharingType so ScreenCaptureKit always enumerates
                    // this window by ID and confirms SCContentFilter exclusion before alpha becomes 1.0.
                    window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                        NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorFullScreenAuxiliary |
                        NSWindowCollectionBehaviorIgnoresCycle;
                    window.alphaValue = 0.005;
                    [window orderFrontRegardless];
                    [window displayIfNeeded];
                }
                result[display] = window;
                ids.push_back(static_cast<std::uint32_t>(window.windowNumber));
            }
            for (NSNumber* display in old) {
                if (!result[display]) [old[display] orderOut:nil];
            }
            next = result;
        }) || !next.count) return false;
        windows_ = next;
        capture_.setExcludedWindowIds(std::move(ids));
        return performOnMain(^{
            for (NSWindow* window in next.objectEnumerator) window.alphaValue = 1.0;
        });
    }

    bool applyDefaultAudio() {
        const auto replacement = snapshotAudio();
        if (replacement.is_null()) return false;
        if (!watchdog_.arm({{"platform", "macos"}, {"audio", Json::array({replacement})}})) return false;
        audio_ = replacement;
        if (muteSnapshotAudio(audio_)) return true;
        restoreAudio();
        return false;
    }

    void restoreAudio() noexcept {
        if (audio_.is_null()) return;
        bool restored = false;
        try { restored = restoreSnapshotAudio(audio_); } catch (...) {}
        if (restored) watchdog_.disarm();
        else watchdog_.recover();
        audio_ = nullptr;
    }

    void updateAudio(unsigned generation) {
        IPrivacyCurtain::EscapeCallback callback;
        {
            std::lock_guard lock(mutex_);
            if (generation != generation_ || !active()) return;
            try {
                auto current = snapshotAudio();
                if (!audio_.is_null() && !current.is_null() && current["device_uid"] == audio_["device_uid"]) return;
                restoreAudio();
                if (applyDefaultAudio()) return;
            } catch (...) {
            }
            callback = escapeCallback_;
            disableLocked();
        }
        if (callback) callback("audio_output_unavailable");
    }

    void updateDisplays(unsigned generation) {
        IPrivacyCurtain::EscapeCallback callback;
        {
            std::lock_guard lock(mutex_);
            if (generation != generation_ || !active()) return;
            try { if (refreshWindows()) return; } catch (...) {}
            callback = escapeCallback_;
            disableLocked();
        }
        if (callback) callback("display_unavailable");
    }

    void escape(unsigned generation) {
        IPrivacyCurtain::EscapeCallback callback;
        {
            std::lock_guard lock(mutex_);
            if (generation != generation_ || !active()) return;
            callback = escapeCallback_;
            if (!callback) disableLocked();
        }
        if (callback) callback("local_hotkey");
    }

    void disableLocked() noexcept {
        ++generation_;
        active_.store(false);
        auto* windows = std::exchange(windows_, nil);
        hideWindows(windows);
        if (screenObserver_) [NSNotificationCenter.defaultCenter removeObserver:std::exchange(screenObserver_, nil)];
        if (observesAudio_) {
            AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &defaultOutput, queue_, audioListener_);
            observesAudio_ = false;
            audioListener_ = nil;
        }
        tap_.stop();
        restoreAudio();
        // Every window was already ordered out or scheduled to order out. Clearing the filter
        // from the main thread would block the UI, and stale IDs must be discarded on capture restart.
        if (windows.count) {
            try { capture_.setExcludedWindowIds({}); } catch (...) {}
        }
        escapeCallback_ = {};
    }

    IScreenCapturer& capture_;
    std::mutex mutex_;
    std::atomic_bool active_{};
    unsigned generation_{};
    bool observesAudio_{};
    AudioObjectPropertyListenerBlock audioListener_{};
    dispatch_queue_t queue_{dispatch_queue_create("lanremote.privacy.audio", DISPATCH_QUEUE_SERIAL)};
    id screenObserver_{};
    Windows* windows_{};
    PrivacyEnableOptions options_;
    PrivacyEventTap tap_;
    PrivacyWatchdogClient watchdog_;
    Json audio_;
    IPrivacyCurtain::EscapeCallback escapeCallback_;
};

class MacPrivacyCurtain final : public IPrivacyCurtain {
public:
    explicit MacPrivacyCurtain(IScreenCapturer& capture) : state_(std::make_shared<CurtainState>(capture)) {}
    ~MacPrivacyCurtain() override { disable(); }

    PrivacyCapabilities capabilities() const override {
        if (@available(macOS 12.3, *)) {
            const bool canPost = AXIsProcessTrusted() || CGPreflightPostEventAccess();
            const bool canListen = CGPreflightListenEventAccess();
            if (CGPreflightScreenCaptureAccess() && (canPost || canListen)) {
                return {true, false, "macos-sck-curtain", canPost, !snapshotAudio().is_null(), {}};
            }
        }
        PrivacyCapabilities result;
        result.detail = "macOS Screen Recording or local escape permissions are unavailable";
        return result;
    }
    PrivacyApplyResult enable(const PrivacyEnableOptions& options, EscapeCallback callback) override {
        return state_->enable(options, std::move(callback));
    }
    void disable() noexcept override { state_->disable(); }
    bool isActive() const noexcept override { return state_->active(); }

private:
    std::shared_ptr<CurtainState> state_;
};

} // namespace

std::unique_ptr<IPrivacyCurtain> createPrivacyCurtain(IScreenCapturer* capture) {
    if (!capture) return std::make_unique<NullPrivacyCurtain>();
    return std::make_unique<MacPrivacyCurtain>(*capture);
}
} // namespace lanremote::macos
