#pragma once

#include "net/wan_udp_mux.hpp"

#include <chrono>
#include <string>

namespace lanremote {

struct SignalOptions {
    std::string server;
    std::string serverV6;
    std::uint16_t port{signal::mainPort};
    std::uint16_t auxPort{signal::auxiliaryPort};
    signal::Fingerprint fingerprint{};
    signal::Key key{};
};

struct SignalStatus {
    bool v4_online{};
    bool v6_online{};
    signal::Endpoint observed_v4;
    signal::Endpoint observed_v6;
    signal::NatType nat_type{};
    std::int16_t port_stride{};
    double signal_rtt_ms{};
    bool suspected_proxy_interference{};
    bool nat_registered{};
};

class SignalClient {
public:
    using CommandHandler = std::function<void(const signal::PunchCommand&)>;
    using RelayHandler = std::function<void(const WanUdpMux::Endpoint&, const signal::RelayGrant&)>;
    using DialHandler = std::function<void(std::uint32_t, signal::DialError)>;

    // Methods and callbacks are serialized on the WanUdpMux io_context.
    SignalClient(asio::io_context& io, WanUdpMux& mux, SignalOptions options);
    ~SignalClient();
    SignalClient(const SignalClient&) = delete;
    SignalClient& operator=(const SignalClient&) = delete;

    void start();
    // May be called off the mux event loop. Leaves data and relay routes active.
    void stop();
    // Re-register the current source port and wait for a fresh acknowledgement.
    void refresh();
    // Send a registration keepalive without clearing current online status.
    void reannounce();
    bool dial(const signal::Target& target);
    bool requestRelay(const signal::Target& target);
    SignalStatus snapshot() const;
    WanUdpMux& mux() const;
    void setCommandHandler(CommandHandler callback);
    void setRelayHandler(RelayHandler callback);
    void setDialErrorHandler(DialHandler callback);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
