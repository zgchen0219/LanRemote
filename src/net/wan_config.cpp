#include "net/wan_config.hpp"

#include "net/trust_store.hpp"

#include <openssl/crypto.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace lanremote {
namespace {

constexpr std::size_t maxConfigBytes = 256 * 1024;
constexpr std::size_t maxRecentPeers = 32;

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

int hexNibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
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

std::string urlEncode(std::string_view input) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size());
    for (const unsigned char ch : input) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 0x0f]);
        }
    }
    return out;
}

std::string urlDecode(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexNibble(input[i + 1]);
            const int lo = hexNibble(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (input[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string sanitizePolicy(std::string_view policy) {
    return policy == "trusted_or_pin" ? "trusted_or_pin" : "trusted_only";
}

} // namespace

WanConfigStore::WanConfigStore() : WanConfigStore(defaultConfigDirectory()) {}

WanConfigStore::WanConfigStore(std::filesystem::path directory)
    : path_(std::move(directory) / "wan_config.json") {}

WanConfig WanConfigStore::load() const noexcept {
    WanConfig defaults;
    try {
        const Descriptor input(::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        struct stat status{};
        if (input.get() < 0 || ::fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
            status.st_uid != ::geteuid() || (status.st_mode & 0777) != 0600 ||
            status.st_size < 0 || static_cast<std::uintmax_t>(status.st_size) > maxConfigBytes) {
            return defaults;
        }

        std::string contents;
        std::array<char, 4096> buffer{};
        for (;;) {
            const auto count = ::read(input.get(), buffer.data(), buffer.size());
            if (count == 0) break;
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 || static_cast<std::size_t>(count) > maxConfigBytes - contents.size()) {
                return defaults;
            }
            contents.append(buffer.data(), static_cast<std::size_t>(count));
        }

        const auto doc = nlohmann::json::parse(contents, nullptr, false);
        OPENSSL_cleanse(contents.data(), contents.size());
        if (!doc.is_object()) {
            return defaults;
        }

        WanConfig config;
        config.enabled = doc.value("enabled", false);
        config.signal_host = doc.value("signal_host", std::string{});
        const int port = doc.value("signal_port", static_cast<int>(signal::mainPort));
        if (port > 0 && port <= 65535) config.signal_port = static_cast<std::uint16_t>(port);
        const int aux = doc.value("signal_aux_port", static_cast<int>(signal::auxiliaryPort));
        if (aux > 0 && aux <= 65535) config.signal_aux_port = static_cast<std::uint16_t>(aux);
        config.signal_ipv6_host = doc.value("signal_ipv6_host", std::string{});
        config.psk_hex = doc.value("psk_hex", std::string{});
        config.access_policy = sanitizePolicy(doc.value("access_policy", std::string{"trusted_only"}));
        config.bypass_tun_proxy = doc.value("bypass_tun_proxy", true);
        if (const auto it = doc.find("privacy_mode_enabled"); it != doc.end() && it->is_boolean()) {
            config.privacy_mode_enabled = it->get<bool>();
        }
        if (const auto it = doc.find("ssh_tunnel_enabled"); it != doc.end() && it->is_boolean()) {
            config.ssh_tunnel_enabled = it->get<bool>();
        }
        if (const auto it = doc.find("ssh_port"); it != doc.end() && it->is_number_integer()) {
            if (*it >= 1 && *it <= 65535) config.ssh_port = it->get<std::uint16_t>();
        }
        config.prevent_sleep_on_wan = doc.value("prevent_sleep_on_wan", false);

        if (const auto it = doc.find("recent_wan_peers"); it != doc.end() && it->is_array()) {
            for (const auto& entry : *it) {
                if (!entry.is_object() || config.recent_wan_peers.size() >= maxRecentPeers) continue;
                RecentWanPeer peer;
                peer.name = entry.value("name", std::string{});
                peer.short_id = entry.value("short_id", std::string{});
                peer.fingerprint = entry.value("fingerprint", std::string{});
                peer.last_lan_host = entry.value("last_lan_host", std::string{});
                const int lanPort = entry.value("last_lan_port", 17890);
                if (lanPort > 0 && lanPort <= 65535) peer.last_lan_port = static_cast<std::uint16_t>(lanPort);
                peer.last_seen = entry.value("last_seen", std::int64_t{0});
                if (!peer.short_id.empty() || !peer.fingerprint.empty()) {
                    config.recent_wan_peers.push_back(std::move(peer));
                }
            }
        }
        return config;
    } catch (...) {
        return defaults;
    }
}

void WanConfigStore::save(const WanConfig& config) const {
    const auto parent = path_.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent);
    }

    struct stat existing{};
    if (::lstat(path_.c_str(), &existing) == 0) {
        if (S_ISLNK(existing.st_mode) || !S_ISREG(existing.st_mode)) {
            throw std::runtime_error("Refusing to write wan_config.json to a symlink or non-regular file");
        }
    } else if (errno != ENOENT) {
        fileError("Inspect wan_config.json");
    }

    auto peers = nlohmann::json::array();
    const auto limit = std::min(config.recent_wan_peers.size(), maxRecentPeers);
    for (std::size_t i = 0; i < limit; ++i) {
        const auto& peer = config.recent_wan_peers[i];
        peers.push_back({
            {"name", peer.name},
            {"short_id", peer.short_id},
            {"fingerprint", peer.fingerprint},
            {"last_lan_host", peer.last_lan_host},
            {"last_lan_port", peer.last_lan_port},
            {"last_seen", peer.last_seen},
        });
    }

    nlohmann::json doc{
        {"enabled", config.enabled},
        {"signal_host", config.signal_host},
        {"signal_port", config.signal_port},
        {"signal_aux_port", config.signal_aux_port},
        {"signal_ipv6_host", config.signal_ipv6_host},
        {"psk_hex", config.psk_hex},
        {"access_policy", sanitizePolicy(config.access_policy)},
        {"bypass_tun_proxy", config.bypass_tun_proxy},
        {"privacy_mode_enabled", config.privacy_mode_enabled},
        {"ssh_tunnel_enabled", config.ssh_tunnel_enabled},
        {"ssh_port", config.ssh_port ? config.ssh_port : 22},
        {"prevent_sleep_on_wan", config.prevent_sleep_on_wan},
        {"recent_wan_peers", std::move(peers)},
    };
    std::string contents = doc.dump(2) + '\n';

    const auto pattern = path_.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const Descriptor output(::mkstemp(temporary.data()));
    if (output.get() < 0) {
        OPENSSL_cleanse(contents.data(), contents.size());
        fileError("Create wan_config temporary file");
    }

    try {
        if (::fchmod(output.get(), 0600) != 0) {
            fileError("Set wan_config file mode");
        }
        std::size_t offset = 0;
        while (offset < contents.size()) {
            const auto count = ::write(output.get(), contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) fileError("Write wan_config");
            offset += static_cast<std::size_t>(count);
        }
        if (::fsync(output.get()) != 0) {
            fileError("Flush wan_config");
        }
        if (::rename(temporary.data(), path_.c_str()) != 0) {
            fileError("Publish wan_config");
        }
        OPENSSL_cleanse(contents.data(), contents.size());
    } catch (...) {
        OPENSSL_cleanse(contents.data(), contents.size());
        ::unlink(temporary.data());
        throw;
    }
}

bool WanConfigStore::parsePskHex(std::string_view hex, signal::Key& key) noexcept {
    std::string compact;
    compact.reserve(64);
    for (const char ch : hex) {
        if (std::isspace(static_cast<unsigned char>(ch))) continue;
        compact.push_back(ch);
    }
    if (compact.size() != 64) {
        OPENSSL_cleanse(key.data(), key.size());
        return false;
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        const int hi = hexNibble(compact[2 * i]);
        const int lo = hexNibble(compact[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            OPENSSL_cleanse(key.data(), key.size());
            return false;
        }
        key[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string WanConfigStore::formatDeviceCard(std::string_view short_id, std::string_view fingerprint_hex,
                                             std::string_view device_name) {
    std::string card = "lanremote://wan/" + std::string(short_id) + "?fp=" + std::string(fingerprint_hex);
    if (!device_name.empty()) {
        card += "&name=" + urlEncode(device_name);
    }
    return card;
}

std::optional<ParsedDeviceCard> WanConfigStore::parseDeviceCard(std::string_view input) {
    const auto cleaned = trim(input);
    if (cleaned.empty()) {
        return std::nullopt;
    }

    constexpr std::string_view scheme = "lanremote://wan/";
    if (cleaned.starts_with(scheme)) {
        const auto rest = std::string_view(cleaned).substr(scheme.size());
        const auto queryPos = rest.find('?');
        const auto idPart = rest.substr(0, queryPos);
        ParsedDeviceCard card;
        signal::ShortId shortId{};
        if (!idPart.empty() && signal::parseShortId(std::span(idPart.data(), idPart.size()), shortId)) {
            card.short_id = signal::formatId(shortId).data();
        }
        if (queryPos != std::string_view::npos) {
            auto query = rest.substr(queryPos + 1);
            while (!query.empty()) {
                const auto amp = query.find('&');
                const auto pair = query.substr(0, amp);
                const auto eq = pair.find('=');
                if (eq != std::string_view::npos) {
                    const auto k = pair.substr(0, eq);
                    const auto v = pair.substr(eq + 1);
                    if (k == "fp") {
                        signal::Fingerprint fp{};
                        if (signal::parseFingerprint(std::span(v.data(), v.size()), fp)) {
                            card.fingerprint = normalizeFingerprint(v);
                            if (card.short_id.empty()) {
                                card.short_id = signal::formatId(signal::shortId(fp)).data();
                            }
                        }
                    } else if (k == "name") {
                        card.name = urlDecode(v);
                    }
                }
                if (amp == std::string_view::npos) break;
                query = query.substr(amp + 1);
            }
        }
        if (!card.fingerprint.empty() || !card.short_id.empty()) {
            return card;
        }
        return std::nullopt;
    }

    signal::Fingerprint fp{};
    if (signal::parseFingerprint(std::span(cleaned.data(), cleaned.size()), fp)) {
        return ParsedDeviceCard{signal::formatId(signal::shortId(fp)).data(), normalizeFingerprint(cleaned), {}};
    }

    signal::ShortId shortId{};
    if (signal::parseShortId(std::span(cleaned.data(), cleaned.size()), shortId)) {
        return ParsedDeviceCard{signal::formatId(shortId).data(), {}, {}};
    }

    return std::nullopt;
}

} // namespace lanremote
