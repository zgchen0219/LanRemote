#include "platform/factory.hpp"

#include "core/keycode_map.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace lanremote::wayland {
namespace {

using namespace std::chrono_literals;

class PasteBackend final : public IDragDropBackend {
public:
    explicit PasteBackend(IInputInjector* input) : input_(input) {}

    std::string_view backendName() const noexcept override { return "wayland-fallback"; }

    bool supportsOutboundDelivery() const noexcept override {
        const auto* clipboard = clipboard_.load();
        return enabled_ && input_ && clipboard && clipboard->supportsFileClipboard();
    }

    void setWaylandPasteFallback(IClipboard* clipboard, bool enabled) override {
        clipboard_ = clipboard;
        enabled_ = enabled;
    }

    DropDeliveryResult deliverDrop(std::uint32_t display, double x, double y,
                                   const std::vector<DraggedFileMeta>& files, std::stop_token stop) override {
        auto* clipboard = clipboard_.load();
        if (!enabled_ || !input_ || !input_->inputAvailable() || !clipboard || !clipboard->supportsFileClipboard()) {
            return {DropDeliveryStatus::Unsupported, "Wayland file paste is disabled or unavailable"};
        }
        ClipboardFiles urls{{}, clipboard->revision()};
        for (const auto& file : files) urls.paths.push_back(file.path);
        if (stop.stop_requested() || !clipboard->writeFilesForDrop(urls, stop)) {
            return {DropDeliveryStatus::Unsupported, "Could not publish file URLs to the Wayland clipboard"};
        }
        std::mutex injection;
        const std::stop_callback cancel(stop, [&] {
            std::lock_guard lock(injection);
            try { input_->releaseAll(); } catch (...) {}
        });
        const MouseEvent down{display, MouseEventKind::ButtonDown, static_cast<float>(x), static_cast<float>(y),
                              MouseButton::Left};
        auto up = down;
        up.event_kind = MouseEventKind::ButtonUp;
        {
            std::lock_guard lock(injection);
            if (stop.stop_requested()) return {DropDeliveryStatus::Failed, "Wayland paste cancelled"};
            input_->injectMouse(down);
            input_->injectMouse(up);
        }

        std::mutex mutex;
        std::condition_variable_any ready;
        std::unique_lock lock(mutex);
        ready.wait_for(lock, stop, 60ms, [] { return false; });
        std::lock_guard inputLock(injection);
        if (stop.stop_requested() || !enabled_ || !input_->inputAvailable()) {
            return {DropDeliveryStatus::Failed, "Wayland paste cancelled or input unavailable"};
        }

        input_->injectKey({hid::LeftCtrl, true, ModLeftCtrl});
        if (!stop.stop_requested()) {
            input_->injectKey({hid::V, true, ModLeftCtrl});
            input_->injectKey({hid::V, false, ModLeftCtrl});
        }
        input_->injectKey({hid::LeftCtrl, false, 0});
        return stop.stop_requested() ? DropDeliveryResult{DropDeliveryStatus::Failed, "Wayland paste cancelled"}
                                     : DropDeliveryResult{DropDeliveryStatus::FallbackPasteUsed, {}};
    }

private:
    IInputInjector* const input_;
    std::atomic<IClipboard*> clipboard_{};
    std::atomic<bool> enabled_{true};
};

} // namespace

std::unique_ptr<IDragDropBackend> createDragDropBackend(IInputInjector* input) {
    return std::make_unique<PasteBackend>(input);
}

} // namespace lanremote::wayland
