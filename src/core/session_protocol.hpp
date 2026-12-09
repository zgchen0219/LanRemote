#pragma once

#include "core/protocol.hpp"
#include "core/stream_resolution.hpp"
#include "net/channel.hpp"

#include <chrono>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace lanremote::session {

using namespace std::chrono_literals;
using Json = nlohmann::json;
inline constexpr auto handshakeTimeout = 5s;

inline bool isPin(std::string_view pin) {
    return pin.size() == 6 && pin.find_first_not_of("0123456789") == std::string_view::npos;
}

inline const char* transportName(TransportKind kind) {
    switch (kind) {
    case TransportKind::LanTls: return "lan-tls";
    case TransportKind::WanQuicIpv6: return "wan-quic-ipv6";
    case TransportKind::WanQuicIpv4: return "wan-quic-ipv4";
    case TransportKind::WanQuicRelay: return "wan-quic-relay";
    }
    return "unknown";
}

inline bool validPreboundChannels(const PreboundChannels& channels) {
    if (!channels.control || channels.control == channels.media || channels.control == channels.bulk ||
        (channels.media && channels.media == channels.bulk)) {
        return false;
    }
    const auto& control = *channels.control;
    if (control.transportKind() != TransportKind::LanTls && !channels.media) {
        return false;
    }
    const auto matches = [&](const auto& stream) {
        return !stream || (stream->transportKind() == control.transportKind() &&
            constantTimeEquals(stream->getPeerFingerprintSha256(), control.getPeerFingerprintSha256()));
    };
    return matches(channels.media) && matches(channels.bulk);
}

inline const char* osName(OsType os) {
    if (os == OsType::MacOS) {
        return "macos";
    }
    if (os == OsType::Linux) {
        return "linux";
    }
    return "unknown";
}

inline OsType parseOs(std::string_view value) {
    if (value == "macos") {
        return OsType::MacOS;
    }
    if (value == "linux") {
        return OsType::Linux;
    }
    return OsType::Unknown;
}

inline constexpr OsType nativeOs =
#if defined(__APPLE__)
    OsType::MacOS;
#elif defined(__linux__)
    OsType::Linux;
#else
    OsType::Unknown;
#endif

inline Json expect(IChannel& connection, MsgType type,
                   std::chrono::milliseconds timeout = handshakeTimeout) {
    const auto message = connection.recvPacket(timeout);
    if (!message || message->header.type != type) {
        throw std::runtime_error("Unexpected session message");
    }
    return decodeJson(*message);
}

inline Json displayJson(const DisplayInfo& display) {
    return {{"id", display.id}, {"name", display.name}, {"width", display.width},
            {"height", display.height}, {"scale_factor", display.scale_factor}, {"is_primary", display.is_primary}};
}

inline DisplayInfo readDisplay(const Json& display) {
    return {display.at("id").get<std::uint32_t>(), display.at("name").get<std::string>(),
            display.at("width").get<int>(), display.at("height").get<int>(),
            display.value("scale_factor", 1.0f), display.value("is_primary", false)};
}

inline std::uint64_t monotonicUs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace lanremote::session
