#pragma once

#include "signal_protocol.hpp"

namespace lanremote::signal {

struct ServerOptions {
    const char* bindV4 = "0.0.0.0";
    const char* bindV6 = "::";
    std::uint16_t port = mainPort;
    std::uint16_t auxPort = auxiliaryPort;
    bool allowV4Only{};
    std::uint32_t relayKbps = 8000;     // 0 disables encrypted relay fallback
    std::uint16_t maxRelaySessions = 4; // clamped to SignalServer::maxRelayCapacity
};

class SignalServer {
public:
    static constexpr std::size_t capacity = 512;
    static constexpr std::size_t maxRelayCapacity = 16;

    explicit SignalServer(const Key& key);
    ~SignalServer();
    SignalServer(const SignalServer&) = delete;
    SignalServer& operator=(const SignalServer&) = delete;

    bool open(const ServerOptions& options);
    bool serveOnce(int timeoutMs);
    std::uint16_t port() const { return port_; }
    std::uint16_t auxPort() const { return auxPort_; }
    bool supportsV6() const { return sockets_[2] >= 0; }

    struct Reply {
        Endpoint destination{};
        Datagram data{};
        bool auxiliary{};
    };

    struct RelayForward {
        Endpoint destination{};
        std::array<std::uint8_t, maxRelayDatagram> data{};
        std::size_t size{};
        auto view() const { return std::span(data).first(size); }
    };

    // Process one datagram with explicit wall and monotonic clocks.
    std::array<Reply, 2> process(const Endpoint& source, bool auxiliary, std::span<const std::uint8_t> packet,
                                 std::uint64_t unixSeconds, std::uint64_t monotonicMs);
    RelayForward processRelay(const Endpoint& source, std::span<const std::uint8_t> packet,
                              std::uint64_t monotonicMs);
    std::size_t peerCount(std::uint64_t monotonicMs) const;
    std::size_t relaySessionCount(std::uint64_t monotonicMs) const;

private:
    struct Mapping {
        Endpoint endpoint{};
        std::uint64_t seen{};
        bool active(std::uint64_t now) const;
    };

    struct PeerSlot {
        Fingerprint fingerprint{};
        std::array<Mapping, 2> observations{};
        Registration registration{};
        struct SeenPacket {
            std::uint64_t timestamp{};
            std::uint32_t sequence{};
        };
        std::array<SeenPacket, 8> recent{};
        unsigned next{};
        bool active(std::uint64_t now) const;
        std::uint64_t lastSeen() const;
        bool acceptSequence(const Message& message);
    };

    struct Bucket {
        unsigned tokens{};
        std::uint64_t updated{};
        void refill(std::uint64_t now, unsigned rate);
    };

    struct ByteBucket {
        std::uint64_t bytes{};
        std::uint64_t updated{};
        bool initialized{};
        bool consume(std::uint64_t nowMs, std::uint64_t bytesPerSec, std::size_t cost);
    };

    struct SourceSlot {
        Endpoint address{};
        Bucket bucket{};
    };

    struct RelaySlot {
        Fingerprint peerA{};
        Fingerprint peerB{};
        RelayId sessionId{};
        RelayToken tokenA{};
        RelayToken tokenB{};
        Endpoint endpointA{};
        Endpoint endpointB{};
        std::uint64_t lastActive{};
        bool active(std::uint64_t now) const;
    };

    bool allow(const Endpoint& source, std::uint64_t now);
    PeerSlot* find(const Fingerprint& fingerprint, std::uint64_t now);
    PeerSlot& create(const Fingerprint& fingerprint, std::uint64_t now);
    void drain(int lane);

    Key key_;
    std::array<PeerSlot, capacity> peers_{};
    std::array<SourceSlot, capacity> sources_{};
    std::array<RelaySlot, maxRelayCapacity> relays_{};
    Bucket global_{200000, 0};
    ByteBucket relayBucket_{};
    std::uint32_t relayKbps_{8000};
    std::uint16_t maxRelaySessions_{4};
    std::array<int, 4> sockets_{-1, -1, -1, -1};
    int random_{-1};
    int poller_{-1};
    std::uint16_t port_{};
    std::uint16_t auxPort_{};
};

} // namespace lanremote::signal
