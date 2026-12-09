#include "platform/factory.hpp"

#include "core/wayland_support.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>
#include <vector>

namespace lanremote::wayland {
namespace {

class PasteBackend final : public IDragDropBackend {
public:
    explicit PasteBackend(IInputInjector* input) : input_(input) {}

    std::string_view backendName() const noexcept override { return "wayland-fallback"; }

    bool supportsOutboundDelivery() const noexcept override {
        const auto* clipboard = clipboard_.load();
        return enabled_ && input_ && clipboard && clipboard->supportsFileClipboard();
    }

    bool supportsReverseCapture() const noexcept override {
        const auto* clipboard = clipboard_.load();
        return reverseEnabled_ && input_ && clipboard && clipboard->canCaptureWaylandFiles();
    }

    void setWaylandReverseCapture(bool enabled) override { reverseEnabled_ = enabled; }
    bool reverseCaptureReleasesPointer() const noexcept override { return true; }

    std::vector<DraggedFileMeta> captureActiveDrag(std::uint32_t display, double x, double y) override {
        auto* clipboard = clipboard_.load();
        if (!input_ || !clipboard) return {};
        return captureWaylandReverseDrag(*input_, *clipboard, {display, x, y}, reverseEnabled_);
    }

    bool supportsTargetHint() const noexcept override { return true; }

    std::optional<DragTargetHint> probeDropTarget(std::uint32_t display, double x, double y) override {
        return DragTargetHint{{}, display, false, x, y, 0, 0, supportsOutboundDelivery(), {}};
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
        return deliverWaylandFilePaste(*input_, *clipboard, {display, x, y}, files, enabled_, stop);
    }

private:
    IInputInjector* const input_;
    std::atomic<IClipboard*> clipboard_{};
    std::atomic<bool> enabled_{true};
    std::atomic<bool> reverseEnabled_{true};
};

} // namespace

std::unique_ptr<IDragDropBackend> createDragDropBackend(IInputInjector* input) {
    return std::make_unique<PasteBackend>(input);
}

} // namespace lanremote::wayland
