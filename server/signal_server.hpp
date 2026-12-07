#pragma once

#include "signal_protocol.hpp"

namespace lanremote::signal {

struct ServerOptions {
    const char* bindV4 = "0.0.0.0";
    const char* bindV6 = "::";
    std::uint16_t port = mainPort;
    std::uint16_t auxPort = auxiliaryPort;
    bool allowV4Only{};
};

class SignalServer {
public:
    static constexpr std::size_t capacity = 512;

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

    // Process one datagram with explicit wall and monotonic clocks.
    std::array<Reply, 2> process(const Endpoint& source, bool auxiliary, std::span<const std::uint8_t> packet,
                                 std::uint64_t unixSeconds, std::uint64_t monotonicMs);
    std::size_t peerCount(std::uint64_t monotonicMs) const;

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

    struct SourceSlot {
        Endpoint address{};
        Bucket bucket{};
    };

    bool allow(const Endpoint& source, std::uint64_t now);
    PeerSlot* find(const Fingerprint& fingerprint, std::uint64_t now);
    PeerSlot& create(const Fingerprint& fingerprint, std::uint64_t now);
    void drain(int lane);

    Key key_;
    std::array<PeerSlot, capacity> peers_{};
    std::array<SourceSlot, capacity> sources_{};
    Bucket global_{200000, 0};
    std::array<int, 4> sockets_{-1, -1, -1, -1};
    int random_{-1};
    int poller_{-1};
    std::uint16_t port_{};
    std::uint16_t auxPort_{};
};

} // namespace lanremote::signal
