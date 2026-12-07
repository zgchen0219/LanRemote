#pragma once

#include "core/types.hpp"

#include <optional>
#include <string_view>
#include <utility>

namespace lanremote {

enum class LinuxSessionKind { Unknown, X11, Wayland };

LinuxSessionKind detectLinuxSessionKind(std::string_view session_type, std::string_view wayland_display,
                                        std::string_view x11_display) noexcept;
struct WaylandCrop {
    int x{};
    int y{};
    int width{};
    int height{};
};

WaylandCrop waylandFrameCrop(int width, int height, WaylandCrop crop, bool subsampled) noexcept;
std::pair<double, double> waylandPointerPosition(float x, float y, int portalWidth, int portalHeight,
                                                  int streamWidth = 0, int streamHeight = 0,
                                                  WaylandCrop crop = {}) noexcept;
std::pair<double, double> waylandLogicalPosition(double x, double y, int streamWidth, int streamHeight,
                                                int logicalWidth, int logicalHeight) noexcept;
std::optional<int> waylandButtonCode(MouseButton button) noexcept;
std::optional<int> waylandEvdevKeycode(std::uint16_t usage) noexcept;

} // namespace lanremote
