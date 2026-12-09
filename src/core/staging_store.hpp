#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <string_view>

namespace lanremote {

class StagingStore {
public:
    static constexpr auto defaultTtl = std::chrono::hours(24);
    static constexpr std::uint64_t defaultQuota = 2ULL * 1024 * 1024 * 1024;

    explicit StagingStore(std::filesystem::path root = defaultRoot());
    ~StagingStore();

    static std::filesystem::path defaultRoot();
    std::filesystem::path batchDirectory(std::string_view session, std::string_view drag, bool clipboard = false);
    void markCompleted(std::string_view session, std::string_view drag);
    void pruneExpired(std::chrono::seconds ttl = defaultTtl, std::uint64_t quota_bytes = defaultQuota);
    std::filesystem::path promoteToDefaultDirectory(const std::filesystem::path& staged,
                                                    const std::filesystem::path& default_dir);

private:
    const std::filesystem::path root_;
    std::mutex mutex_;
    std::map<std::string, int, std::less<>> sessions_;
};

} // namespace lanremote
