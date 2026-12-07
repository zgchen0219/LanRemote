#pragma once

#include "net/channel.hpp"
#include "net/wan_udp_mux.hpp"

#include <filesystem>

namespace lanremote {

class TlsContext;

// Uses the already-bound mux. Construct and destroy on the mux event thread
// or with its io_context stopped. Channel operations are thread-safe.
class QuicEndpoint {
public:
    using Endpoint = WanUdpMux::Endpoint;
    using Result = std::function<void(PreboundChannels, std::string)>;
    using Cancel = std::function<void()>;

    struct Identity {
        std::filesystem::path certificate;
        std::filesystem::path privateKey;
    };

    struct Listener {
        std::function<void(PreboundChannels)> accept;
        // No value rejects the connection. An empty fingerprint allows the
        // certificate to be presented to the Host's application trust policy.
        std::function<std::optional<std::string>(const Endpoint&)> expectedPeer;
    };

    QuicEndpoint(asio::io_context& io, WanUdpMux& mux, const TlsContext& identity, Listener listener = {});
    // Empty files are supported for client-side negative interoperability tests.
    QuicEndpoint(asio::io_context& io, WanUdpMux& mux, Identity identity, Listener listener = {});
    ~QuicEndpoint();
    QuicEndpoint(const QuicEndpoint&) = delete;
    QuicEndpoint& operator=(const QuicEndpoint&) = delete;

    // The result is delivered once on the event thread, after CertificateVerify.
    // Cancellation is safe on any thread and does not close the shared UDP sockets.
    Cancel connect(Endpoint remote, std::string expectedFingerprint, Result result);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace lanremote
