#pragma once

#include "core/types.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace lanremote {

inline constexpr auto discoveryService = "_lanremote._tcp.local.";

class Discovery {
public:
    using DeviceCallback = std::function<void(const DeviceInfo&)>;

    Discovery() = default;
    ~Discovery();
    // A callback scans for peers. An advertisement publishes the given name, port, OS and fingerprint prefix.
    // The callback runs on the discovery thread and may call stop().
    void start(DeviceCallback callback, std::optional<DeviceInfo> advertisement = std::nullopt,
               std::chrono::milliseconds interval = std::chrono::seconds(2));
    void stop();

private:
    std::mutex mutex_;
    std::jthread worker_;
};

} // namespace lanremote
