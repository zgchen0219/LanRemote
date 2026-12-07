#pragma once

namespace lanremote {

constexpr bool shouldHideLocalCursor(bool enabled, bool has_frame, bool inside_video, bool active) noexcept {
    return enabled && has_frame && inside_video && active;
}

} // namespace lanremote

namespace lanremote {

enum class CursorVisibility { UseLocalDefault, HideLocal, UseRemoteShape };

constexpr CursorVisibility cursorVisibility(bool enabled, bool hasFrame, bool insideVideo, bool active,
                                            bool offload, bool embedded, bool visible) noexcept {
    if (!hasFrame || !insideVideo || !active || !enabled) {
        return CursorVisibility::UseLocalDefault;
    }
    if (offload) {
        return visible ? CursorVisibility::UseRemoteShape : CursorVisibility::HideLocal;
    }
    return embedded ? CursorVisibility::HideLocal : CursorVisibility::UseLocalDefault;
}

} // namespace lanremote
