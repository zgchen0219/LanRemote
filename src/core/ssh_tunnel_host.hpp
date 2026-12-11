#pragma once

#include "net/channel.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace lanremote {

struct SshTunnelConfig {
    bool enabled{true};
    std::uint16_t local_port{22};
    std::size_t max_tunnels{16};
};

class SshTunnelManager {
public:
    SshTunnelManager();
    ~SshTunnelManager();

    void start();
    void stop();
    void setConfig(SshTunnelConfig config);
    SshTunnelConfig config() const;
    std::size_t activeCount() const;

    // Runs on a pre-auth worker. An empty result means success was sent and
    // ownership was transferred. Stop admission workers before calling stop().
    std::string admit(std::shared_ptr<IChannel> channel, std::string name, bool deliveryAcknowledgments,
                      const std::function<bool()>& stillTrusted);

    static bool probeLocalSsh(std::uint16_t port,
                              std::chrono::milliseconds timeout = std::chrono::milliseconds{300});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
