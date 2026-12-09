#pragma once

#include "net/wan_udp_mux.hpp"

namespace lanremote {

enum class PunchFailure {
    None,
    TargetOffline,
    SignalUnreachable,
    SymmetricNatBlocked,
    Timeout,
    Cancelled,
    AmbiguousId,
    RelayDisabled,
    RelayBusy
};

struct PunchResult {
    bool ok{};
    std::uint8_t family{};
    WanUdpMux::Endpoint remote_endpoint;
    double rtt_ms{};
    PunchFailure failure_reason{};
};

class NatPuncher {
public:
    using ResultHandler = std::function<void(PunchResult)>;

    // Operations are serialized on the WanUdpMux io_context. On success the
    // sockets remain bound and answer the peer until the original deadline.
    NatPuncher(asio::io_context& io, WanUdpMux& mux, signal::Fingerprint fingerprint);
    ~NatPuncher();
    NatPuncher(const NatPuncher&) = delete;
    NatPuncher& operator=(const NatPuncher&) = delete;

    bool start(const signal::PunchCommand& command, signal::NatType localNat, ResultHandler handler);
    void cancel();
    static PunchFailure dialFailure(signal::DialError error);
    static const char* failureName(PunchFailure failure);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
