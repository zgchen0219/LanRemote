#pragma once

#include "signal_protocol.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>

#include <cstdint>
#include <span>
#include <functional>
#include <memory>
#include <string>

namespace lanremote {

signal::Endpoint toSignalEndpoint(const asio::ip::udp::endpoint& endpoint);
asio::ip::udp::endpoint toUdpEndpoint(const signal::Endpoint& endpoint);

namespace detail {
asio::error_code bindWanIpv6(asio::ip::udp::socket& socket, asio::ip::address_v6 address,
                            std::uint16_t preferredPort, bool ephemeral);
}

struct WanUdpMuxOptions {
    std::uint16_t port{0};
    asio::ip::address_v4 bind_v4{asio::ip::address_v4::any()};
    asio::ip::address_v6 bind_v6{asio::ip::address_v6::any()};
    bool bypass_tun_proxy{true};
    // Empty means auto-select primaryPhysicalInterfaceName() when bypass_tun_proxy is true.
    std::string bind_interface{};
};

// Construct and configure on the io_context's thread (or before run()). All
// receive callbacks and later operations run on that same thread.
class WanUdpMux {
public:
    using Endpoint = asio::ip::udp::endpoint;
    using Handler = std::function<void(const Endpoint&, std::span<const std::uint8_t>)>;
    using Options = WanUdpMuxOptions;

    explicit WanUdpMux(asio::io_context& io, Options options);
    explicit WanUdpMux(asio::io_context& io, std::uint16_t port = 0,
                      asio::ip::address_v4 bindV4 = asio::ip::address_v4::any(),
                      asio::ip::address_v6 bindV6 = asio::ip::address_v6::any());
    ~WanUdpMux();
    WanUdpMux(const WanUdpMux&) = delete;
    WanUdpMux& operator=(const WanUdpMux&) = delete;

    std::uint16_t localPortV4() const;
    std::uint16_t localPortV6() const;
    std::string boundInterface() const;
    bool isBoundToPhysicalInterface() const;
    bool sendV4(const Endpoint& peer, std::span<const std::uint8_t> packet);
    bool sendV6(const Endpoint& peer, std::span<const std::uint8_t> packet);
    bool send(const Endpoint& peer, std::span<const std::uint8_t> packet);
    Endpoint registerRelayRoute(const Endpoint& serverEndpoint, const signal::RelayId& sessionId,
                                const signal::RelayToken& token, std::uint32_t maxKbps = 0);
    std::uint32_t relayMaxKbps(const Endpoint& peer) const;
    void unregisterRelayRoute(const Endpoint& virtualEndpoint);
    bool isRelayEndpoint(const Endpoint& peer) const;
    bool sendRelayBind(const Endpoint& virtualEndpoint);
    void setSignalHandler(Handler handler);
    void setPunchHandler(Handler handler);
    void setQuicHandler(Handler handler, std::function<void()> batchComplete = {});

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
