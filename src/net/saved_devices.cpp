#include "net/saved_devices.hpp"

#include "core/protocol.hpp"
#include "net/trust_store.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <span>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace lanremote {
namespace {

constexpr std::size_t maxStoreBytes = 512 * 1024;
constexpr std::size_t maxSavedDevices = 128;

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    int get() const noexcept { return fd_; }

private:
    int fd_;
};

[[noreturn]] void fileError(const char* message) {
    throw std::system_error(errno, std::generic_category(), message);
}

std::string osToString(OsType os) {
    switch (os) {
    case OsType::MacOS: return "macos";
    case OsType::Linux: return "linux";
    case OsType::Unknown: return "unknown";
    }
    return "unknown";
}

OsType parseOsString(std::string_view os) noexcept {
    if (os == "macos") return OsType::MacOS;
    if (os == "linux") return OsType::Linux;
    return OsType::Unknown;
}

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string tryNormalizeFingerprint(std::string_view fp) {
    const auto cleaned = trim(fp);
    if (cleaned.empty()) {
        return {};
    }
    try {
        return normalizeFingerprint(cleaned);
    } catch (...) {
        return {};
    }
}

std::string tryNormalizeShortId(std::string_view id) {
    const auto cleaned = trim(id);
    if (cleaned.empty()) {
        return {};
    }
    signal::ShortId parsed{};
    if (signal::parseShortId(std::span(cleaned.data(), cleaned.size()), parsed)) {
        return signal::formatId(parsed).data();
    }
    return {};
}

std::int64_t currentUnixSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

bool looksLikeEndpointOrId(std::string_view name, const SavedDevice& device) {
    if (name.empty()) return true;
    if (!device.short_id.empty() && name == device.short_id) return true;
    if (!device.fingerprint.empty() && device.fingerprint.starts_with(name)) return true;
    if (!device.lan_host.empty()) {
        const auto ep = device.lan_host + ":" + std::to_string(device.lan_port ? device.lan_port : 17890);
        if (name == device.lan_host || name == ep) return true;
    }
    return false;
}

std::string fallbackDisplayName(const SavedDevice& device) {
    if (!device.lan_host.empty()) {
        const auto port = device.lan_port ? device.lan_port : 17890;
        return port == 17890 ? device.lan_host : (device.lan_host + ":" + std::to_string(port));
    }
    if (!device.short_id.empty()) {
        return device.short_id;
    }
    if (!device.fingerprint.empty()) {
        return device.fingerprint.substr(0, std::min<std::size_t>(12, device.fingerprint.size()));
    }
    return "Remote Device";
}

std::vector<SavedDevice>::iterator findMatchingDevice(std::vector<SavedDevice>& devices,
                                                      std::string_view id,
                                                      std::string_view fp,
                                                      std::string_view short_id,
                                                      std::string_view lan_host,
                                                      std::uint16_t lan_port) {
    if (!id.empty()) {
        auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == id; });
        if (it != devices.end()) return it;
    }
    if (!fp.empty()) {
        auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return !d.fingerprint.empty() && d.fingerprint == fp; });
        if (it != devices.end()) return it;
    }
    if (!short_id.empty()) {
        auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) {
            return !d.short_id.empty() && d.short_id == short_id &&
                   (fp.empty() || d.fingerprint.empty() || d.fingerprint == fp);
        });
        if (it != devices.end()) return it;
    }
    if (!lan_host.empty() && lan_port != 0) {
        auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) {
            return d.lan_host == lan_host && d.lan_port == lan_port &&
                   (fp.empty() || d.fingerprint.empty() || d.fingerprint == fp);
        });
        if (it != devices.end()) return it;
    }
    return devices.end();
}

void deduplicateByFingerprint(std::vector<SavedDevice>& devices, const std::string& keep_id, const std::string& fp) {
    if (fp.empty()) return;
    auto keep = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == keep_id; });
    if (keep == devices.end()) return;
    for (auto it = devices.begin(); it != devices.end();) {
        if (it->id != keep_id && !it->fingerprint.empty() && it->fingerprint == fp) {
            if (!keep->custom_name && it->custom_name && !it->name.empty()) {
                keep->name = it->name;
                keep->custom_name = true;
            }
            if (keep->lan_host.empty() && !it->lan_host.empty()) {
                keep->lan_host = it->lan_host;
                keep->lan_port = it->lan_port;
            }
            if (keep->short_id.empty() && !it->short_id.empty()) {
                keep->short_id = it->short_id;
            }
            if (keep->os == OsType::Unknown && it->os != OsType::Unknown) {
                keep->os = it->os;
            }
            if (keep->ssh_user.empty()) keep->ssh_user = it->ssh_user;
            if (keep->ssh_alias.empty()) keep->ssh_alias = it->ssh_alias;
            if (!keep->auto_privacy_mode && keep->privacy_lock_input && keep->privacy_mute_audio) {
                keep->auto_privacy_mode = it->auto_privacy_mode;
                keep->privacy_lock_input = it->privacy_lock_input;
                keep->privacy_mute_audio = it->privacy_mute_audio;
            }
            keep->pinned = keep->pinned || it->pinned;
            keep->last_connected_at = std::max(keep->last_connected_at, it->last_connected_at);
            it = devices.erase(it);
            keep = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == keep_id; });
        } else {
            ++it;
        }
    }
}

} // namespace

SavedDeviceStore::SavedDeviceStore() : SavedDeviceStore(defaultConfigDirectory()) {}

SavedDeviceStore::SavedDeviceStore(std::filesystem::path directory)
    : path_(std::move(directory) / "saved_devices.json") {}

std::string SavedDeviceStore::modeToString(SavedConnectionMode mode) {
    switch (mode) {
    case SavedConnectionMode::Auto: return "auto";
    case SavedConnectionMode::LanOnly: return "lan";
    case SavedConnectionMode::WanOnly: return "wan";
    }
    return "auto";
}

SavedConnectionMode SavedDeviceStore::parseMode(std::string_view value) noexcept {
    if (value == "lan") return SavedConnectionMode::LanOnly;
    if (value == "wan") return SavedConnectionMode::WanOnly;
    return SavedConnectionMode::Auto;
}

std::string SavedDeviceStore::deriveShortId(std::string_view fingerprint) {
    const auto normalized = tryNormalizeFingerprint(fingerprint);
    if (normalized.empty()) {
        return {};
    }
    signal::Fingerprint parsed{};
    if (!signal::parseFingerprint(std::span(normalized.data(), normalized.size()), parsed)) {
        return {};
    }
    return signal::formatId(signal::shortId(parsed)).data();
}

void SavedDeviceStore::sortDevices(std::vector<SavedDevice>& devices) {
    std::stable_sort(devices.begin(), devices.end(), [](const SavedDevice& a, const SavedDevice& b) {
        if (a.pinned != b.pinned) return a.pinned > b.pinned;
        if (a.last_connected_at != b.last_connected_at) return a.last_connected_at > b.last_connected_at;
        return a.name < b.name;
    });
}

std::vector<SavedDevice> SavedDeviceStore::load() const noexcept {
    std::vector<SavedDevice> devices;
    try {
        const Descriptor input(::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        struct stat status{};
        if (input.get() < 0 || ::fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
            status.st_uid != ::geteuid() || (status.st_mode & 0777) != 0600 ||
            status.st_size < 0 || static_cast<std::uintmax_t>(status.st_size) > maxStoreBytes) {
            return devices;
        }

        std::string contents;
        std::array<char, 4096> buffer{};
        for (;;) {
            const auto count = ::read(input.get(), buffer.data(), buffer.size());
            if (count == 0) break;
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 || static_cast<std::size_t>(count) > maxStoreBytes - contents.size()) {
                return {};
            }
            contents.append(buffer.data(), static_cast<std::size_t>(count));
        }

        const auto doc = nlohmann::json::parse(contents, nullptr, false);
        if (!doc.is_object()) {
            return devices;
        }
        const auto it = doc.find("devices");
        if (it == doc.end() || !it->is_array()) {
            return devices;
        }

        for (const auto& entry : *it) {
            if (!entry.is_object() || devices.size() >= maxSavedDevices) continue;
            SavedDevice device;
            device.id = trim(entry.value("id", std::string{}));
            device.name = trim(entry.value("name", std::string{}));
            device.custom_name = entry.value("custom_name", false);
            device.os = parseOsString(entry.value("os", std::string{"unknown"}));
            device.lan_host = trim(entry.value("lan_host", std::string{}));
            const int port = entry.value("lan_port", 17890);
            device.lan_port = (port > 0 && port <= 65535) ? static_cast<std::uint16_t>(port) : 17890;
            device.fingerprint = tryNormalizeFingerprint(entry.value("fingerprint", std::string{}));
            device.short_id = tryNormalizeShortId(entry.value("short_id", std::string{}));
            if (device.short_id.empty() && !device.fingerprint.empty()) {
                device.short_id = deriveShortId(device.fingerprint);
            }
            if (const auto it = entry.find("auto_privacy_mode"); it != entry.end() && it->is_boolean()) {
                device.auto_privacy_mode = it->get<bool>();
            }
            if (const auto it = entry.find("privacy_lock_input"); it != entry.end() && it->is_boolean()) {
                device.privacy_lock_input = it->get<bool>();
            }
            if (const auto it = entry.find("privacy_mute_audio"); it != entry.end() && it->is_boolean()) {
                device.privacy_mute_audio = it->get<bool>();
            }
            device.ssh_user = entry.value("ssh_user", std::string{});
            device.ssh_alias = entry.value("ssh_alias", std::string{});
            const auto lastTransport = entry.value("last_transport", std::string{});
            if (lastTransport == "lan" || lastTransport == "wan") {
                device.last_transport = lastTransport;
            }
            device.mode = parseMode(entry.value("mode", std::string{"auto"}));
            device.pinned = entry.value("pinned", false);
            device.last_connected_at = entry.value("last_connected_at", std::int64_t{0});

            if (device.lan_host.empty() && device.short_id.empty() && device.fingerprint.empty()) {
                continue;
            }
            if (device.id.empty()) {
                device.id = generateRandomHex(8);
            }
            if (device.name.empty()) {
                device.name = fallbackDisplayName(device);
            }
            devices.push_back(std::move(device));
        }
        sortDevices(devices);
        return devices;
    } catch (...) {
        return {};
    }
}

void SavedDeviceStore::save(const std::vector<SavedDevice>& devices) const {
    const auto parent = path_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }

    struct stat existing{};
    if (::lstat(path_.c_str(), &existing) == 0) {
        if (S_ISLNK(existing.st_mode) || !S_ISREG(existing.st_mode)) {
            throw std::runtime_error("Refusing to write saved_devices.json to a symlink or non-regular file");
        }
    } else if (errno != ENOENT) {
        fileError("Inspect saved_devices.json");
    }

    auto array = nlohmann::json::array();
    const auto limit = std::min(devices.size(), maxSavedDevices);
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& d = devices[i];
        array.push_back({
            {"id", d.id},
            {"name", d.name},
            {"custom_name", d.custom_name},
            {"os", osToString(d.os)},
            {"lan_host", d.lan_host},
            {"lan_port", d.lan_port},
            {"short_id", d.short_id},
            {"fingerprint", d.fingerprint},
            {"last_transport", d.last_transport},
            {"auto_privacy_mode", d.auto_privacy_mode},
            {"privacy_lock_input", d.privacy_lock_input},
            {"privacy_mute_audio", d.privacy_mute_audio},
            {"ssh_user", d.ssh_user},
            {"ssh_alias", d.ssh_alias},
            {"mode", modeToString(d.mode)},
            {"pinned", d.pinned},
            {"last_connected_at", d.last_connected_at},
        });
    }

    nlohmann::json doc{
        {"version", 1},
        {"devices", std::move(array)},
    };
    const std::string contents = doc.dump(2) + '\n';

    const auto pattern = path_.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const Descriptor output(::mkstemp(temporary.data()));
    if (output.get() < 0) {
        fileError("Create saved_devices temporary file");
    }

    try {
        if (::fchmod(output.get(), 0600) != 0) {
            fileError("Set saved_devices file mode");
        }
        std::size_t offset = 0;
        while (offset < contents.size()) {
            const auto count = ::write(output.get(), contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) fileError("Write saved_devices");
            offset += static_cast<std::size_t>(count);
        }
        if (::fsync(output.get()) != 0) {
            fileError("Flush saved_devices");
        }
        if (::rename(temporary.data(), path_.c_str()) != 0) {
            fileError("Publish saved_devices");
        }
    } catch (...) {
        ::unlink(temporary.data());
        throw;
    }
}

std::string SavedDeviceStore::upsertConnected(std::vector<SavedDevice>& devices,
                                              const ConnectedPeerRecord& record) {
    const auto fp = tryNormalizeFingerprint(record.fingerprint);
    auto shortId = tryNormalizeShortId(record.short_id);
    if (shortId.empty() && !fp.empty()) {
        shortId = deriveShortId(fp);
    }
    const auto lanHost = trim(record.lan_host);
    const auto lanPort = record.lan_port ? record.lan_port : std::uint16_t{17890};
    if (fp.empty() && shortId.empty() && lanHost.empty()) {
        return {};
    }

    auto found = findMatchingDevice(devices, record.device_id, fp, shortId, lanHost, lanPort);
    const bool isNew = found == devices.end();
    SavedDevice device = isNew ? SavedDevice{} : *found;
    if (isNew) {
        device.id = generateRandomHex(8);
        device.mode = SavedConnectionMode::Auto;
    }

    if (!fp.empty()) device.fingerprint = fp;
    if (!shortId.empty()) device.short_id = shortId;
    if (!lanHost.empty()) {
        device.lan_host = lanHost;
        device.lan_port = lanPort;
    }
    if (record.os != OsType::Unknown) {
        device.os = record.os;
    }
    device.last_transport = record.via_wan ? "wan" : "lan";
    device.last_connected_at = record.connected_at ? record.connected_at : currentUnixSeconds();

    const auto hostName = trim(record.remote_host_name);
    const auto suggested = trim(record.suggested_name);
    if (!device.custom_name) {
        if (!hostName.empty() && !looksLikeEndpointOrId(hostName, device)) {
            device.name = hostName;
        } else if (!suggested.empty() && (!looksLikeEndpointOrId(suggested, device) || device.name.empty() ||
                                          looksLikeEndpointOrId(device.name, device))) {
            device.name = suggested;
        } else if (device.name.empty()) {
            device.name = fallbackDisplayName(device);
        }
    }

    const std::string resultId = device.id;
    if (isNew) {
        devices.push_back(std::move(device));
    } else {
        *found = std::move(device);
    }

    deduplicateByFingerprint(devices, resultId, fp);
    sortDevices(devices);
    if (devices.size() > maxSavedDevices) {
        devices.resize(maxSavedDevices);
    }
    return resultId;
}

std::string SavedDeviceStore::upsertManual(std::vector<SavedDevice>& devices, SavedDevice device) {
    device.name = trim(device.name);
    device.lan_host = trim(device.lan_host);
    if (device.lan_port == 0) device.lan_port = 17890;
    device.fingerprint = tryNormalizeFingerprint(device.fingerprint);
    device.short_id = tryNormalizeShortId(device.short_id);
    if (device.short_id.empty() && !device.fingerprint.empty()) {
        device.short_id = deriveShortId(device.fingerprint);
    }
    if (device.lan_host.empty() && device.short_id.empty() && device.fingerprint.empty()) {
        return {};
    }
    if (device.name.empty()) {
        device.name = fallbackDisplayName(device);
        device.custom_name = false;
    }

    auto found = findMatchingDevice(devices, device.id, device.fingerprint, device.short_id,
                                    device.lan_host, device.lan_port);
    std::string id;
    std::string fp = device.fingerprint;
    if (found != devices.end()) {
        device.id = found->id;
        if (device.os == OsType::Unknown) device.os = found->os;
        device.auto_privacy_mode = found->auto_privacy_mode;
        device.privacy_lock_input = found->privacy_lock_input;
        device.privacy_mute_audio = found->privacy_mute_audio;
        if (device.ssh_user.empty()) device.ssh_user = found->ssh_user;
        if (device.ssh_alias.empty()) device.ssh_alias = found->ssh_alias;
        if (device.last_transport.empty()) device.last_transport = found->last_transport;
        if (device.last_connected_at == 0) device.last_connected_at = found->last_connected_at;
        id = device.id;
        *found = std::move(device);
    } else {
        if (device.id.empty()) device.id = generateRandomHex(8);
        id = device.id;
        devices.push_back(std::move(device));
    }

    deduplicateByFingerprint(devices, id, fp);
    sortDevices(devices);
    if (devices.size() > maxSavedDevices) {
        devices.resize(maxSavedDevices);
    }
    return id;
}

bool SavedDeviceStore::importLegacyRecentPeers(std::vector<SavedDevice>& devices,
                                               const std::vector<RecentWanPeer>& peers) {
    bool changed = false;
    for (const auto& peer : peers) {
        const auto fp = tryNormalizeFingerprint(peer.fingerprint);
        auto shortId = tryNormalizeShortId(peer.short_id);
        if (shortId.empty() && !fp.empty()) shortId = deriveShortId(fp);
        const auto lanHost = trim(peer.last_lan_host);
        if (fp.empty() && shortId.empty() && lanHost.empty()) continue;

        auto existing = findMatchingDevice(devices, {}, fp, shortId, lanHost, peer.last_lan_port);
        if (existing == devices.end()) {
            SavedDevice d;
            d.id = generateRandomHex(8);
            d.fingerprint = fp;
            d.short_id = shortId;
            d.lan_host = lanHost;
            d.lan_port = peer.last_lan_port ? peer.last_lan_port : 17890;
            d.name = trim(peer.name);
            if (d.name.empty()) d.name = fallbackDisplayName(d);
            d.last_transport = !shortId.empty() || !fp.empty() ? "wan" : "lan";
            d.mode = SavedConnectionMode::Auto;
            d.last_connected_at = peer.last_seen;
            devices.push_back(std::move(d));
            changed = true;
        } else {
            if (existing->fingerprint.empty() && !fp.empty()) {
                existing->fingerprint = fp;
                changed = true;
            }
            if (existing->short_id.empty() && !shortId.empty()) {
                existing->short_id = shortId;
                changed = true;
            }
            if (existing->lan_host.empty() && !lanHost.empty()) {
                existing->lan_host = lanHost;
                existing->lan_port = peer.last_lan_port ? peer.last_lan_port : 17890;
                changed = true;
            }
        }
    }
    if (changed) {
        sortDevices(devices);
    }
    return changed;
}

bool SavedDeviceStore::removeById(std::vector<SavedDevice>& devices, std::string_view id) {
    const auto before = devices.size();
    std::erase_if(devices, [&](const SavedDevice& d) { return d.id == id; });
    return devices.size() != before;
}

bool SavedDeviceStore::setPinned(std::vector<SavedDevice>& devices, std::string_view id, bool pinned) {
    auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == id; });
    if (it == devices.end()) return false;
    it->pinned = pinned;
    sortDevices(devices);
    return true;
}

bool SavedDeviceStore::setMode(std::vector<SavedDevice>& devices, std::string_view id, SavedConnectionMode mode) {
    auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == id; });
    if (it == devices.end()) return false;
    it->mode = mode;
    return true;
}

bool SavedDeviceStore::rename(std::vector<SavedDevice>& devices, std::string_view id, std::string new_name) {
    auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == id; });
    if (it == devices.end()) return false;
    const auto cleaned = trim(new_name);
    if (cleaned.empty()) return false;
    it->name = cleaned;
    it->custom_name = true;
    return true;
}

std::optional<SavedDevice> SavedDeviceStore::findById(const std::vector<SavedDevice>& devices,
                                                      std::string_view id) {
    auto it = std::ranges::find_if(devices, [&](const SavedDevice& d) { return d.id == id; });
    if (it == devices.end()) return std::nullopt;
    return *it;
}

} // namespace lanremote
