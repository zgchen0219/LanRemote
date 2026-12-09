#include "platform/interfaces.hpp"
#include "platform/linux/wayland_portal.hpp"

#include "core/keycode_map.hpp"
#include "core/wayland_support.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

namespace lanremote::wayland {
namespace {

constexpr std::uint32_t verticalAxis = 0;
constexpr std::uint32_t horizontalAxis = 1;

int consumeDetents(double delta, double& remainder) {
    const double value = std::clamp(delta + remainder, -64.0, 64.0);
    const int steps = static_cast<int>(value);
    remainder = value - steps;
    return steps;
}

class InputInjector final : public IInputInjector {
public:
    explicit InputInjector(std::shared_ptr<WaylandPortal> portal) : portal_(std::move(portal)) {}
    ~InputInjector() override { releaseAll(); }

    std::string_view backendName() const override { return portal_->inputBackend(); }
    bool inputAvailable() const override { return portal_->canInjectInput(); }

    void injectMouse(const MouseEvent& event) override {
        std::lock_guard lock(mutex_);
        if (!portal_->canInjectInput()) {
            return;
        }
        if (!std::isfinite(event.norm_x) || !std::isfinite(event.norm_y) ||
            !portal_->notifyPointerMotionAbsolute(event.display_id, event.norm_x, event.norm_y)) {
            if (event.event_kind == MouseEventKind::ButtonUp) {
                postButton(event.button, false);
            }
            return;
        }

        if (event.event_kind == MouseEventKind::Scroll) {
            scroll(event);
        } else if (event.event_kind == MouseEventKind::ButtonDown || event.event_kind == MouseEventKind::ButtonUp) {
            postButton(event.button, event.event_kind == MouseEventKind::ButtonDown);
        }
    }

    void injectKey(const KeyEvent& event) override {
        if (!waylandEvdevKeycode(event.hid_usage)) {
            return;
        }
        std::lock_guard lock(mutex_);
        if (!portal_->canInjectInput()) {
            return;
        }

        for (std::uint16_t usage = hid::LeftCtrl; usage <= hid::RightMeta; ++usage) {
            if (usage == event.hid_usage) {
                continue;
            }
            const auto bit = modifierBit(usage);
            if ((modifiers_ & bit) != (event.modifiers & bit)) {
                postKey(usage, (event.modifiers & bit) != 0);
            }
        }
        postKey(event.hid_usage, event.down);
    }

    void releaseAll() override {
        std::lock_guard lock(mutex_);
        // Request each release even if another one fails while the portal is closing.
        if (portal_->canInjectInput()) {
            for (const auto code : heldButtons_) {
                try {
                    portal_->notifyPointerButton(code, false);
                } catch (...) {
                }
            }
            for (const auto code : heldKeys_) {
                try {
                    portal_->notifyKeyboardKeycode(code, false);
                } catch (...) {
                }
            }
        }
        heldButtons_.clear();
        heldKeys_.clear();
        modifiers_ = 0;
        wheelRemainder_.fill(0);
    }

private:
    static std::uint8_t modifierBit(std::uint16_t usage) {
        return static_cast<std::uint8_t>(1u << (usage - hid::LeftCtrl));
    }

    void postKey(std::uint16_t usage, bool down) {
        const auto code = waylandEvdevKeycode(usage);
        if (!code) {
            return;
        }

        portal_->notifyKeyboardKeycode(*code, down);
        if (down) {
            heldKeys_.insert(*code);
        } else {
            heldKeys_.erase(*code);
        }
        if (usage >= hid::LeftCtrl && usage <= hid::RightMeta) {
            const auto bit = modifierBit(usage);
            modifiers_ = static_cast<std::uint8_t>(down ? modifiers_ | bit : modifiers_ & ~bit);
        }
    }

    void postButton(MouseButton button, bool down) {
        const auto code = waylandButtonCode(button);
        if (!code || heldButtons_.contains(*code) == down) {
            return;
        }
        portal_->notifyPointerButton(*code, down);
        if (down) {
            heldButtons_.insert(*code);
        } else {
            heldButtons_.erase(*code);
        }
    }

    void scroll(const MouseEvent& event) {
        if (!std::isfinite(event.delta_x) || !std::isfinite(event.delta_y)) {
            return;
        }
        // The protocol follows Qt/X11: positive Y scrolls up, whereas positive Portal Y scrolls down.
        const double dx = event.delta_x;
        const double dy = -event.delta_y;
        if (event.is_pixel_scroll) {
            if (dx != 0 || dy != 0) {
                portal_->notifyPointerAxis(dx, dy);
            }
            return;
        }

        if (const int steps = consumeDetents(dx, wheelRemainder_[0])) {
            portal_->notifyPointerAxisDiscrete(horizontalAxis, steps);
        }
        if (const int steps = consumeDetents(dy, wheelRemainder_[1])) {
            portal_->notifyPointerAxisDiscrete(verticalAxis, steps);
        }
    }

    std::shared_ptr<WaylandPortal> portal_;
    std::mutex mutex_;
    std::set<int> heldKeys_;
    std::set<int> heldButtons_;
    std::array<double, 2> wheelRemainder_{};
    std::uint8_t modifiers_{};
};

} // namespace

std::unique_ptr<IInputInjector> createInputInjector(std::shared_ptr<WaylandPortal> portal) {
    return std::make_unique<InputInjector>(std::move(portal));
}

} // namespace lanremote::wayland
