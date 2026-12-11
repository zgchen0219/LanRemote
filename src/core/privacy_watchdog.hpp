#pragma once

#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

constexpr bool privacyMuteTarget(bool was_muted, bool enable_privacy) noexcept {
    return was_muted || enable_privacy;
}

using RestoreFn = std::function<bool(const nlohmann::json&)>;
int runPrivacyWatchdogLoop(int in_fd, int ack_fd, RestoreFn restore, RestoreFn mute_audio = {});
int runPlatformPrivacyWatchdog();
bool restorePrivacySnapshot(const nlohmann::json& snapshot);

class PrivacyWatchdogClient {
public:
    // An explicit command lets tests use an isolated executable and restore target.
    explicit PrivacyWatchdogClient(std::vector<std::string> command = {});
    ~PrivacyWatchdogClient();
    PrivacyWatchdogClient(const PrivacyWatchdogClient&) = delete;
    PrivacyWatchdogClient& operator=(const PrivacyWatchdogClient&) = delete;

    bool arm(const nlohmann::json& snapshot);
    bool muteAudio();
    void disarm() noexcept;
    void recover() noexcept;

private:
    bool start();
    bool command(std::string_view line);
    void finish() noexcept;
    std::vector<std::string> command_;
    int pid_{-1};
    int input_{-1};
    int ack_{-1};
};

} // namespace lanremote
