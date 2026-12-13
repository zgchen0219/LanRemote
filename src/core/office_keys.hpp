#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace lanremote {

// Converts and records each forwarded physical key on the Viewer input thread.
class OfficeKeyTracker {
public:
    OfficeKeyTracker() = default;
    OfficeKeyTracker(OsType local, OsType remote, bool smart);

    std::vector<KeyEvent> process(KeyEvent physical);
    std::vector<KeyEvent> reconcileModifiers(std::uint8_t actual,
                                             std::optional<std::uint16_t> ignoreUsage = std::nullopt);
    std::vector<KeyEvent> releaseAll();
    std::vector<KeyEvent> configure(OsType local, OsType remote, bool smart);

private:
    void release(std::uint16_t physical, std::vector<KeyEvent>& output, bool reconcile = false);
    void appendEvent(KeyEvent event, std::vector<KeyEvent>& output);
    std::uint8_t deferredModifierMask() const noexcept;
    bool isDeferredModifier(std::uint16_t usage) const noexcept;

    OsType local_{OsType::Unknown};
    OsType remote_{OsType::Unknown};
    bool smart_{};
    std::uint8_t effectiveModifiers_{};
    std::map<std::uint16_t, KeyEvent> pressed_;
};

} // namespace lanremote
