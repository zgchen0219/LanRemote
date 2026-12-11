#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace lanremote {

struct SshConfigEntry {
    std::string device_id;
    std::string alias;
    std::string user;
    std::string short_id;
    std::string proxy_binary;
    std::string mode;
};

std::string suggestSshAlias(std::string_view device_name, std::string_view short_id);
std::string formatSshConfigBlock(const SshConfigEntry& entry);
void upsertSshConfig(const std::filesystem::path& config_path, const SshConfigEntry& entry);
void removeSshConfig(const std::filesystem::path& config_path, std::string_view device_id);

} // namespace lanremote
