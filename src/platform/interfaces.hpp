#pragma once

#include "core/types.hpp"
#include <functional>
#include <optional>
#include <string_view>
#include <utility>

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
    virtual bool disableHardwareCapture() { return false; }
    // Ends the desktop authorization lease when the Host session terminates.
    // It can race with the owner's stop() as the capture thread shuts down.
    virtual void endSession() noexcept {}
};

class IInputInjector {
public:
    virtual ~IInputInjector() = default;
    virtual void injectMouse(const MouseEvent& event) = 0;
    virtual void injectKey(const KeyEvent& event) = 0;
    virtual void releaseAll() {}
    virtual std::string_view backendName() const { return {}; }
};

struct ClipboardContent {
    std::string mime_type;
    std::vector<std::uint8_t> data;
};

class IClipboard {
public:
    virtual ~IClipboard() = default;
    virtual std::optional<ClipboardContent> read() const = 0;
    virtual void write(const ClipboardContent& content) = 0;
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
