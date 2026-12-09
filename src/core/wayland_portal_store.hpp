#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace lanremote {

struct PortalTokenState {
    std::string token;
    bool clipboard_checked{};
};

class WaylandPortalStore {
public:
    WaylandPortalStore();
    explicit WaylandPortalStore(std::filesystem::path config_directory);

    std::optional<std::string> loadToken() const;
    void saveToken(std::string_view token) const;
    std::optional<PortalTokenState> loadState() const;
    void saveState(std::string_view token, bool clipboard_checked) const;
    void clearToken() const;

private:
    std::filesystem::path path_;
};

} // namespace lanremote
