#pragma once

#include "core/types.hpp"
#include "net/wan_config.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

enum class SavedConnectionMode {
    Auto,
    LanOnly,
    WanOnly,
};

struct SavedDevice {
    std::string id;
    std::string name;
    bool custom_name{false};
    OsType os{OsType::Unknown};
    std::string lan_host;
    std::uint16_t lan_port{17890};
    std::string short_id;
    std::string fingerprint;
    // "lan" or "wan" (empty if manually added before any connection)
    std::string last_transport;
    SavedConnectionMode mode{SavedConnectionMode::Auto};
    bool pinned{false};
    std::int64_t last_connected_at{0};
    std::string ssh_user;
    bool auto_privacy_mode{false};
    bool privacy_lock_input{true};
    bool privacy_mute_audio{true};
    std::string ssh_alias;
};

struct ConnectedPeerRecord {
    std::string device_id;
    std::string suggested_name;
    std::string remote_host_name;
    OsType os{OsType::Unknown};
    std::string lan_host;
    std::uint16_t lan_port{0};
    std::string short_id;
    std::string fingerprint;
    bool via_wan{false};
    std::int64_t connected_at{0};
};

class SavedDeviceStore {
public:
    SavedDeviceStore();
    explicit SavedDeviceStore(std::filesystem::path directory);

    const std::filesystem::path& path() const noexcept { return path_; }

    // Safe load: returns empty list if missing, symlinked, wrong permissions, or corrupt JSON.
    std::vector<SavedDevice> load() const noexcept;
    // Atomic 0600 save; refuses to follow symlinks.
    void save(const std::vector<SavedDevice>& devices) const;

    static std::string modeToString(SavedConnectionMode mode);
    static SavedConnectionMode parseMode(std::string_view value) noexcept;
    static std::string deriveShortId(std::string_view fingerprint);
    static void sortDevices(std::vector<SavedDevice>& devices);

    // Upserts a connected peer, merging by id / fingerprint / short_id / lan endpoint.
    // Returns the resulting device id.
    static std::string upsertConnected(std::vector<SavedDevice>& devices, const ConnectedPeerRecord& record);

    // Adds or updates a manually edited device entry. Returns the device id.
    static std::string upsertManual(std::vector<SavedDevice>& devices, SavedDevice device);

    // Imports legacy WanConfig::recent_wan_peers without duplicating existing entries.
    // Returns true if any device was added or enriched.
    static bool importLegacyRecentPeers(std::vector<SavedDevice>& devices,
                                        const std::vector<RecentWanPeer>& peers);

    static bool removeById(std::vector<SavedDevice>& devices, std::string_view id);
    static bool setPinned(std::vector<SavedDevice>& devices, std::string_view id, bool pinned);
    static bool setMode(std::vector<SavedDevice>& devices, std::string_view id, SavedConnectionMode mode);
    static bool rename(std::vector<SavedDevice>& devices, std::string_view id, std::string new_name);
    static std::optional<SavedDevice> findById(const std::vector<SavedDevice>& devices, std::string_view id);

private:
    std::filesystem::path path_;
};

} // namespace lanremote
