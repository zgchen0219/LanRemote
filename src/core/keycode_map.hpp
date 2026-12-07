#pragma once

#include "core/types.hpp"
#include <optional>

namespace lanremote {

namespace hid {

enum Usage : std::uint16_t {
    A = 0x04, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9, Digit0,
    Enter, Escape, Backspace, Tab, Space, Minus, Equal, LeftBracket, RightBracket, Backslash,
    NonUsHash, Semicolon, Apostrophe, Grave, Comma, Period, Slash, CapsLock,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
    Right = 0x4f, Left, Down, Up, NonUsBackslash = 0x64,
    LeftCtrl = 0xe0, LeftShift, LeftAlt, LeftMeta, RightCtrl, RightShift, RightAlt, RightMeta
};

} // namespace hid

// USB keyboard modifier byte, with separate left/right bits.
enum KeyModifier : std::uint8_t {
    ModLeftCtrl = 1 << 0, ModLeftShift = 1 << 1, ModLeftAlt = 1 << 2, ModLeftMeta = 1 << 3,
    ModRightCtrl = 1 << 4, ModRightShift = 1 << 5, ModRightAlt = 1 << 6, ModRightMeta = 1 << 7
};

std::optional<std::uint16_t> macosKeyCodeToHid(std::uint16_t code);
std::optional<std::uint16_t> hidToMacosKeyCode(std::uint16_t usage);
std::optional<std::uint16_t> linuxEvdevToHid(std::uint16_t code);
std::optional<std::uint16_t> hidToLinuxEvdev(std::uint16_t usage);
KeyEvent mapOfficeKeyEvent(const KeyEvent& ev, OsType local_os, OsType remote_os, bool smart_cmd_ctrl);

} // namespace lanremote
