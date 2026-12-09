#include "core/wayland_support.hpp"

#include "core/keycode_map.hpp"

#include "core/protocol.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace lanremote {

namespace {

std::optional<std::filesystem::path> localUriPath(std::string_view uri) {
    if (uri.find_first_of("?#") != uri.npos) return {};
    if (uri.starts_with("file://localhost/")) uri.remove_prefix(16);
    else if (uri.starts_with("file:///")) uri.remove_prefix(7);
    else return {};
    std::string bytes;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] != '%') {
            bytes.push_back(uri[i]);
            continue;
        }
        if (uri.size() - i < 3) return {};
        unsigned value{};
        const char* end = uri.data() + i + 3;
        const auto decoded = std::from_chars(uri.data() + i + 1, end, value, 16);
        if (decoded.ec != std::errc{} || decoded.ptr != end || value == 0) return {};
        bytes.push_back(static_cast<char>(value));
        i += 2;
    }
    if (bytes.find('\0') != bytes.npos) return {};
    std::filesystem::path path(std::move(bytes));
    std::error_code error;
    if (!path.is_absolute() || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) return {};
    return path;
}

} // namespace

std::string_view selectWaylandClipboardMime(std::span<const std::string> mimes) {
    for (std::string_view mime : {"x-special/gnome-copied-files", "image/png", "image/jpeg", "image/bmp", "image/webp", "image/tiff",
                                  "text/uri-list", "text/plain;charset=utf-8", "text/plain; charset=utf-8", "UTF8_STRING", "text/plain", "STRING"}) {
        if (std::ranges::find(mimes, mime) != mimes.end()) return mime;
    }
    return {};
}

std::vector<std::string_view> waylandOfferedMimeTypes(std::string_view mime) {
    if (mime == clipboardTextMime) return {clipboardTextMime, "UTF8_STRING", "text/plain"};
    if (mime == clipboardPngMime) return {clipboardPngMime};
    if (mime == clipboardFileListMime) return {"x-special/gnome-copied-files", "text/uri-list"};
    return {};
}

std::string formatWaylandFileSelection(std::string_view mime, const std::vector<std::filesystem::path>& paths) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string result;
    const bool gnome = mime == "x-special/gnome-copied-files";
    if (!gnome && mime != "text/uri-list") return {};
    for (const auto& path : paths | std::views::take(dragFileLimit)) {
        if (!path.is_absolute() || path.native().find('\0') != std::string::npos) continue;
        if (gnome) result += result.empty() ? "copy\n" : "\n";
        result += "file://";
        for (const unsigned char ch : path.native()) {
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/') {
                result.push_back(static_cast<char>(ch));
            } else {
                result += {'%', hex[ch >> 4], hex[ch & 15]};
            }
        }
        if (!gnome) result += "\r\n";
    }
    return result;
}

std::vector<std::filesystem::path> parseWaylandUriList(std::string_view data) {
    std::vector<std::filesystem::path> paths;
    while (!data.empty() && paths.size() < dragFileLimit) {
        const auto newline = data.find('\n');
        auto line = data.substr(0, newline);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (auto path = localUriPath(line)) paths.push_back(std::move(*path));
        if (newline == data.npos) break;
        data.remove_prefix(newline + 1);
    }
    return paths;
}

std::optional<std::string> waylandUriListTextFallback(std::string_view data) {
    if (!parseWaylandUriList(data).empty()) return std::nullopt;
    std::string result;
    while (!data.empty()) {
        const auto newline = data.find('\n');
        auto line = data.substr(0, newline);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!line.empty() && !line.starts_with('#')) {
            if (!result.empty()) result.push_back('\n');
            result.append(line);
        }
        if (newline == data.npos) break;
        data.remove_prefix(newline + 1);
    }
    if (result.empty()) return std::nullopt;
    return result;
}

std::vector<std::filesystem::path> parseWaylandFileSelection(std::string_view mime, std::string_view data) {
    if (mime == "text/uri-list") return parseWaylandUriList(data);
    if (mime != "x-special/gnome-copied-files") return {};
    const auto newline = data.find('\n');
    if (newline == data.npos) return {};
    auto action = data.substr(0, newline);
    if (action.ends_with('\r')) action.remove_suffix(1);
    return action == "copy" || action == "cut" ? parseWaylandUriList(data.substr(newline + 1))
                                                 : std::vector<std::filesystem::path>{};
}

std::uint64_t WaylandFileCapture::begin() {
    std::lock_guard lock(mutex_);
    bytes_.clear();
    active_ = true;
    ready_.notify_all();
    return ++generation_;
}

void WaylandFileCapture::end() {
    std::lock_guard lock(mutex_);
    active_ = false;
    bytes_.clear();
    ready_.notify_all();
}

std::uint64_t WaylandFileCapture::activeGeneration() const {
    std::lock_guard lock(mutex_);
    return active_ ? generation_ : 0;
}

bool WaylandFileCapture::intercept(std::uint64_t generation, std::string_view mime, std::vector<std::uint8_t>& data) {
    if (generation == 0 || (mime != "x-special/gnome-copied-files" && mime != "text/uri-list")) return false;
    std::lock_guard lock(mutex_);
    if (active_ && generation == generation_ && !data.empty()) {
        mime_ = mime;
        bytes_ = std::move(data);
        ready_.notify_all();
    }
    // Reads started during capture never publish, even if their pipe completes late.
    return true;
}

std::vector<std::filesystem::path> WaylandFileCapture::wait(std::uint64_t generation, std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    ready_.wait_for(lock, timeout, [&] { return !active_ || generation != generation_ || !bytes_.empty(); });
    if (!active_ || generation != generation_ || bytes_.empty()) return {};
    auto bytes = std::move(bytes_);
    auto mime = std::move(mime_);
    lock.unlock();
    return parseWaylandFileSelection(mime, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
}

std::vector<DraggedFileMeta> captureWaylandReverseDrag(IInputInjector& input, IClipboard& clipboard,
                                                       DragPosition position, const std::atomic<bool>& enabled) {
    using namespace std::chrono_literals;
    if (!enabled || !input.inputAvailable() || !clipboard.canCaptureWaylandFiles()) return {};
    const auto before = clipboard.beginReverseClipboardCapture();
    if (before == 0) return {};
    struct CaptureGuard {
        IClipboard& clipboard;
        ~CaptureGuard() { clipboard.endReverseClipboardCapture(); }
    } capture{clipboard};
    input.injectKey({hid::Escape, true, 0});
    input.injectKey({hid::Escape, false, 0});
    input.injectMouse({position.display_id, MouseEventKind::ButtonUp, static_cast<float>(position.norm_x),
                       static_cast<float>(position.norm_y), MouseButton::Left});
    std::this_thread::sleep_for(80ms);
    if (!enabled || !input.inputAvailable()) return {};
    input.injectKey({hid::LeftCtrl, true, ModLeftCtrl});
    input.injectKey({hid::C, true, ModLeftCtrl});
    input.injectKey({hid::C, false, ModLeftCtrl});
    input.injectKey({hid::LeftCtrl, false, 0});
    std::vector<DraggedFileMeta> files;
    for (const auto& path : clipboard.waitForCapturedFiles(before, 500ms)) {
        if (files.size() == dragFileLimit) break;
        std::error_code error;
        if (!path.is_absolute() || path.native().find('\0') != std::string::npos ||
            !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) continue;
        const auto size = std::filesystem::file_size(path, error);
        if (!error) files.push_back({path, path.filename().string(), size});
    }
    return files;
}

DropDeliveryResult deliverWaylandFilePaste(IInputInjector& input, IClipboard& clipboard, DragPosition position,
                                           const std::vector<DraggedFileMeta>& files, const std::atomic<bool>& enabled,
                                           std::stop_token stop) {
    using namespace std::chrono_literals;
    if (!enabled || !input.inputAvailable() || !clipboard.canConfirmFilePaste()) {
        return {DropDeliveryStatus::Unsupported, "Clipboard paste confirmation unavailable"};
    }
    ClipboardFiles urls{{}, clipboard.revision()};
    for (const auto& file : files) urls.paths.push_back(file.path);
    if (stop.stop_requested() || !clipboard.writeFilesForDrop(urls, stop)) {
        return {DropDeliveryStatus::Unsupported, "Could not publish file URLs to the Wayland clipboard"};
    }
    std::mutex injection;
    const std::stop_callback cancel(stop, [&] {
        std::lock_guard lock(injection);
        try { input.releaseAll(); } catch (...) {}
    });
    auto click = MouseEvent{position.display_id, MouseEventKind::ButtonDown, static_cast<float>(position.norm_x),
                            static_cast<float>(position.norm_y), MouseButton::Left};
    {
        std::lock_guard lock(injection);
        if (stop.stop_requested() || !enabled) return {DropDeliveryStatus::Failed, "Wayland paste cancelled"};
        input.injectMouse(click);
        click.event_kind = MouseEventKind::ButtonUp;
        input.injectMouse(click);
    }

    std::mutex mutex;
    std::condition_variable_any ready;
    std::unique_lock lock(mutex);
    ready.wait_for(lock, stop, 200ms, [] { return false; });
    std::uint64_t before{};
    {
        std::lock_guard inputLock(injection);
        if (stop.stop_requested() || !enabled || !input.inputAvailable() || !clipboard.canConfirmFilePaste()) {
            return {DropDeliveryStatus::Failed, "Wayland paste cancelled"};
        }
        before = clipboard.filePasteConsumptionCounter();
        input.injectKey({hid::LeftCtrl, true, ModLeftCtrl});
        if (!stop.stop_requested()) {
            input.injectKey({hid::V, true, ModLeftCtrl});
            input.injectKey({hid::V, false, ModLeftCtrl});
        }
        input.injectKey({hid::LeftCtrl, false, 0});
    }
    if (clipboard.waitForFilePasteConsumed(before, 800ms, stop) && !stop.stop_requested() && enabled) {
        return {DropDeliveryStatus::FallbackPasteUsed, "Target window accepted pasted files"};
    }
    return {DropDeliveryStatus::Unsupported, "Target window did not accept pasted files"};
}

LinuxSessionKind detectLinuxSessionKind(std::string_view type, std::string_view wayland,
                                        std::string_view x11) noexcept {
    if (type == "wayland" || (type.empty() && !wayland.empty())) {
        return LinuxSessionKind::Wayland;
    }
    if (type == "x11" || !x11.empty()) {
        return LinuxSessionKind::X11;
    }
    return LinuxSessionKind::Unknown;
}

WaylandCrop waylandFrameCrop(int width, int height, WaylandCrop crop, bool subsampled) noexcept {
    if (crop.x < 0 || crop.y < 0 || crop.x >= width || crop.y >= height ||
        crop.width <= 0 || crop.height <= 0) {
        crop = {0, 0, width, height};
    }
    crop.width = std::min(crop.width, width - crop.x);
    crop.height = std::min(crop.height, height - crop.y);
    if (subsampled) {
        // NV12 luma and chroma must start at the same 2x2 sample.
        crop.width -= crop.x & 1;
        crop.height -= crop.y & 1;
        crop.x += crop.x & 1;
        crop.y += crop.y & 1;
    }
    // H.264 requires even output dimensions.
    crop.width &= ~1;
    crop.height &= ~1;
    return crop;
}

std::pair<double, double> waylandPointerPosition(float x, float y, int portalWidth, int portalHeight,
                                                 int streamWidth, int streamHeight, WaylandCrop crop) noexcept {
    const auto scale = [](float coordinate, int span) {
        if (span <= 0 || std::isnan(coordinate)) {
            return 0.0;
        }
        return std::min(static_cast<double>(std::clamp(coordinate, 0.0f, 1.0f)) * span,
                        static_cast<double>(span - 1));
    };
    if (streamWidth <= 0 || streamHeight <= 0) {
        return {scale(x, portalWidth), scale(y, portalHeight)};
    }
    // Crop offsets are in the same pixel space as the negotiated video.
    if (crop.width <= 0 || crop.height <= 0) {
        crop = {0, 0, streamWidth, streamHeight};
    }
    return {crop.x + scale(x, crop.width), crop.y + scale(y, crop.height)};
}

std::pair<double, double> waylandLogicalPosition(double x, double y, int streamWidth, int streamHeight,
                                                int logicalWidth, int logicalHeight) noexcept {
    const auto scale = [](double value, int pixels, int logical) {
        if (logical <= 0) {
            return value;
        }
        const auto position = pixels > 0 ? value * logical / pixels : value;
        return std::clamp(position, 0.0, static_cast<double>(logical - 1));
    };
    return {scale(x, streamWidth, logicalWidth), scale(y, streamHeight, logicalHeight)};
}

std::optional<int> waylandButtonCode(MouseButton button) noexcept {
    switch (button) {
    case MouseButton::Left: return 0x110;
    case MouseButton::Right: return 0x111;
    case MouseButton::Middle: return 0x112;
    case MouseButton::Back: return 0x113;
    case MouseButton::Forward: return 0x114;
    case MouseButton::None: return std::nullopt;
    }
    return std::nullopt;
}

std::optional<int> waylandEvdevKeycode(std::uint16_t usage) noexcept {
    return hidToLinuxEvdev(usage);
}

} // namespace lanremote
