#include "platform/macos/event_tag.hpp"
#include "core/mouse_coalescer.hpp"
#include "platform/macos/display_coordinates.hpp"

#include "platform/factory.hpp"

#include "core/keycode_map.hpp"
#include "core/click_counter.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <set>
#include <vector>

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
        lanremote::macos::markMacInjectedEvent(event);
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

std::uint8_t modifierBitForMacCode(CGKeyCode code) {
    switch (code) {
    case 59: return ModLeftCtrl;
    case 62: return ModRightCtrl;
    case 56: return ModLeftShift;
    case 60: return ModRightShift;
    case 58: return ModLeftAlt;
    case 61: return ModRightAlt;
    case 55: return ModLeftMeta;
    case 54: return ModRightMeta;
    default: return 0;
    }
}

void postKey(CGEventSourceRef source, CGKeyCode code, bool down, CGEventFlags modifiers) {
    if (auto event = CGEventCreateKeyboardEvent(source, code, down)) {
        CGEventSetFlags(event, modifiers);
        post(event);
    }
}

void postModifier(CGEventSourceRef source, CGKeyCode code, bool down, CGEventFlags modifiers) {
    if (auto event = CGEventCreateKeyboardEvent(source, code, down)) {
        CGEventSetType(event, kCGEventFlagsChanged);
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
    InputInjector() : source_(CGEventSourceCreate(kCGEventSourceStatePrivate)) {
        if (source_) {
            CGEventSourceSetUserData(source_, macInjectedEventUserData());
            CGEventSourceSetLocalEventsSuppressionInterval(source_, 0.0);
        }
    }

    ~InputInjector() override {
        releaseAll();
        if (source_) {
            CFRelease(source_);
            source_ = nullptr;
        }
    }

    std::string_view backendName() const override { return "macos-cgevent"; }

    void injectMouse(const MouseEvent& event) override {
        const auto mapped = displayPoint(event.display_id, event.norm_x, event.norm_y);
        if (!mapped) return;
        const auto point = *mapped;
        std::lock_guard lock(mutex_);
        const auto [dx, dy] = pointerDelta_.update(event.display_id, point.x, point.y);
        lastPoint_ = point;
        const CGEventFlags modFlags = flags(heldModifiers_);
        if (event.event_kind == MouseEventKind::Move) {
            const auto held = std::find(heldButtons_.begin(), heldButtons_.end(), true);
            const auto type = held == heldButtons_.end() ? kCGEventMouseMoved : buttons[held - heldButtons_.begin()].drag;
            const auto button = held == heldButtons_.end() ? kCGMouseButtonLeft : buttons[held - heldButtons_.begin()].button;
            if (auto mouse = CGEventCreateMouseEvent(source_, type, point, button)) {
                CGEventSetFlags(mouse, modFlags);
                CGEventSetIntegerValueField(mouse, kCGMouseEventDeltaX, dx);
                CGEventSetIntegerValueField(mouse, kCGMouseEventDeltaY, dy);
                post(mouse);
            }
        } else if (event.event_kind == MouseEventKind::Scroll) {
            scroll(event, point, modFlags);
        } else if (event.button >= MouseButton::Left && event.button <= MouseButton::Forward) {
            const auto index = static_cast<std::size_t>(event.button) - 1;
            const auto& button = buttons[index];
            const bool down = event.event_kind == MouseEventKind::ButtonDown;
            heldButtons_[index] = down;
            if (down) {
                clickCounts_[index] = clicks_.press(event.button, point.x, point.y);
            }
            if (auto mouse = CGEventCreateMouseEvent(source_, down ? button.down : button.up, point, button.button)) {
                CGEventSetFlags(mouse, modFlags);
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
            if (const auto modBit = modifierBitForMacCode(*code); modBit != 0) {
                if (event.down) {
                    heldModifiers_ = static_cast<std::uint8_t>(heldModifiers_ | modBit);
                } else {
                    heldModifiers_ = static_cast<std::uint8_t>(heldModifiers_ & ~modBit);
                }
                postModifier(source_, *code, event.down, flags(heldModifiers_));
                return;
            }
            postKey(source_, *code, event.down, flags(event.modifiers));
        }
    }

    void releaseAll() override {
        std::lock_guard lock(mutex_);
        std::vector<CGKeyCode> heldModCodes;
        for (const auto code : heldKeys_) {
            if (modifierBitForMacCode(code) != 0) {
                heldModCodes.push_back(code);
            } else {
                postKey(source_, code, false, 0);
            }
        }
        heldKeys_.clear();
        heldModifiers_ = 0;
        for (const auto code : heldModCodes) {
            postModifier(source_, code, false, 0);
        }
        for (std::size_t index = 0; index < buttons.size(); ++index) {
            if (heldButtons_[index]) {
                if (auto mouse = CGEventCreateMouseEvent(source_, buttons[index].up, lastPoint_, buttons[index].button)) {
                    CGEventSetFlags(mouse, 0);
                    post(mouse);
                }
            }
        }
        heldButtons_.fill(false);
        pointerDelta_.reset();
        pixelRemainder_.fill(0);
        lineRemainder_.fill(0);
    }

private:
    void scroll(const MouseEvent& event, CGPoint point, CGEventFlags modFlags) {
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
        const std::uint32_t wheelCount = horizontal != 0 ? 2u : 1u;
        if (auto scrollEvent = CGEventCreateScrollWheelEvent2(source_, units, wheelCount, vertical, horizontal, 0)) {
            CGEventSetFlags(scrollEvent, modFlags);
            CGEventSetLocation(scrollEvent, point);
            post(scrollEvent);
        }
    }

    CGEventSourceRef source_{};
    std::mutex mutex_;
    std::set<CGKeyCode> heldKeys_;
    std::uint8_t heldModifiers_{};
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
