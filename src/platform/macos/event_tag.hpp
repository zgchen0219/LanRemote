#pragma once

#include <CoreGraphics/CoreGraphics.h>
#include <cstdint>
#include <cstdlib>

namespace lanremote::macos {

inline std::int64_t macInjectedEventUserData() {
    static const auto tag = static_cast<std::int64_t>((std::uint64_t{0x4c520000} << 32) | arc4random());
    return tag;
}

inline std::int64_t macDragEventUserData(std::uint16_t sequence) {
    const auto tag = static_cast<std::uint64_t>(macInjectedEventUserData());
    return static_cast<std::int64_t>(tag ^ (static_cast<std::uint64_t>(sequence) << 32));
}

inline bool isMacInjectedEvent(CGEventRef event) {
    const auto tag = static_cast<std::uint64_t>(CGEventGetIntegerValueField(event, kCGEventSourceUserData));
    const auto difference = tag ^ static_cast<std::uint64_t>(macInjectedEventUserData());
    return (difference & ~std::uint64_t{0x0000ffff00000000}) == 0;
}

inline void markMacInjectedEvent(CGEventRef event) {
    CGEventSetIntegerValueField(event, kCGEventSourceUserData, macInjectedEventUserData());
}

} // namespace lanremote::macos
