#include "platform/linux/x11_backend.hpp"

#include "core/keycode_map.hpp"

#include <X11/extensions/XTest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <mutex>
#include <set>
#include <utility>

namespace lanremote::x11 {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::array<unsigned int, 5> mouseButtons{1, 3, 2, 8, 9};
constexpr auto pixelsPerWheelDetent = 40.0;

int wheelDetents(float delta, bool pixels, double& remainder) {
    const double adjusted = pixels ? delta / pixelsPerWheelDetent : delta;
    const double sum = std::clamp(adjusted + remainder, -64.0, 64.0);
    const int count = static_cast<int>(sum);
    remainder = sum - count;
    return count;
}

class InputInjector final : public IInputInjector {
public:
    ~InputInjector() override { releaseAll(); }

    std::string_view backendName() const override { return "x11"; }

    void injectMouse(const MouseEvent& event) override {
        std::lock_guard lock(mutex_);
        if (!connect() || !std::isfinite(event.norm_x) || !std::isfinite(event.norm_y)) {
            return;
        }
        const auto* target = displayTarget(event.display_id);
        if (!target) {
            return;
        }
        const int x = target->x + static_cast<int>(
            std::lround(std::clamp(event.norm_x, 0.0f, 1.0f) * std::max(0, target->info.width - 1)));
        const int y = target->y + static_cast<int>(
            std::lround(std::clamp(event.norm_y, 0.0f, 1.0f) * std::max(0, target->info.height - 1)));
        XTestFakeMotionEvent(display_.get(), DefaultScreen(display_.get()), x, y, CurrentTime);
        if (event.event_kind == MouseEventKind::Scroll && std::isfinite(event.delta_x) &&
            std::isfinite(event.delta_y)) {
            auto& remainder = event.is_pixel_scroll ? pixelRemainder_ : lineRemainder_;
            wheel(wheelDetents(event.delta_x, event.is_pixel_scroll, remainder[0]), 7, 6);
            wheel(wheelDetents(event.delta_y, event.is_pixel_scroll, remainder[1]), 4, 5);
        } else if ((event.event_kind == MouseEventKind::ButtonDown || event.event_kind == MouseEventKind::ButtonUp)
                   && event.button >= MouseButton::Left && event.button <= MouseButton::Forward) {
            const auto index = static_cast<std::size_t>(event.button) - 1;
            const bool down = event.event_kind == MouseEventKind::ButtonDown;
            if (XTestFakeButtonEvent(display_.get(), mouseButtons[index], down, CurrentTime)) {
                heldButtons_[index] = down;
            }
        }

        XFlush(display_.get());
    }

    void injectKey(const KeyEvent& event) override {
        if (!hidToLinuxEvdev(event.hid_usage)) {
            return;
        }
        std::lock_guard lock(mutex_);
        if (!connect()) {
            return;
        }

        for (unsigned index = 0; index < 8; ++index) {
            const auto usage = static_cast<std::uint16_t>(hid::LeftCtrl + index);
            if (usage == event.hid_usage) {
                continue;
            }
            const auto mask = static_cast<std::uint8_t>(1U << index);
            if ((modifiers_ & mask) != (event.modifiers & mask)) {
                postKey(usage, event.modifiers & mask);
            }
        }
        postKey(event.hid_usage, event.down);
        XFlush(display_.get());
    }

    void releaseAll() override {
        std::lock_guard lock(mutex_);
        if (!display_) {
            return;
        }
        for (const auto code : heldKeys_) {
            XTestFakeKeyEvent(display_.get(), code, False, CurrentTime);
        }
        heldKeys_.clear();
        for (std::size_t index = 0; index < mouseButtons.size(); ++index) {
            if (heldButtons_[index]) {
                XTestFakeButtonEvent(display_.get(), mouseButtons[index], False, CurrentTime);
            }
        }
        heldButtons_.fill(false);
        modifiers_ = 0;
        pixelRemainder_.fill(0);
        lineRemainder_.fill(0);
        XFlush(display_.get());
    }

private:
    bool connect() {
        if (!display_) {
            auto display = openDisplay();
            if (!display || !hasXTest(display.get())) {
                return false;
            }
            display_ = std::move(display);
        }
        return true;
    }

    const DisplayTarget* displayTarget(std::uint32_t id) {
        const auto now = Clock::now();
        if (now >= refreshGeometry_) {
            targets_ = displayTargets(display_.get());
            refreshGeometry_ = now + std::chrono::seconds(1);
        }
        const auto it = std::ranges::find_if(targets_, [id](const DisplayTarget& target) {
            return target.info.id == id;
        });
        return it == targets_.end() ? nullptr : &*it;
    }

    void postKey(std::uint16_t usage, bool down) {
        const auto evdev = hidToLinuxEvdev(usage);
        if (!evdev) {
            return;
        }
        const auto code = static_cast<unsigned int>(*evdev) + 8;
        if (!XTestFakeKeyEvent(display_.get(), code, down, CurrentTime)) {
            return;
        }
        if (down) {
            heldKeys_.insert(code);
        } else {
            heldKeys_.erase(code);
        }
        if (usage >= hid::LeftCtrl && usage <= hid::RightMeta) {
            const auto mask = static_cast<std::uint8_t>(1U << (usage - hid::LeftCtrl));
            modifiers_ = down ? modifiers_ | mask : modifiers_ & ~mask;
        }
    }

    void wheel(int detents, unsigned int positive, unsigned int negative) const {
        const auto button = detents > 0 ? positive : negative;
        for (int tick = 0; tick < std::abs(detents); ++tick) {
            XTestFakeButtonEvent(display_.get(), button, True, CurrentTime);
            XTestFakeButtonEvent(display_.get(), button, False, CurrentTime);
        }
    }

    std::mutex mutex_;
    DisplayHandle display_;
    std::uint8_t modifiers_{};
    std::set<unsigned int> heldKeys_;
    std::array<bool, mouseButtons.size()> heldButtons_{};
    std::array<double, 2> pixelRemainder_{};
    std::array<double, 2> lineRemainder_{};
    std::vector<DisplayTarget> targets_;
    Clock::time_point refreshGeometry_{};
};

} // namespace

std::unique_ptr<IInputInjector> createInputInjector() { return std::make_unique<InputInjector>(); }

} // namespace lanremote::x11
