#pragma once

#include "core/protocol.hpp"
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lanremote {

class IScreenCapturer {
public:
    using CursorCallback = std::function<void(CursorShape)>;
    using FrameCallback = std::function<void(RawVideoFrame)>;
    virtual ~IScreenCapturer() = default;
    virtual std::vector<DisplayInfo> displays() const = 0;
    virtual void start(std::uint32_t display_id, unsigned max_fps, FrameCallback callback) = 0;
    virtual void start(std::uint32_t display_id, unsigned max_fps, int, int, FrameCallback callback) {
        start(display_id, max_fps, std::move(callback));
    }
    // The owner serializes start and stop. Frame callbacks must return without calling either.
    virtual void stop() = 0;
    virtual bool supportsCursorOffload() const { return false; }
    virtual bool embedsCursor() const { return !supportsCursorOffload(); }
    virtual void setCursorCallback(CursorCallback) {}
    virtual void setExcludedWindowIds(std::vector<std::uint32_t>) {}
    virtual bool disableHardwareCapture() { return false; }
    // Ends the desktop authorization lease when the Host session terminates.
    // It can race with the owner's stop() as the capture thread shuts down.
    virtual void endSession() noexcept {}
};

struct PrivacyEnableOptions {
    bool lock_local_input{true};
    bool mute_audio{true};
    bool all_displays{true};
    std::uint32_t active_display_id{};
};

struct PrivacyApplyResult {
    bool ok{};
    bool active{};
    bool input_locked{};
    bool audio_muted{};
    std::string backend{"none"};
    std::string reason;
    std::string message;
};

class IPrivacyCurtain {
public:
    using EscapeCallback = std::function<void(std::string detail)>;
    virtual ~IPrivacyCurtain() = default;
    virtual PrivacyCapabilities capabilities() const = 0;
    virtual PrivacyApplyResult enable(const PrivacyEnableOptions& options,
                                      EscapeCallback on_local_escape = {}) = 0;
    virtual void disable() noexcept = 0;
    virtual bool isActive() const noexcept = 0;
};

class NullPrivacyCurtain final : public IPrivacyCurtain {
public:
    PrivacyCapabilities capabilities() const override { return {}; }
    PrivacyApplyResult enable(const PrivacyEnableOptions&, EscapeCallback) override {
        PrivacyApplyResult result;
        result.reason = "unsupported";
        return result;
    }
    void disable() noexcept override {}
    bool isActive() const noexcept override { return false; }
};

class IInputInjector {
public:
    virtual ~IInputInjector() = default;
    virtual void injectMouse(const MouseEvent& event) = 0;
    virtual void injectKey(const KeyEvent& event) = 0;
    virtual void releaseAll() {}
    virtual std::string_view backendName() const { return {}; }
    virtual bool inputAvailable() const { return true; }
};

struct ClipboardContent {
    std::string mime_type;
    std::vector<std::uint8_t> data;
};

struct ClipboardFiles {
    std::vector<std::filesystem::path> paths;
    std::uint64_t revision{};
};

class IClipboard {
public:
    virtual ~IClipboard() = default;
    virtual std::optional<ClipboardContent> read() const = 0;
    virtual void write(const ClipboardContent& content) = 0;
    virtual bool supportsFileClipboard() const { return false; }
    virtual ClipboardFiles readFiles() const { return {}; }
    virtual std::uint64_t revision() const { return 0; }
    virtual void writeFiles(const ClipboardFiles&) {}
    virtual bool canConfirmFilePaste() const { return false; }
    virtual std::uint64_t filePasteConsumptionCounter() const { return 0; }
    virtual bool waitForFilePasteConsumed(std::uint64_t, std::chrono::milliseconds, std::stop_token) { return false; }
    virtual bool canCaptureWaylandFiles() const { return canConfirmFilePaste(); }
    virtual std::vector<std::filesystem::path> waitForCapturedFiles(std::uint64_t, std::chrono::milliseconds) { return {}; }
    virtual std::uint64_t beginReverseClipboardCapture() { return 0; }
    virtual void endReverseClipboardCapture() {}
    virtual bool writeFilesForDrop(const ClipboardFiles&, std::stop_token) { return false; }
};

enum class DropDeliveryStatus { Delivered, FallbackPasteUsed, Unsupported, Failed };

struct DropDeliveryResult {
    DropDeliveryStatus status{DropDeliveryStatus::Unsupported};
    std::string detail;
};

struct DraggedFileMeta {
    std::filesystem::path path;
    std::string filename;
    std::uint64_t size{};
};

class IDragDropBackend {
public:
    virtual ~IDragDropBackend() = default;
    virtual std::string_view backendName() const noexcept = 0;
    virtual bool supportsOutboundDelivery() const noexcept = 0;
    virtual bool supportsTargetHint() const noexcept { return false; }
    virtual std::optional<DragTargetHint> probeDropTarget(std::uint32_t, double, double) { return std::nullopt; }
    virtual bool supportsReverseCapture() const noexcept { return false; }
    // Called from a worker. Stop requests must interrupt waits and unwind native input.
    virtual DropDeliveryResult deliverDrop(std::uint32_t display_id, double norm_x, double norm_y,
                                           const std::vector<DraggedFileMeta>& files,
                                           std::stop_token stop = {}) = 0;
    virtual void recordDragStart() {}
    virtual std::vector<DraggedFileMeta> captureActiveDrag(std::uint32_t, double, double) { return {}; }
    virtual void setWaylandPasteFallback(IClipboard*, bool) {}
    virtual void setWaylandReverseCapture(bool) {}
    virtual bool reverseCaptureReleasesPointer() const noexcept { return false; }
};

class IPermissionChecker {
public:
    virtual ~IPermissionChecker() = default;
    virtual bool canCaptureScreen() const = 0;
    virtual bool canInjectInput() const = 0;
    virtual void requestScreenCapture() = 0;
    virtual void requestInputInjection() = 0;
};

class IPowerAssertion {
public:
    virtual ~IPowerAssertion() = default;
    virtual void setActive(bool active) = 0;
    virtual bool isActive() const noexcept = 0;
};

} // namespace lanremote
