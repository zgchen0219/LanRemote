#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace lanremote::signal {

inline constexpr std::uint8_t signalMagic = 0x1c;
inline constexpr std::uint8_t pingMagic = 0x1d;
inline constexpr std::uint8_t pongMagic = 0x1e;
inline constexpr std::uint8_t relayMagic = 0x1f;
inline constexpr std::uint16_t mainPort = 17891;
inline constexpr std::uint16_t auxiliaryPort = 17892;
inline constexpr std::size_t headerSize = 50;
inline constexpr std::size_t tagSize = 16;
inline constexpr std::size_t minPayload = 22;
inline constexpr std::size_t maxDatagram = 256;
inline constexpr std::size_t maxPayload = maxDatagram - headerSize - tagSize;
inline constexpr std::size_t relayHeaderSize = 17;
inline constexpr std::size_t maxRelayDatagram = 1500;

using Fingerprint = std::array<std::uint8_t, 32>;
using Key = std::array<std::uint8_t, 32>;
using Nonce = std::array<std::uint8_t, 8>;
using RelayId = std::array<std::uint8_t, 8>;
using RelayToken = std::array<std::uint8_t, 8>;
using ShortId = std::array<char, 10>;
using FormattedId = std::array<char, 13>; // Includes terminating NUL.

enum class Op : std::uint8_t {
    Register = 1,
    RegisterAck,
    NatProbe,
    NatProbeAck,
    Dial,
    PunchCmd,
    DialErr,
    RelayReq,
    RelayReady
};
enum class NatType : std::uint8_t { Unknown, Open, Cone, Symmetric };
enum class DialError : std::uint8_t { TargetOffline = 1, AmbiguousId, RelayDisabled, RelayBusy };

struct Endpoint {
    std::uint8_t family{}; // 4 or 6, zero means absent
    std::array<std::uint8_t, 16> address{};
    std::uint16_t port{};
    bool operator==(const Endpoint&) const = default;
    explicit operator bool() const { return family != 0 && port != 0; }
};

struct Datagram {
    std::array<std::uint8_t, maxDatagram> bytes{};
    std::size_t size{};
    auto view() const { return std::span(bytes).first(size); }
};

struct Message {
    Op op{};
    std::uint8_t flags{};
    std::uint32_t seq{};
    std::uint64_t timestamp{};
    Fingerprint sender{};
    std::span<const std::uint8_t> payload;
};

struct Registration {
    NatType nat{};
    std::int16_t stride{};
    std::uint8_t count{};
    std::array<Endpoint, 2> privateEndpoints{};
    std::uint8_t globalCount{};
    std::array<Endpoint, 2> globalEndpoints{};
};

struct Target {
    enum class Kind : std::uint8_t { Full = 1, Short };
    Kind kind{};
    Fingerprint fingerprint{};
    ShortId shortId{};
};

struct PunchCommand {
    Nonce nonce{};
    Fingerprint peer{};
    NatType nat{};
    std::int16_t stride{};
    std::uint8_t count{};
    std::array<Endpoint, 6> endpoints{};
};

struct RelayGrant {
    Fingerprint peer{};
    RelayId sessionId{};
    RelayToken token{};
    std::uint8_t role{}; // 1 = initiator/viewer, 2 = responder/host
    std::uint32_t maxKbps{};
};

inline constexpr std::size_t punchSize = 58;
using PunchPacket = std::array<std::uint8_t, punchSize>;

Datagram encode(const Key& key, const Message& message);
bool decode(const Key& key, std::span<const std::uint8_t> data, std::uint64_t now, Message& message);
Datagram encodeRegistration(const Registration& registration);
bool decodeRegistration(std::span<const std::uint8_t> data, Registration& registration);
Datagram encodeObserved(const Endpoint& endpoint);
bool decodeObserved(std::span<const std::uint8_t> data, Endpoint& endpoint);
Datagram encodeTarget(const Target& target);
bool decodeTarget(std::span<const std::uint8_t> data, Target& target);
Datagram encodeCommand(const PunchCommand& command);
bool decodeCommand(std::span<const std::uint8_t> data, PunchCommand& command);
Datagram encodeRelayGrant(const RelayGrant& grant);
bool decodeRelayGrant(std::span<const std::uint8_t> data, RelayGrant& grant);

bool parseFingerprint(std::span<const char> hex, Fingerprint& fingerprint);
ShortId shortId(const Fingerprint& fingerprint);
FormattedId formatId(const ShortId& id);
bool parseShortId(std::span<const char> text, ShortId& id);
bool isPrivateV4(const Endpoint& endpoint);
bool isGlobalV6(const Endpoint& endpoint);

PunchPacket encodePunch(std::uint8_t magic, const Nonce& nonce, const Fingerprint& sender, const Fingerprint& target);
bool authenticatePunch(std::span<const std::uint8_t> packet, const Nonce& nonce,
                       const Fingerprint& sender, const Fingerprint& target);

// Read a raw 32-byte key from a regular private file. Error messages never
// include the path or key. Ownership of the output remains with the caller.
const char* readKeyFile(const char* path, Key& key);

} // namespace lanremote::signal
