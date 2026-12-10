#pragma once

#include "core/frame_buffer.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace lanremote {

enum class OsType { MacOS, Linux, Unknown };
enum class ChannelType { Control, Media, Bulk };
enum class PixelFormat { NV12, YUV420P, BGRA };
enum class ColorMatrix { Unknown, Bt601, Bt709 };
enum class MouseEventKind : std::uint8_t { Move, ButtonDown, ButtonUp, Scroll };
enum class MouseButton : std::uint8_t { None, Left, Right, Middle, Back, Forward };

struct DisplayInfo {
    std::uint32_t id{};
    std::string name;
    int width{};
    int height{};
    float scale_factor{1};
    bool is_primary{};
};

struct DeviceInfo {
    std::string device_name;
    std::string host;
    std::uint16_t port{};
    OsType os{OsType::Unknown};
    std::string fingerprint_prefix;
};

// Planes are tightly packed in FFmpeg order: BGRA, Y + UV, or Y + U + V.
struct RawVideoFrame {
    std::int64_t pts_us{};
    int width{};
    int height{};
    PixelFormat format{PixelFormat::BGRA};
    FrameBytes data;
    ColorMatrix color_matrix{ColorMatrix::Unknown};
    // An internal FFmpeg VAAPI NV12 surface. Valid only with empty CPU data.
    std::shared_ptr<void> vaapi_nv12{};
    // Retained macOS NV12 CVPixelBuffer. The CPU planes may be empty.
    std::shared_ptr<void> macos_pixel_buffer{};
};

struct EncodedVideoPacket {
    std::int64_t pts_us{};
    bool is_keyframe{};
    int width{};
    int height{};
    std::string codec{"h264"};
    std::vector<std::uint8_t> data;
    bool operator==(const EncodedVideoPacket&) const = default;
};

inline constexpr int maxCursorDimension = 256;

struct CursorShape {
    bool visible{true};
    std::uint64_t shape_id{};
    int width{};
    int height{};
    int hotspot_x{};
    int hotspot_y{};
    float scale_factor{1.0f};
    std::vector<std::uint8_t> rgba{};
    bool operator==(const CursorShape&) const = default;
};

struct MouseEvent {
    std::uint32_t display_id{};
    MouseEventKind event_kind{};
    float norm_x{};
    float norm_y{};
    MouseButton button{};
    float delta_x{};
    float delta_y{};
    bool is_pixel_scroll{};
    bool operator==(const MouseEvent&) const = default;
};

struct KeyEvent {
    std::uint16_t hid_usage{};
    bool down{};
    std::uint8_t modifiers{};
    bool operator==(const KeyEvent&) const = default;
};

} // namespace lanremote
