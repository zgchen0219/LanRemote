#pragma once

#include "net/connection_arbiter.hpp"
#include "net/signal_client.hpp"
#include "net/wan_config.hpp"

#include <memory>
#include <string>

namespace lanremote {

class SessionHost;
class TlsContext;

struct WanStandbyStatus {
    bool active{false};
    SignalStatus signal{};
    std::string bound_interface;
    bool proxy_tun_detected{false};
    std::string error;
};

// Manages Host-side WAN signaling registration, NAT punching, QUIC acceptance,
// and automatic physical interface re-binding when the active NIC changes.
class WanHostRuntime {
public:
    WanHostRuntime(const TlsContext& identity, SessionHost& host);
    ~WanHostRuntime();
    WanHostRuntime(const WanHostRuntime&) = delete;
    WanHostRuntime& operator=(const WanHostRuntime&) = delete;

    void start(const WanConfig& config);
    void stop();
    void refresh();
    WanStandbyStatus status() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Self-contained Viewer-side WAN dialer context. Each dial/reconnect attempt
// creates a fresh WanUdpMux bound to the current active physical NIC.
class WanDialContext {
public:
    WanDialContext(const TlsContext& identity, const WanConfig& config);
    ~WanDialContext();
    WanDialContext(const WanDialContext&) = delete;
    WanDialContext& operator=(const WanDialContext&) = delete;

    ConnectionArbiter::WanConnect connector();
    void stopSignaling();
    std::string boundInterface() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
