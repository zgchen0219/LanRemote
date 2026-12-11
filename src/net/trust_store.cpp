#include "net/trust_store.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/file.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace lanremote {
namespace {

using Json = nlohmann::json;

[[noreturn]] void fileError(const char* action) {
    throw std::system_error(errno, std::generic_category(), action);
}

class FileLock {
public:
    FileLock(const std::filesystem::path& path, int mode)
        : fd_(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)) {
        if (fd_ < 0) {
            fileError("Open trust store lock");
        }
        int result;
        do {
            result = ::flock(fd_, mode);
        } while (result == -1 && errno == EINTR);
        if (result == -1) {
            const auto error = std::error_code(errno, std::generic_category());
            ::close(fd_);
            throw std::system_error(error, "Lock trust store");
        }
    }

    ~FileLock() { ::close(fd_); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
private:
    int fd_;
};

Json readStore(const std::filesystem::path& file) {
    if (!std::filesystem::exists(file)) {
        return Json::object();
    }
    std::ifstream stream(file);
    auto entries = Json::parse(stream);
    if (!entries.is_object()) {
        throw std::runtime_error("Expected an object in trusted_peers.json");
    }
    return entries;
}

void writeStore(const std::filesystem::path& file, const Json& entries) {
    const std::string contents = entries.dump(2) + '\n';
    const auto pattern = file.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    int fd = ::mkstemp(temporary.data());
    if (fd == -1) {
        fileError("Create trust store temporary file");
    }
    try {
        std::size_t offset = 0;
        while (offset < contents.size()) {
            const auto length = ::write(fd, contents.data() + offset, contents.size() - offset);
            if (length < 0 && errno == EINTR) {
                continue;
            }
            if (length <= 0) {
                fileError("Write trust store");
            }
            offset += static_cast<std::size_t>(length);
        }
        if (::fsync(fd) != 0) {
            fileError("Flush trust store");
        }
        const int result = ::close(fd);
        fd = -1;
        if (result != 0) {
            fileError("Close trust store");
        }
        std::filesystem::rename(temporary.data(), file);
    } catch (...) {
        if (fd != -1) {
            ::close(fd);
        }
        ::unlink(temporary.data());
        throw;
    }
}

TrustedPeer readPeer(const Json& entry) {
    return {entry.at("device_name").get<std::string>(), entry.at("first_seen").get<std::int64_t>(),
            entry.at("last_seen").get<std::int64_t>()};
}

} // namespace

std::filesystem::path defaultConfigDirectory() {
    const char* home = std::getenv("HOME");
    if (!home || *home == '\0') {
        throw std::runtime_error("HOME must be set to locate the LanRemote configuration");
    }
#ifdef __APPLE__
    return std::filesystem::path(home) / "Library" / "Application Support" / "LanRemote";
#else
    return std::filesystem::path(home) / ".config" / "lanremote";
#endif
}

std::string normalizeFingerprint(std::string_view fingerprint) {
    std::string result;
    result.reserve(64);
    for (auto digit : fingerprint) {
        if (digit == ':') {
            continue;
        }
        if (digit >= 'A' && digit <= 'F') {
            digit = static_cast<char>(digit - 'A' + 'a');
        }
        if (result.size() == 64 || !((digit >= 'a' && digit <= 'f') || (digit >= '0' && digit <= '9'))) {
            throw std::invalid_argument("Invalid TLS certificate fingerprint");
        }
        result.push_back(digit);
    }
    if (result.size() != 64) {
        throw std::invalid_argument("Expected a full SHA-256 TLS certificate fingerprint");
    }
    return result;
}

TrustStore::TrustStore(std::filesystem::path directory)
    : file_(directory / "trusted_peers.json"), lock_(directory / ".trusted_peers.lock") {
    std::filesystem::create_directories(directory);
}

bool TrustStore::contains(std::string_view fingerprint) const {
    return find(fingerprint).has_value();
}

std::optional<TrustedPeer> TrustStore::find(std::string_view fingerprint) const {
    const auto key = normalizeFingerprint(fingerprint);
    const FileLock lock(lock_, LOCK_SH);
    const auto entries = readStore(file_);
    const auto entry = entries.find(key);
    if (entry == entries.end()) {
        return std::nullopt;
    }
    return readPeer(*entry);
}

std::vector<TrustedPeerEntry> TrustStore::list() const {
    const FileLock lock(lock_, LOCK_SH);
    const auto entries = readStore(file_);
    std::vector<TrustedPeerEntry> peers;
    peers.reserve(entries.size());
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        peers.push_back({normalizeFingerprint(it.key()), readPeer(it.value())});
    }
    std::stable_sort(peers.begin(), peers.end(), [](const auto& a, const auto& b) {
        return a.peer.last_seen > b.peer.last_seen;
    });
    return peers;
}

bool TrustStore::refreshTrusted(std::string_view fingerprint, std::string_view device_name) {
    const auto key = normalizeFingerprint(fingerprint);
    const FileLock lock(lock_, LOCK_EX);
    auto entries = readStore(file_);
    const auto entry = entries.find(key);
    if (entry == entries.end()) return false;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    auto peer = readPeer(*entry);
    if (now > peer.last_seen || (!device_name.empty() && device_name != peer.device_name)) {
        (*entry)["last_seen"] = std::max(now, peer.last_seen);
        if (!device_name.empty()) (*entry)["device_name"] = device_name;
        writeStore(file_, entries);
    }
    return true;
}

void TrustStore::remember(std::string_view fingerprint, std::string_view device_name) {
    const auto key = normalizeFingerprint(fingerprint);
    const FileLock lock(lock_, LOCK_EX);
    auto entries = readStore(file_);
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto entry = entries.find(key);
    auto peer = entry == entries.end() ? TrustedPeer{std::string(device_name), now, now} : readPeer(*entry);
    if (!device_name.empty()) {
        peer.device_name = device_name;
    }
    if (now > peer.last_seen) {
        peer.last_seen = now;
    }
    entries[key] = {{"device_name", peer.device_name}, {"first_seen", peer.first_seen}, {"last_seen", peer.last_seen}};
    writeStore(file_, entries);
}

void TrustStore::forget(std::string_view fingerprint) {
    const auto key = normalizeFingerprint(fingerprint);
    const FileLock lock(lock_, LOCK_EX);
    auto entries = readStore(file_);
    if (entries.erase(key) != 0) {
        writeStore(file_, entries);
    }
}

bool TrustStore::forgetMatching(std::string_view prefix) {
    if (prefix.empty() || prefix.size() > 64 || prefix.find_first_not_of("0123456789abcdef") != prefix.npos) {
        throw std::invalid_argument("Invalid fingerprint prefix");
    }
    const FileLock lock(lock_, LOCK_EX);
    auto entries = readStore(file_);
    auto match = entries.end();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (!it.key().starts_with(prefix)) continue;
        if (match != entries.end()) throw std::invalid_argument("Fingerprint prefix is ambiguous; enter a longer prefix");
        match = it;
    }
    if (match == entries.end()) return false;
    entries.erase(match);
    writeStore(file_, entries);
    return true;
}

} // namespace lanremote
