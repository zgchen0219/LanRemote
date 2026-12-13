#include "core/office_keys.hpp"

#include "core/keycode_map.hpp"

namespace lanremote {
namespace {

std::uint8_t modifierBit(std::uint16_t usage) {
    if (usage < hid::LeftCtrl || usage > hid::RightMeta) {
        return 0;
    }
    return static_cast<std::uint8_t>(1u << (usage - hid::LeftCtrl));
}

} // namespace

OfficeKeyTracker::OfficeKeyTracker(OsType local, OsType remote, bool smart)
    : local_(local), remote_(remote), smart_(smart) {}

std::vector<KeyEvent> OfficeKeyTracker::configure(OsType local, OsType remote, bool smart) {
    if (local == local_ && remote == remote_ && smart == smart_) {
        return {};
    }
    auto releases = releaseAll();
    local_ = local;
    remote_ = remote;
    smart_ = smart;
    return releases;
}

std::uint8_t OfficeKeyTracker::deferredModifierMask() const noexcept {
    if (!smart_) return 0;
    if (local_ == OsType::MacOS && remote_ == OsType::Linux) return ModLeftMeta | ModRightMeta;
    if (local_ == OsType::Linux && remote_ == OsType::MacOS) return ModLeftCtrl | ModRightCtrl;
    return 0;
}

bool OfficeKeyTracker::isDeferredModifier(std::uint16_t usage) const noexcept {
    return (modifierBit(usage) & deferredModifierMask()) != 0;
}

std::vector<KeyEvent> OfficeKeyTracker::reconcileModifiers(std::uint8_t actual,
                                                          std::optional<std::uint16_t> ignoreUsage) {
    std::vector<KeyEvent> output;
    if (ignoreUsage) actual |= modifierBit(*ignoreUsage);
    for (std::uint16_t usage = hid::LeftCtrl; usage <= hid::RightMeta; ++usage) {
        if (!(actual & modifierBit(usage)) && pressed_.contains(usage)) {
            release(usage, output, true);
        }
    }
    // Mapped chords can own a virtual Ctrl/Meta until the ordinary key goes up.
    for (const auto& [usage, key] : pressed_) {
        if (!modifierBit(usage)) actual |= key.modifiers;
    }
    for (std::uint16_t usage = hid::LeftCtrl; usage <= hid::RightMeta; ++usage) {
        const auto bit = modifierBit(usage);
        if ((effectiveModifiers_ & ~actual & bit) != 0) {
            appendEvent({usage, false, static_cast<std::uint8_t>(effectiveModifiers_ & ~bit)}, output);
        }
    }
    return output;
}

std::vector<KeyEvent> OfficeKeyTracker::process(KeyEvent physical) {
    std::vector<KeyEvent> output;
    if (!physical.down) {
        release(physical.hid_usage, output);
    } else if (!isDeferredModifier(physical.hid_usage)) {
        // A global shortcut may consume the ordinary key and all later key-ups.
        if (modifierBit(physical.hid_usage)) {
            physical.modifiers = static_cast<std::uint8_t>(physical.modifiers & ~deferredModifierMask());
        }
        const auto mapped = mapOfficeKeyEvent(physical, local_, remote_, smart_);
        const auto existing = pressed_.try_emplace(physical.hid_usage, mapped).first;
        appendEvent(existing->second, output);
    }
    return output;
}

std::vector<KeyEvent> OfficeKeyTracker::releaseAll() {
    std::vector<KeyEvent> output;
    while (!pressed_.empty()) {
        // HID modifier usages are greater than all ordinary usages in the
        // supported keyboard map. Ordinary keys must release before modifiers.
        release(pressed_.begin()->first, output);
    }
    return output;
}

void OfficeKeyTracker::release(std::uint16_t physical, std::vector<KeyEvent>& output, bool reconcile) {
    const auto found = pressed_.find(physical);
    if (found == pressed_.end()) {
        return;
    }
    auto up = found->second;
    pressed_.erase(found);
    // A modifier's original mask may now include released keys or omit newer ones.
    if (const auto bit = modifierBit(physical)) {
        up.modifiers = static_cast<std::uint8_t>(reconcile ? effectiveModifiers_ & ~bit : effectiveModifiers_ | bit);
    }
    up.down = false;
    appendEvent(up, output);

    // An ordinary key's down/up pair carries the same mask. X11 synthesizes actual
    // modifier presses from that mask, so release any it leaves with no owner.
    std::uint8_t owned{};
    for (const auto& [usage, held] : pressed_) {
        const auto bit = modifierBit(held.hid_usage);
        owned = static_cast<std::uint8_t>(owned | (bit == 0 ? held.modifiers : bit));
    }
    const auto stale = static_cast<std::uint8_t>(effectiveModifiers_ & ~owned);
    for (unsigned index = 0; index < 8; ++index) {
        const auto bit = static_cast<std::uint8_t>(1u << index);
        if ((stale & bit) != 0) {
            appendEvent({static_cast<std::uint16_t>(hid::LeftCtrl + index), false,
                  static_cast<std::uint8_t>(effectiveModifiers_ & ~bit)}, output);
        }
    }
}

void OfficeKeyTracker::appendEvent(KeyEvent event, std::vector<KeyEvent>& output) {
    const auto bit = modifierBit(event.hid_usage);
    effectiveModifiers_ = static_cast<std::uint8_t>(
        event.down ? event.modifiers | bit : event.modifiers & ~bit);
    output.push_back(event);
}

} // namespace lanremote
