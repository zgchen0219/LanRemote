#pragma once

#include "core/protocol.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

namespace lanremote {

enum class TransportKind : std::uint8_t { LanTls, WanQuicIpv6, WanQuicIpv4, WanQuicRelay };

struct TransportMetrics {
    TransportKind kind{TransportKind::LanTls};
    double smoothed_rtt_ms{};
    double loss_rate{};
    std::uint64_t pacing_rate_bps{};
    std::size_t queued_bytes{};
    std::size_t max_queued_bytes{};
    std::size_t local_unsent_bytes{};
    std::size_t local_unsent_packets{};
    std::size_t in_flight_packets{};
    std::uint32_t relay_max_kbps{};
};

class IChannel {
public:
    using PacketHandler = std::function<void(Packet)>;
    using CloseHandler = std::function<void(std::string)>;

    virtual ~IChannel() = default;
    virtual void sendPacket(const Packet& packet) = 0;
    virtual std::optional<Packet> recvPacket() = 0;
    virtual std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) = 0;
    virtual bool trySendPacket(Packet packet, std::size_t max_pending = 32) = 0;
    virtual void startAsync(PacketHandler on_packet, CloseHandler on_closed = {}) = 0;
    virtual const std::string& getPeerFingerprintSha256() const noexcept = 0;
    virtual std::string protocolVersion() = 0;
    virtual TransportKind transportKind() const noexcept = 0;
    virtual TransportMetrics metrics() const = 0;
    // The authenticated connection's source IP, without a port.
    virtual std::string remoteEndpoint() const noexcept = 0;
    virtual void close() = 0;
    virtual void cancel() noexcept = 0;
};

// Streams of the same authenticated connection. Prebound Media and Bulk skip
// ChannelHello and must not carry application data before Control authenticates.
struct PreboundChannels {
    std::shared_ptr<IChannel> control;
    std::shared_ptr<IChannel> media;
    std::shared_ptr<IChannel> bulk;

    void cancel() const noexcept {
        if (control) control->cancel();
        if (media) media->cancel();
        if (bulk) bulk->cancel();
    }
};

} // namespace lanremote
