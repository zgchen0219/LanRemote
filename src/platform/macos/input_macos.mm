#include "core/mouse_coalescer.hpp"
#import <CoreGraphics/CoreGraphics.h>

#include "platform/factory.hpp"

#include "core/keycode_map.hpp"
#include "core/click_counter.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <set>

namespace lanremote::macos {
namespace {

struct ButtonTypes {
    CGMouseButton button;
    CGEventType down;
    CGEventType up;
    CGEventType drag;
};

constexpr std::array buttons{
    ButtonTypes{kCGMouseButtonLeft, kCGEventLeftMouseDown, kCGEventLeftMouseUp, kCGEventLeftMouseDragged},
    ButtonTypes{kCGMouseButtonRight, kCGEventRightMouseDown, kCGEventRightMouseUp, kCGEventRightMouseDragged},
    ButtonTypes{kCGMouseButtonCenter, kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged},
    ButtonTypes{static_cast<CGMouseButton>(3), kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged},
    ButtonTypes{static_cast<CGMouseButton>(4), kCGEventOtherMouseDown, kCGEventOtherMouseUp, kCGEventOtherMouseDragged}
};

void post(CGEventRef event) {
    if (event) {
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
    }
}

CGEventFlags flags(std::uint8_t modifiers) {
    CGEventFlags result = 0;
    if (modifiers & (ModLeftShift | ModRightShift)) {
        result |= kCGEventFlagMaskShift;
    }
    if (modifiers & (ModLeftCtrl | ModRightCtrl)) {
        result |= kCGEventFlagMaskControl;
    }
    if (modifiers & (ModLeftAlt | ModRightAlt)) {
        result |= kCGEventFlagMaskAlternate;
    }
    if (modifiers & (ModLeftMeta | ModRightMeta)) {
        result |= kCGEventFlagMaskCommand;
    }
    return result;
}

void postKey(CGKeyCode code, bool down, CGEventFlags modifiers) {
    if (auto event = CGEventCreateKeyboardEvent(nullptr, code, down)) {
        CGEventSetFlags(event, modifiers);
        post(event);
    }
}

int scrollDelta(float input, double& remainder) {
    const double sum = std::clamp(input + remainder, -100'000.0, 100'000.0);
    const int integer = static_cast<int>(sum);
    remainder = sum - integer;
    return integer;
}

class InputInjector final : public IInputInjector {
public:
    ~InputInjector() override { releaseAll(); }

    std::string_view backendName() const override { return "macos-cgevent"; }

    void injectMouse(const MouseEvent& event) override {
        if (!CGDisplayIsActive(event.display_id) || !std::isfinite(event.norm_x) ||
            !std::isfinite(event.norm_y)) {
            return;
        }
        const auto bounds = CGDisplayBounds(event.display_id);
        const CGPoint point{
            bounds.origin.x + std::clamp(event.norm_x, 0.0f, 1.0f) * std::max(0.0, bounds.size.width - 1),
            bounds.origin.y + std::clamp(event.norm_y, 0.0f, 1.0f) * std::max(0.0, bounds.size.height - 1)
        };
        std::lock_guard lock(mutex_);
        const auto [dx, dy] = pointerDelta_.update(event.display_id, point.x, point.y);
        lastPoint_ = point;
        if (event.event_kind == MouseEventKind::Move) {
            const auto held = std::find(heldButtons_.begin(), heldButtons_.end(), true);
            const auto type = held == heldButtons_.end() ? kCGEventMouseMoved : buttons[held - heldButtons_.begin()].drag;
            const auto button = held == heldButtons_.end() ? kCGMouseButtonLeft : buttons[held - heldButtons_.begin()].button;
            if (auto event = CGEventCreateMouseEvent(nullptr, type, point, button)) {
                CGEventSetIntegerValueField(event, kCGMouseEventDeltaX, dx);
                CGEventSetIntegerValueField(event, kCGMouseEventDeltaY, dy);
                post(event);
            }
        } else if (event.event_kind == MouseEventKind::Scroll) {
            scroll(event, point);
        } else if (event.button >= MouseButton::Left && event.button <= MouseButton::Forward) {
            const auto index = static_cast<std::size_t>(event.button) - 1;
            const auto& button = buttons[index];
            const bool down = event.event_kind == MouseEventKind::ButtonDown;
            heldButtons_[index] = down;
            if (down) {
                clickCounts_[index] = clicks_.press(event.button, point.x, point.y);
            }
            if (auto mouse = CGEventCreateMouseEvent(nullptr, down ? button.down : button.up, point, button.button)) {
                CGEventSetIntegerValueField(mouse, kCGMouseEventClickState, clickCounts_[index]);
                post(mouse);
            }
        }
    }

    void injectKey(const KeyEvent& event) override {
        if (const auto code = hidToMacosKeyCode(event.hid_usage)) {
            std::lock_guard lock(mutex_);
            if (event.down) {
                heldKeys_.insert(*code);
            } else {
                heldKeys_.erase(*code);
            }
            postKey(*code, event.down, flags(event.modifiers));
        }
    }

    void releaseAll() override {
        std::lock_guard lock(mutex_);
        for (const auto code : heldKeys_) {
            postKey(code, false, 0);
        }
        heldKeys_.clear();
        for (std::size_t index = 0; index < buttons.size(); ++index) {
            if (heldButtons_[index]) {
                post(CGEventCreateMouseEvent(nullptr, buttons[index].up, lastPoint_, buttons[index].button));
            }
        }
        heldButtons_.fill(false);
        pointerDelta_.reset();
        pixelRemainder_.fill(0);
        lineRemainder_.fill(0);
    }

private:
    void scroll(const MouseEvent& event, CGPoint point) {
        if (!std::isfinite(event.delta_x) || !std::isfinite(event.delta_y)) {
            return;
        }
        auto& remainder = event.is_pixel_scroll ? pixelRemainder_ : lineRemainder_;
        const auto horizontal = scrollDelta(event.delta_x, remainder[0]);
        const auto vertical = scrollDelta(event.delta_y, remainder[1]);
        if (horizontal == 0 && vertical == 0) {
            return;
        }
        const auto units = event.is_pixel_scroll ? kCGScrollEventUnitPixel : kCGScrollEventUnitLine;
        if (auto scrollEvent = CGEventCreateScrollWheelEvent(nullptr, units, 2, vertical, horizontal)) {
            CGEventSetLocation(scrollEvent, point);
            post(scrollEvent);
        }
    }

    std::mutex mutex_;
    std::set<CGKeyCode> heldKeys_;
    std::array<bool, buttons.size()> heldButtons_{};
    std::array<double, 2> pixelRemainder_{};
    std::array<double, 2> lineRemainder_{};
    MousePositionDelta pointerDelta_;
    CGPoint lastPoint_{};
    ClickCounter clicks_;
    std::array<int, buttons.size()> clickCounts_{};
};

} // namespace

std::unique_ptr<IInputInjector> createInputInjector() { return std::make_unique<InputInjector>(); }

} // namespace lanremote::macos
