#pragma once

#include "core/wayland_support.hpp"

#include <cstdint>
#include <memory>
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
