#pragma once

#include "net/channel.hpp"
#include "net/tls_context.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <thread>

namespace lanremote {

class TlsConnection : public IChannel {
public:
    ~TlsConnection() override;
    TlsConnection(const TlsConnection&) = delete;
    TlsConnection& operator=(const TlsConnection&) = delete;

    // Synchronous framing helpers for handshake messages and existing callers.
    void sendPacket(const Packet& packet) override;
    std::optional<Packet> recvPacket() override;
    std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) override;

    // Thread-safe, FIFO submission. A full queue returns false without sending.
    bool trySendPacket(Packet packet, std::size_t max_pending = 32) override;
    // Takes ownership of reception from this point. Handlers run on the connection strand.
    void startAsync(PacketHandler on_packet, CloseHandler on_closed = {}) override;
    const std::string& getPeerFingerprintSha256() const noexcept override;
    std::string protocolVersion() override;
    TransportKind transportKind() const noexcept override;
    TransportMetrics metrics() const override;
    std::string remoteEndpoint() const noexcept override;
    void setNoDelay(bool enabled);

    // Cancels pending IO and attempts a bounded TLS close_notify exchange.
    // Waits for the callbacks to finish when called off the connection strand.
    void close() override;
    // Requests cancellation without waiting. Safe from another connection's callback.
    void cancel() noexcept override;

private:
    friend class TlsServer;
    friend class TlsClient;
    struct Impl;
    explicit TlsConnection(std::shared_ptr<Impl> impl);
    std::optional<Packet> receive(std::optional<std::chrono::milliseconds> timeout);

    std::shared_ptr<Impl> impl_;
    std::thread io_thread_;
};

// An empty expected fingerprint exposes the presented identity for first-use trust.
// The caller must confirm that identity before sending application data.
class TlsServer {
public:
    explicit TlsServer(const TlsContext& identity, std::string_view address = "0.0.0.0",
                       std::uint16_t port = 17890);
    ~TlsServer();
    TlsServer(const TlsServer&) = delete;
    TlsServer& operator=(const TlsServer&) = delete;

    std::uint16_t port() const;
    std::unique_ptr<TlsConnection> accept(std::string_view expected_fingerprint = {});
    // Accept TCP immediately. The caller may discard the socket or perform TLS
    // on a worker. Destroy pending handshakes before destroying the server.
    using PendingHandshake = std::function<std::unique_ptr<TlsConnection>(std::string_view)>;
    PendingHandshake acceptTcp();
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class TlsClient {
public:
    explicit TlsClient(const TlsContext& identity);
    std::unique_ptr<TlsConnection> connect(std::string_view host, std::uint16_t port,
                                           std::string_view expected_fingerprint = {},
                                           std::stop_token stop = {});

private:
    asio::ssl::context context_;
};

} // namespace lanremote
