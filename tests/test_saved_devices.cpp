#include "net/saved_devices.hpp"
#include "core/protocol.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sys/stat.h>

namespace lanremote {
namespace {

class TempDir {
public:
    TempDir() : path(std::filesystem::temp_directory_path() / ("lanremote-saved-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

constexpr std::string_view kFpA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view kFpB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

TEST(SavedDeviceStore, SavesBothLanAndWanDevicesAndMergesByFingerprint) {
    TempDir tmp;
    SavedDeviceStore store(tmp.path);
    std::vector<SavedDevice> devices;

    // 1. Connect to a LAN-only peer; fingerprint is learned and short_id derived automatically.
    ConnectedPeerRecord lanPeer;
    lanPeer.suggested_name = "192.168.1.20:17890";
    lanPeer.remote_host_name = "Office-Mac";
    lanPeer.os = OsType::MacOS;
    lanPeer.lan_host = "192.168.1.20";
    lanPeer.lan_port = 17890;
    lanPeer.fingerprint = std::string(kFpA);
    lanPeer.via_wan = false;
    lanPeer.connected_at = 1700000100;

    const auto idA = SavedDeviceStore::upsertConnected(devices, lanPeer);
    ASSERT_FALSE(idA.empty());
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices[0].name, "Office-Mac");
    EXPECT_EQ(devices[0].lan_host, "192.168.1.20");
    EXPECT_EQ(devices[0].lan_port, 17890);
    EXPECT_EQ(devices[0].fingerprint, kFpA);
    EXPECT_FALSE(devices[0].short_id.empty());
    EXPECT_EQ(devices[0].last_transport, "lan");
    EXPECT_EQ(devices[0].mode, SavedConnectionMode::Auto);

    // 2. Rename device and pin it; reconnecting over WAN should merge and preserve custom alias + pin + LAN IP.
    EXPECT_TRUE(SavedDeviceStore::rename(devices, idA, "公司主力 Mac"));
    EXPECT_TRUE(SavedDeviceStore::setPinned(devices, idA, true));

    ConnectedPeerRecord wanReconnect;
    wanReconnect.suggested_name = devices[0].short_id;
    wanReconnect.remote_host_name = "Office-Mac";
    wanReconnect.os = OsType::MacOS;
    wanReconnect.short_id = devices[0].short_id;
    wanReconnect.fingerprint = std::string(kFpA);
    wanReconnect.via_wan = true;
    wanReconnect.connected_at = 1700000200;

    const auto mergedId = SavedDeviceStore::upsertConnected(devices, wanReconnect);
    EXPECT_EQ(mergedId, idA);
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices[0].name, "公司主力 Mac");
    EXPECT_TRUE(devices[0].custom_name);
    EXPECT_TRUE(devices[0].pinned);
    EXPECT_EQ(devices[0].lan_host, "192.168.1.20");
    EXPECT_EQ(devices[0].last_transport, "wan");

    // 3. Connect to a second WAN-only peer.
    ConnectedPeerRecord wanOnly;
    wanOnly.suggested_name = "Home-Ubuntu";
    wanOnly.os = OsType::Linux;
    wanOnly.fingerprint = std::string(kFpB);
    wanOnly.via_wan = true;
    wanOnly.connected_at = 1700000500;
    const auto idB = SavedDeviceStore::upsertConnected(devices, wanOnly);
    ASSERT_EQ(devices.size(), 2u);
    // Pinned device A stays ahead of more recent unpinned device B.
    EXPECT_EQ(devices[0].id, idA);
    EXPECT_EQ(devices[1].id, idB);

    // 4. Persist to disk with 0600 permissions and reload.
    store.save(devices);
    struct stat st{};
    ASSERT_EQ(::lstat(store.path().c_str(), &st), 0);
    EXPECT_TRUE(S_ISREG(st.st_mode));
    EXPECT_EQ(st.st_mode & 0777, 0600);

    const auto loaded = store.load();
    ASSERT_EQ(loaded.size(), 2u);
    EXPECT_EQ(loaded[0].id, idA);
    EXPECT_EQ(loaded[0].name, "公司主力 Mac");
    EXPECT_TRUE(loaded[0].pinned);
    EXPECT_EQ(loaded[0].lan_host, "192.168.1.20");
    EXPECT_EQ(loaded[1].id, idB);
    EXPECT_EQ(loaded[1].os, OsType::Linux);
    EXPECT_EQ(loaded[1].last_transport, "wan");
}

TEST(SavedDeviceStore, ImportsLegacyRecentPeersAndEnforcesSymlinkSafety) {
    TempDir tmp;
    SavedDeviceStore store(tmp.path);
    std::vector<SavedDevice> devices;

    std::vector<RecentWanPeer> legacy{
        {"Lab-Linux", SavedDeviceStore::deriveShortId(kFpB), std::string(kFpB), "10.0.0.8", 17890, 1700000000},
    };
    EXPECT_TRUE(SavedDeviceStore::importLegacyRecentPeers(devices, legacy));
    EXPECT_FALSE(SavedDeviceStore::importLegacyRecentPeers(devices, legacy));
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices[0].name, "Lab-Linux");
    EXPECT_EQ(devices[0].lan_host, "10.0.0.8");
    EXPECT_EQ(devices[0].fingerprint, kFpB);

    store.save(devices);
    ASSERT_EQ(::chmod(store.path().c_str(), 0644), 0);
    EXPECT_TRUE(store.load().empty());

    const auto victim = tmp.path / "victim.json";
    {
        std::ofstream out(victim);
        out << "{\"version\":1,\"devices\":[]}\n";
    }
    ASSERT_EQ(::chmod(victim.c_str(), 0600), 0);
    std::filesystem::remove(store.path());
    std::filesystem::create_symlink(victim, store.path());
    EXPECT_TRUE(store.load().empty());
    EXPECT_THROW(store.save(devices), std::runtime_error);
}

TEST(SavedDeviceStore, ManualUpsertAcrossReallocationsAndUpdates) {
    std::vector<SavedDevice> devices;
    std::vector<std::string> ids;
    for (int i = 1; i <= 16; ++i) {
        SavedDevice d;
        d.name = "Node-" + std::to_string(i);
        d.custom_name = true;
        d.lan_host = "192.168.50." + std::to_string(i);
        d.lan_port = 17890;
        const auto id = SavedDeviceStore::upsertManual(devices, std::move(d));
        ASSERT_FALSE(id.empty());
        ids.push_back(id);
    }
    ASSERT_EQ(devices.size(), 16u);
    const auto existing = SavedDeviceStore::findById(devices, ids[3]);
    ASSERT_TRUE(existing.has_value());
    EXPECT_EQ(existing->name, "Node-4");

    SavedDevice edited = *existing;
    edited.name = "Pinned-Node-4";
    edited.pinned = true;
    edited.mode = SavedConnectionMode::LanOnly;
    const auto updatedId = SavedDeviceStore::upsertManual(devices, std::move(edited));
    EXPECT_EQ(updatedId, ids[3]);
    ASSERT_EQ(devices.size(), 16u);
    EXPECT_EQ(devices.front().id, ids[3]);
    EXPECT_EQ(devices.front().name, "Pinned-Node-4");
    EXPECT_EQ(devices.front().mode, SavedConnectionMode::LanOnly);
}

} // namespace
} // namespace lanremote
