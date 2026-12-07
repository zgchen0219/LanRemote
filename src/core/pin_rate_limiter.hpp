#pragma once

#include <algorithm>
#include <chrono>
#include <functional>
#include <list>
#include <string>
#include <string_view>
#include <utility>

namespace lanremote {

// Callers serialize the allow/check/record sequence with access to the current PIN.
class PinRateLimiter {
public:
    using Clock = std::chrono::steady_clock;
    using Now = std::function<Clock::time_point()>;
    static constexpr std::size_t capacity = 64;

    struct Failure {
        bool rotate_pin{};
    };

    explicit PinRateLimiter(Now now = Clock::now) : now_(std::move(now)) {}

    bool allows(std::string_view fingerprint, std::string_view remote_ip) {
        const auto now = now_();
        const bool fingerprint_allowed = allows(Key::Fingerprint, fingerprint, now);
        const bool ip_allowed = allows(Key::Address, remote_ip, now);
        return fingerprint_allowed && ip_allowed;
    }

    Failure recordFailure(std::string_view fingerprint, std::string_view remote_ip) {
        using namespace std::chrono_literals;
        const auto now = now_();
        auto* device = touch(Key::Fingerprint, fingerprint, now, true);
        auto* address = touch(Key::Address, remote_ip, now, !remote_ip.empty());
        if (!allowed(device, now) || !allowed(address, now)) {
            return {};
        }
        const bool device_limit = fail(device, now);
        const bool address_limit = fail(address, now);
        const bool rotate = device_limit || address_limit;
        if (rotate) {
            for (auto* entry : {device, address}) {
                if (entry) {
                    entry->failures = 5;
                    entry->until = now + 300s;
                }
            }
        }
        return {rotate};
    }

    void recordSuccess(std::string_view fingerprint) {
        std::erase_if(entries_, [&](const Entry& entry) {
            return entry.key == Key::Fingerprint && entry.value == fingerprint;
        });
    }

    std::size_t size() const noexcept { return entries_.size(); }

private:
    enum class Key { Fingerprint, Address };

    struct Entry {
        Key key;
        std::string value;
        unsigned failures{};
        Clock::time_point until{};
    };

    static bool allowed(const Entry* entry, Clock::time_point now) {
        return !entry || now >= entry->until;
    }

    static bool fail(Entry* entry, Clock::time_point now) {
        using namespace std::chrono_literals;
        if (!entry) return false;
        ++entry->failures;
        if (entry->failures == 3) entry->until = now + 5s;
        if (entry->failures == 4) entry->until = now + 15s;
        return entry->failures == 5;
    }

    Entry* touch(Key key, std::string_view value, Clock::time_point now, bool create) {
        const auto found = std::ranges::find_if(entries_, [&](const Entry& entry) {
            return entry.key == key && entry.value == value;
        });
        if (found == entries_.end()) {
            if (!create) return nullptr;
            if (entries_.size() == capacity) entries_.pop_back();
            entries_.push_front({key, std::string(value), 0, now});
        } else {
            entries_.splice(entries_.begin(), entries_, found);
        }
        auto& entry = entries_.front();
        if (entry.failures == 5 && now >= entry.until) {
            entry.failures = 0;
        }
        return &entry;
    }

    bool allows(Key key, std::string_view value, Clock::time_point now) {
        return allowed(touch(key, value, now, false), now);
    }

    Now now_;
    std::list<Entry> entries_;
};

} // namespace lanremote
