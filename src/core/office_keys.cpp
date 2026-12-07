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

bool OfficeKeyTracker::isDeferredModifier(std::uint16_t usage) const noexcept {
    // Let the next chord determine the effective primary modifier. Forwarding
    // standalone Super before a mapped chord can activate the Linux launcher.
    return smart_ &&
        ((local_ == OsType::MacOS && remote_ == OsType::Linux &&
          (usage == hid::LeftMeta || usage == hid::RightMeta)) ||
         (local_ == OsType::Linux && remote_ == OsType::MacOS &&
          (usage == hid::LeftCtrl || usage == hid::RightCtrl)));
}

std::vector<KeyEvent> OfficeKeyTracker::process(KeyEvent physical) {
    std::vector<KeyEvent> output;
    if (!physical.down) {
        release(physical.hid_usage, output);
    } else if (!isDeferredModifier(physical.hid_usage)) {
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

void OfficeKeyTracker::release(std::uint16_t physical, std::vector<KeyEvent>& output) {
    const auto found = pressed_.find(physical);
    if (found == pressed_.end()) {
        return;
    }
    auto up = found->second;
    pressed_.erase(found);
    up.down = false;
    appendEvent(up, output);

    // A key's down/up pair carries the same mask. X11 synthesizes actual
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
