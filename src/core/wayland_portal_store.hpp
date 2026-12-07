#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace lanremote {

class WaylandPortalStore {
public:
    WaylandPortalStore();
    explicit WaylandPortalStore(std::filesystem::path config_directory);

    std::optional<std::string> loadToken() const;
    void saveToken(std::string_view token) const;
    void clearToken() const;

private:
    std::filesystem::path path_;
};

} // namespace lanremote
