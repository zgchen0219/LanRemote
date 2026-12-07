#pragma once

#include "net/channel.hpp"

#include <asio/io_context.hpp>

#include <stop_token>
#include <vector>

namespace lanremote {

class TlsContext;
class SessionViewer;
struct ViewerOptions;
class SignalClient;
class NatPuncher;
class QuicEndpoint;

enum class ConnectionMode { PreferLan, LanOnly, WanOnly };

struct LanCandidate {
    std::string host;
    std::uint16_t port{17890};
    bool discovered{};
};

struct ConnectionTarget {
    std::vector<LanCandidate> lan;
    std::string expectedFingerprint;
    std::string shortId;
    ConnectionMode mode{ConnectionMode::PreferLan};
    bool allowWan{true};
};

struct ConnectionSelection {
    PreboundChannels channels;
    LanCandidate lan;
};

class ConnectionArbiter {
public:
    using WanConnect = std::function<PreboundChannels(const ConnectionTarget&, std::stop_token)>;

    explicit ConnectionArbiter(const TlsContext& identity, WanConnect wan = {});
    // Blocking on the caller's worker. Only a secure transport is selected
    // here. The caller then authorizes exactly one SessionViewer to send Hello.
    ConnectionSelection connect(const ConnectionTarget& target, std::stop_token stop = {}) const;
    void connectViewer(SessionViewer& viewer, ViewerOptions options, const ConnectionTarget& target,
                       std::stop_token stop = {}) const;

    // Compose a WAN attempt from the T013 objects. The event loop and all
    // references must outlive attempts. Use a dedicated dialing SignalClient.
    static WanConnect signaledQuic(asio::io_context& io, SignalClient& signal,
                                   NatPuncher& puncher, QuicEndpoint& quic);

private:
    const TlsContext& identity_;
    WanConnect wan_;
};

} // namespace lanremote
