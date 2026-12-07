#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace lanremote {

std::filesystem::path defaultConfigDirectory();
std::string normalizeFingerprint(std::string_view fingerprint);

struct TrustedPeer {
    std::string device_name;
    std::int64_t first_seen{}; // Unix seconds
    std::int64_t last_seen{};
};

class TrustStore {
public:
    explicit TrustStore(std::filesystem::path directory = defaultConfigDirectory());

    bool contains(std::string_view fingerprint) const;
    std::optional<TrustedPeer> find(std::string_view fingerprint) const;
    void remember(std::string_view fingerprint, std::string_view device_name);
    void forget(std::string_view fingerprint);

private:
    std::filesystem::path file_;
    std::filesystem::path lock_;
};

} // namespace lanremote
