#pragma once

#include "core/types.hpp"

#include <array>
#include <span>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

namespace lanremote {

inline constexpr std::uint32_t packetMagic = 0x4C524D54;
inline constexpr std::uint16_t packetVersion = 1;
inline constexpr std::size_t packetHeaderSize = 16;
inline constexpr std::uint32_t maxPayloadSize = 16U * 1024 * 1024;

enum class MsgType : std::uint16_t {
    ChannelHello = 0x0001, AuthChallenge = 0x0002, AuthResponse = 0x0003, AuthResult = 0x0004,
    Ping = 0x0010, Pong = 0x0011,
    VideoFrame = 0x0020, RequestIdr = 0x0021, SelectDisplay = 0x0022,
    MouseEvent = 0x0030, KeyEvent = 0x0031, CursorShape = 0x0032, ClipboardSync = 0x0040,
    FileOffer = 0x0050, FileAccept = 0x0051, FileChunk = 0x0052, FileComplete = 0x0053
};

struct PacketHeader {
    std::uint32_t magic{packetMagic};
    std::uint16_t version{packetVersion};
    MsgType type{MsgType::ChannelHello};
    std::uint32_t payload_len{};
    std::uint32_t seq_or_ts{};
    bool operator==(const PacketHeader&) const = default;
};

struct Packet {
    PacketHeader header;
    std::vector<std::uint8_t> payload;
    bool operator==(const Packet&) const = default;
};

using ByteView = std::span<const std::uint8_t>;

std::array<std::uint8_t, packetHeaderSize> encodeHeader(const PacketHeader& header);
PacketHeader decodeHeader(ByteView data);
Packet makePacket(MsgType type, std::uint32_t seq_or_ts, std::vector<std::uint8_t> payload);
std::vector<std::uint8_t> encodePacket(const Packet& packet);
Packet decodePacket(ByteView data);
Packet makeJsonPacket(MsgType type, std::uint32_t seq_or_ts, const nlohmann::json& payload);
nlohmann::json decodeJson(const Packet& packet);

std::vector<std::uint8_t> encodeVideoFrame(const EncodedVideoPacket& frame);
EncodedVideoPacket decodeVideoFrame(ByteView payload);
std::vector<std::uint8_t> encodeMouseEvent(const MouseEvent& event);
MouseEvent decodeMouseEvent(ByteView payload);
std::vector<std::uint8_t> encodeCursorShape(const CursorShape& shape);
CursorShape decodeCursorShape(ByteView payload);
std::vector<std::uint8_t> encodeKeyEvent(const KeyEvent& event);
KeyEvent decodeKeyEvent(ByteView payload);
std::array<std::uint8_t, 8> encodeHeartbeat(std::uint64_t timestamp_us);
std::uint64_t decodeHeartbeat(ByteView payload);

struct ClipboardMessage {
    std::string origin_id;
    std::string sha256;
    std::string mime_type;
    std::vector<std::uint8_t> data;
};

inline constexpr std::size_t clipboardControlLimit = 256U * 1024;
inline constexpr std::string_view clipboardTextMime = "text/plain;charset=utf-8";
inline constexpr std::string_view clipboardPngMime = "image/png";
std::vector<std::uint8_t> encodeClipboardSync(const ClipboardMessage& message);
ClipboardMessage decodeClipboardSync(ByteView payload);
std::string sha256Hex(ByteView data);

std::string generatePin6();
std::string generateRandomHex(std::size_t bytes);
// Nonce and SHA-256 fingerprints are decoded from hex before concatenation.
std::string computeAuthHmac(std::string_view pin, std::string_view nonce_hex,
                            std::string_view server_fp, std::string_view client_fp);
bool constantTimeEquals(std::string_view lhs, std::string_view rhs) noexcept;

} // namespace lanremote
