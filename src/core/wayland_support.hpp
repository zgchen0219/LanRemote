#pragma once

#include "core/types.hpp"
#include "platform/interfaces.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lanremote {

std::string_view selectWaylandClipboardMime(std::span<const std::string> mimes);
std::vector<std::string_view> waylandOfferedMimeTypes(std::string_view mime);
std::string formatWaylandFileSelection(std::string_view mime, const std::vector<std::filesystem::path>& paths);
std::vector<std::filesystem::path> parseWaylandUriList(std::string_view data);
std::optional<std::string> waylandUriListTextFallback(std::string_view data);

std::vector<std::filesystem::path> parseWaylandFileSelection(std::string_view mime, std::string_view data);

class WaylandFileCapture {
public:
    std::uint64_t begin();
    void end();
    std::uint64_t activeGeneration() const;
    bool intercept(std::uint64_t generation, std::string_view mime, std::vector<std::uint8_t>& data);
    std::vector<std::filesystem::path> wait(std::uint64_t generation, std::chrono::milliseconds timeout);

private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::uint64_t generation_{};
    bool active_{};
    std::string mime_;
    std::vector<std::uint8_t> bytes_;
};

std::vector<DraggedFileMeta> captureWaylandReverseDrag(IInputInjector& input, IClipboard& clipboard,
                                                       DragPosition position, const std::atomic<bool>& enabled);

DropDeliveryResult deliverWaylandFilePaste(IInputInjector& input, IClipboard& clipboard, DragPosition position,
                                           const std::vector<DraggedFileMeta>& files, const std::atomic<bool>& enabled,
                                           std::stop_token stop);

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
