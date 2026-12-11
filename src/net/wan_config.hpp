#pragma once

#include "signal_protocol.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

struct RecentWanPeer {
    std::string name;
    std::string short_id;
    std::string fingerprint;
    std::string last_lan_host;
    std::uint16_t last_lan_port{17890};
    std::int64_t last_seen{};
};

struct WanConfig {
    bool enabled{false};
    std::string signal_host;
    std::uint16_t signal_port{signal::mainPort};
    std::uint16_t signal_aux_port{signal::auxiliaryPort};
    std::string signal_ipv6_host;
    // Stored only in the 0600 wan_config.json file; never written to logs.
    std::string psk_hex;
    // "trusted_only" (Option A default) or "trusted_or_pin"
    std::string access_policy{"trusted_only"};
    bool bypass_tun_proxy{true};
    bool prevent_sleep_on_wan{false};
    std::vector<RecentWanPeer> recent_wan_peers;
    bool privacy_mode_enabled{true};
    bool ssh_tunnel_enabled{true};
    std::uint16_t ssh_port{22};
};

struct ParsedDeviceCard {
    std::string short_id;
    std::string fingerprint;
    std::string name;
};

class WanConfigStore {
public:
    WanConfigStore();
    explicit WanConfigStore(std::filesystem::path directory);

    const std::filesystem::path& path() const noexcept { return path_; }

    // Safe load: returns defaults if missing, symlinked, wrong permissions, or corrupt JSON.
    WanConfig load() const noexcept;
    // Atomic 0600 save; refuses to follow symlinks.
    void save(const WanConfig& config) const;

    static bool parsePskHex(std::string_view hex, signal::Key& key) noexcept;
    static std::string formatDeviceCard(std::string_view short_id, std::string_view fingerprint_hex,
                                        std::string_view device_name = {});
    static std::optional<ParsedDeviceCard> parseDeviceCard(std::string_view input);

private:
    std::filesystem::path path_;
};

} // namespace lanremote
