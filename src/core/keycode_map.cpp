#include "core/keycode_map.hpp"

#include <algorithm>
#include <array>

namespace lanremote {
namespace {

struct KeyCodes {
    hid::Usage usage;
    std::uint16_t macos;
    std::uint16_t evdev;
};

// Apple virtual key codes and Linux input-event-codes.h (physical keys).
constexpr KeyCodes keyCodes[] = {
    {hid::A, 0, 30}, {hid::B, 11, 48}, {hid::C, 8, 46}, {hid::D, 2, 32},
    {hid::E, 14, 18}, {hid::F, 3, 33}, {hid::G, 5, 34}, {hid::H, 4, 35},
    {hid::I, 34, 23}, {hid::J, 38, 36}, {hid::K, 40, 37}, {hid::L, 37, 38},
    {hid::M, 46, 50}, {hid::N, 45, 49}, {hid::O, 31, 24}, {hid::P, 35, 25},
    {hid::Q, 12, 16}, {hid::R, 15, 19}, {hid::S, 1, 31}, {hid::T, 17, 20},
    {hid::U, 32, 22}, {hid::V, 9, 47}, {hid::W, 13, 17}, {hid::X, 7, 45},
    {hid::Y, 16, 21}, {hid::Z, 6, 44},
    {hid::Digit1, 18, 2}, {hid::Digit2, 19, 3}, {hid::Digit3, 20, 4},
    {hid::Digit4, 21, 5}, {hid::Digit5, 23, 6}, {hid::Digit6, 22, 7},
    {hid::Digit7, 26, 8}, {hid::Digit8, 28, 9}, {hid::Digit9, 25, 10}, {hid::Digit0, 29, 11},
    {hid::Enter, 36, 28}, {hid::Escape, 53, 1}, {hid::Backspace, 51, 14},
    {hid::Tab, 48, 15}, {hid::Space, 49, 57}, {hid::Minus, 27, 12}, {hid::Equal, 24, 13},
    {hid::LeftBracket, 33, 26}, {hid::RightBracket, 30, 27}, {hid::Backslash, 42, 43},
    {hid::Semicolon, 41, 39}, {hid::Apostrophe, 39, 40}, {hid::Grave, 50, 41},
    {hid::Comma, 43, 51}, {hid::Period, 47, 52}, {hid::Slash, 44, 53}, {hid::CapsLock, 57, 58},
    {hid::NonUsBackslash, 10, 86},
    {hid::F1, 122, 59}, {hid::F2, 120, 60}, {hid::F3, 99, 61}, {hid::F4, 118, 62},
    {hid::F5, 96, 63}, {hid::F6, 97, 64}, {hid::F7, 98, 65}, {hid::F8, 100, 66},
    {hid::F9, 101, 67}, {hid::F10, 109, 68}, {hid::F11, 103, 87}, {hid::F12, 111, 88},
    {hid::Right, 124, 106}, {hid::Left, 123, 105}, {hid::Down, 125, 108}, {hid::Up, 126, 103},
    {hid::LeftCtrl, 59, 29}, {hid::LeftShift, 56, 42}, {hid::LeftAlt, 58, 56}, {hid::LeftMeta, 55, 125},
    {hid::RightCtrl, 62, 97}, {hid::RightShift, 60, 54}, {hid::RightAlt, 61, 100}, {hid::RightMeta, 54, 126}
};

template<class Input, class Output>
std::optional<std::uint16_t> lookup(std::uint16_t code, Input input, Output output) {
    const auto match = std::ranges::find(keyCodes, code, input);
    if (match == std::end(keyCodes)) {
        return std::nullopt;
    }
    return match->*output;
}

} // namespace

std::optional<std::uint16_t> macosKeyCodeToHid(std::uint16_t code) {
    return lookup(code, &KeyCodes::macos, &KeyCodes::usage);
}

std::optional<std::uint16_t> hidToMacosKeyCode(std::uint16_t usage) {
    return lookup(usage, &KeyCodes::usage, &KeyCodes::macos);
}

std::optional<std::uint16_t> linuxEvdevToHid(std::uint16_t code) {
    return lookup(code, &KeyCodes::evdev, &KeyCodes::usage);
}

std::optional<std::uint16_t> hidToLinuxEvdev(std::uint16_t usage) {
    return lookup(usage, &KeyCodes::usage, &KeyCodes::evdev);
}

KeyEvent mapOfficeKeyEvent(const KeyEvent& ev, OsType local_os, OsType remote_os, bool smart_cmd_ctrl) {
    constexpr std::array shortcuts{hid::C, hid::V, hid::X, hid::A, hid::Z, hid::Y, hid::S,
                                   hid::F, hid::W, hid::T, hid::N, hid::P, hid::R};
    const bool toLinux = local_os == OsType::MacOS && remote_os == OsType::Linux;
    const bool toMac = local_os == OsType::Linux && remote_os == OsType::MacOS;
    if (!smart_cmd_ctrl || (!toLinux && !toMac) ||
        std::ranges::find(shortcuts, ev.hid_usage) == shortcuts.end()) {
        return ev;
    }
    constexpr auto ctrl = ModLeftCtrl | ModRightCtrl;
    constexpr auto meta = ModLeftMeta | ModRightMeta;
    auto result = ev;
    if (toLinux) {
        result.modifiers = (ev.modifiers & ~meta) | ((ev.modifiers & meta) >> 3);
    } else {
        result.modifiers = (ev.modifiers & ~ctrl) | ((ev.modifiers & ctrl) << 3);
    }
    return result;
}

} // namespace lanremote
