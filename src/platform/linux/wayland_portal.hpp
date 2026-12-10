#pragma once

#include "core/wayland_support.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote::wayland {

enum class PortalCursorMode : std::uint32_t { Hidden = 1, Embedded = 2, Metadata = 4 };

struct PortalStream {
    std::uint32_t nodeId{};
    int width{};
    int height{};
    int x{};
    int y{};
    int streamWidth{};
    int streamHeight{};
    WaylandCrop crop{};
    std::string mappingId{};
};

// Owns the combined ScreenCast / RemoteDesktop session. Capture, permissions
// and input must share the same coordinator and D-Bus client identity.
class WaylandPortal {
public:
    WaylandPortal();
    ~WaylandPortal();

    WaylandPortal(const WaylandPortal&) = delete;
    WaylandPortal& operator=(const WaylandPortal&) = delete;

    void requestAuthorization();
    void setPermissionLostCallback(std::function<void()> callback);
    bool canCaptureScreen() const;
    bool canInjectInput() const;
    std::string_view inputBackend() const;
    PortalCursorMode cursorMode() const;
    bool ready() const;
    bool waitUntilReady() const;
    std::vector<PortalStream> streams() const;
    void updateStreamGeometry(std::uint32_t node, int width, int height, WaylandCrop crop = {});

    // Supplies a fresh PipeWire connection for each stream start. The caller owns the FD.
    int openPipeWireRemote();
    void close() noexcept;

    using ClipboardObserver = std::function<void(std::string, std::vector<std::uint8_t>)>;
    bool clipboardAvailable() const;
    std::uint64_t beginReverseClipboardCapture();
    void endReverseClipboardCapture();
    std::vector<std::filesystem::path> waitForCapturedFiles(std::uint64_t generation, std::chrono::milliseconds timeout);
    std::uint64_t fileSelectionTransferCount() const;
    bool waitForFileSelectionConsumed(std::uint64_t after, std::chrono::milliseconds timeout, std::stop_token stop);
    void setClipboardObserver(ClipboardObserver callback);
    void setClipboardFilesWrittenObserver(std::function<void(std::size_t)> callback);
    void setClipboardContent(std::string mime, std::vector<std::uint8_t> data);
    void setClipboardFiles(const std::vector<std::filesystem::path>& paths);
    bool setClipboardFilesSync(const std::vector<std::filesystem::path>& paths, std::stop_token stop);

    bool notifyPointerMotionAbsolute(std::uint32_t node, float normX, float normY);
    void notifyPointerButton(int code, bool down);
    void notifyPointerAxis(double dx, double dy);
    void notifyPointerAxisDiscrete(std::uint32_t axis, int steps);
    void notifyKeyboardKeycode(int code, bool down);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote::wayland
