#include "core/protocol.hpp"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <stdexcept>

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace lanremote {
namespace {

template<class UInt>
void writeBigEndian(std::span<std::uint8_t> bytes, std::size_t offset, UInt value) {
    for (std::size_t i = sizeof(UInt); i > 0; --i) {
        bytes[offset + i - 1] = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

template<class UInt>
UInt readBigEndian(ByteView bytes, std::size_t offset) {
    UInt value{};
    for (std::size_t i = 0; i < sizeof(UInt); ++i) {
        value = static_cast<UInt>((value << 8) | bytes[offset + i]);
    }
    return value;
}

void require(bool valid, const char* message) {
    if (!valid) {
        throw std::invalid_argument(message);
    }
}

void validateHeader(const PacketHeader& header) {
    require(header.magic == packetMagic, "Invalid packet magic");
    require(header.version == packetVersion, "Unsupported packet version");
    require(header.payload_len <= maxPayloadSize, "Payload exceeds 16 MiB");
}

void validateMouse(const MouseEvent& event) {
    require(event.event_kind <= MouseEventKind::Scroll && event.button <= MouseButton::Forward,
            "Invalid mouse kind or button");
    require(event.norm_x >= 0 && event.norm_x <= 1 && event.norm_y >= 0 && event.norm_y <= 1,
            "Mouse coordinates must be normalized");
    require(std::isfinite(event.delta_x) && std::isfinite(event.delta_y), "Invalid scroll delta");
}

constexpr std::size_t cursorHeaderSize = 21;

void validateCursor(const CursorShape& shape, std::size_t rgbaBytes) {
    require(shape.width >= 0 && shape.height >= 0 && shape.width <= maxCursorDimension &&
            shape.height <= maxCursorDimension, "Invalid cursor dimensions");
    // An empty visible shape means use the native default arrow until an image arrives.
    const bool image = shape.visible && shape.width > 0 && shape.height > 0;
    if (image) {
        require(shape.hotspot_x >= 0 && shape.hotspot_x < shape.width &&
                shape.hotspot_y >= 0 && shape.hotspot_y < shape.height, "Invalid cursor hotspot");
        require(rgbaBytes == static_cast<std::size_t>(shape.width) * shape.height * 4, "Invalid cursor pixel size");
    } else {
        require(shape.width == 0 && shape.height == 0 && shape.hotspot_x == 0 && shape.hotspot_y == 0 &&
                rgbaBytes == 0, "Invalid empty cursor");
    }
    require(std::isfinite(shape.scale_factor) && shape.scale_factor > 0, "Invalid cursor scale");
}

std::string toHex(ByteView bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 0xf]);
    }
    return result;
}

std::vector<std::uint8_t> fromHex(std::string_view value, bool fingerprint = false) {
    std::vector<std::uint8_t> bytes;
    int high = -1;
    for (const char digit : value) {
        if (fingerprint && digit == ':' && high < 0) {
            continue;
        }
        constexpr std::string_view digits = "0123456789abcdefABCDEF";
        const auto position = digits.find(digit);
        require(position != std::string_view::npos, "Invalid hexadecimal digit");
        const auto nibble = static_cast<int>(position >= 16 ? position - 6 : position);
        if (high < 0) {
            high = nibble;
        } else {
            bytes.push_back(static_cast<std::uint8_t>((high << 4) | nibble));
            high = -1;
        }
    }
    require(high < 0 && !bytes.empty(), "Invalid hexadecimal length");
    require(!fingerprint || bytes.size() == 32, "Expected a SHA-256 fingerprint");
    return bytes;
}

} // namespace

std::array<std::uint8_t, packetHeaderSize> encodeHeader(const PacketHeader& header) {
    validateHeader(header);
    std::array<std::uint8_t, packetHeaderSize> result{};
    writeBigEndian(result, 0, header.magic);
    writeBigEndian(result, 4, header.version);
    writeBigEndian(result, 6, static_cast<std::uint16_t>(header.type));
    writeBigEndian(result, 8, header.payload_len);
    writeBigEndian(result, 12, header.seq_or_ts);
    return result;
}

PacketHeader decodeHeader(ByteView data) {
    require(data.size() == packetHeaderSize, "Invalid packet header size");
    const PacketHeader header{readBigEndian<std::uint32_t>(data, 0),
                              readBigEndian<std::uint16_t>(data, 4),
                              static_cast<MsgType>(readBigEndian<std::uint16_t>(data, 6)),
                              readBigEndian<std::uint32_t>(data, 8),
                              readBigEndian<std::uint32_t>(data, 12)};
    validateHeader(header);
    return header;
}

Packet makePacket(MsgType type, std::uint32_t seq_or_ts, std::vector<std::uint8_t> payload) {
    require(payload.size() <= maxPayloadSize, "Payload exceeds 16 MiB");
    return {{packetMagic, packetVersion, type, static_cast<std::uint32_t>(payload.size()), seq_or_ts},
            std::move(payload)};
}

std::vector<std::uint8_t> encodePacket(const Packet& packet) {
    require(packet.header.payload_len == packet.payload.size(), "Packet length mismatch");
    const auto header = encodeHeader(packet.header);
    std::vector<std::uint8_t> wire;
    wire.reserve(header.size() + packet.payload.size());
    wire.insert(wire.end(), header.begin(), header.end());
    wire.insert(wire.end(), packet.payload.begin(), packet.payload.end());
    return wire;
}

Packet decodePacket(ByteView data) {
    require(data.size() >= packetHeaderSize, "Truncated packet header");
    const auto header = decodeHeader(data.first(packetHeaderSize));
    require(data.size() - packetHeaderSize == header.payload_len, "Packet length mismatch");
    const auto payload = data.subspan(packetHeaderSize);
    return {header, {payload.begin(), payload.end()}};
}

Packet makeJsonPacket(MsgType type, std::uint32_t seq_or_ts, const nlohmann::json& payload) {
    const auto json = payload.dump();
    return makePacket(type, seq_or_ts, {json.begin(), json.end()});
}

nlohmann::json decodeJson(const Packet& packet) {
    return nlohmann::json::parse(packet.payload);
}

// Video metadata: signed 64-bit PTS, unsigned 32-bit width and height,
// 8-bit flags (bit 0 = keyframe), 8-bit codec (1 = H.264), then Annex-B data.
std::vector<std::uint8_t> encodeVideoFrame(const EncodedVideoPacket& frame) {
    require(frame.width > 0 && frame.height > 0 && frame.codec == "h264", "Invalid video metadata");
    require(frame.data.size() <= maxPayloadSize - 18, "Video payload exceeds 16 MiB");
    std::vector<std::uint8_t> result(18 + frame.data.size());
    writeBigEndian(result, 0, std::bit_cast<std::uint64_t>(frame.pts_us));
    writeBigEndian(result, 8, static_cast<std::uint32_t>(frame.width));
    writeBigEndian(result, 12, static_cast<std::uint32_t>(frame.height));
    result[16] = frame.is_keyframe;
    result[17] = 1;
    std::copy(frame.data.begin(), frame.data.end(), result.begin() + 18);
    return result;
}

EncodedVideoPacket decodeVideoFrame(ByteView payload) {
    require(payload.size() >= 18 && payload.size() <= maxPayloadSize, "Invalid video payload size");
    require(payload[16] <= 1 && payload[17] == 1, "Unsupported video flags or codec");
    const auto width = readBigEndian<std::uint32_t>(payload, 8);
    const auto height = readBigEndian<std::uint32_t>(payload, 12);
    require(width > 0 && width <= INT_MAX && height > 0 && height <= INT_MAX, "Invalid video dimensions");
    return {std::bit_cast<std::int64_t>(readBigEndian<std::uint64_t>(payload, 0)),
            payload[16] != 0, static_cast<int>(width), static_cast<int>(height), "h264",
            {payload.begin() + 18, payload.end()}};
}

std::vector<std::uint8_t> encodeMouseEvent(const MouseEvent& event) {
    validateMouse(event);
    std::vector<std::uint8_t> bytes(23);
    writeBigEndian(bytes, 0, event.display_id);
    bytes[4] = static_cast<std::uint8_t>(event.event_kind);
    writeBigEndian(bytes, 5, std::bit_cast<std::uint32_t>(event.norm_x));
    writeBigEndian(bytes, 9, std::bit_cast<std::uint32_t>(event.norm_y));
    bytes[13] = static_cast<std::uint8_t>(event.button);
    writeBigEndian(bytes, 14, std::bit_cast<std::uint32_t>(event.delta_x));
    writeBigEndian(bytes, 18, std::bit_cast<std::uint32_t>(event.delta_y));
    bytes[22] = event.is_pixel_scroll;
    return bytes;
}

MouseEvent decodeMouseEvent(ByteView payload) {
    require(payload.size() == 23 && payload[22] <= 1, "Invalid mouse payload");
    const MouseEvent event{readBigEndian<std::uint32_t>(payload, 0),
                           static_cast<MouseEventKind>(payload[4]),
                           std::bit_cast<float>(readBigEndian<std::uint32_t>(payload, 5)),
                           std::bit_cast<float>(readBigEndian<std::uint32_t>(payload, 9)),
                           static_cast<MouseButton>(payload[13]),
                           std::bit_cast<float>(readBigEndian<std::uint32_t>(payload, 14)),
                           std::bit_cast<float>(readBigEndian<std::uint32_t>(payload, 18)), payload[22] != 0};
    validateMouse(event);
    return event;
}

std::vector<std::uint8_t> encodeCursorShape(const CursorShape& shape) {
    validateCursor(shape, shape.rgba.size());
    std::vector<std::uint8_t> payload(cursorHeaderSize + shape.rgba.size());
    payload[0] = shape.visible;
    writeBigEndian(payload, 1, shape.shape_id);
    writeBigEndian(payload, 9, static_cast<std::uint16_t>(shape.width));
    writeBigEndian(payload, 11, static_cast<std::uint16_t>(shape.height));
    writeBigEndian(payload, 13, static_cast<std::uint16_t>(shape.hotspot_x));
    writeBigEndian(payload, 15, static_cast<std::uint16_t>(shape.hotspot_y));
    writeBigEndian(payload, 17, std::bit_cast<std::uint32_t>(shape.scale_factor));
    std::ranges::copy(shape.rgba, payload.begin() + cursorHeaderSize);
    return payload;
}

CursorShape decodeCursorShape(ByteView payload) {
    require(payload.size() >= cursorHeaderSize && payload[0] <= 1, "Invalid cursor payload");
    CursorShape shape{payload[0] != 0, readBigEndian<std::uint64_t>(payload, 1),
                      readBigEndian<std::uint16_t>(payload, 9), readBigEndian<std::uint16_t>(payload, 11),
                      readBigEndian<std::uint16_t>(payload, 13), readBigEndian<std::uint16_t>(payload, 15),
                      std::bit_cast<float>(readBigEndian<std::uint32_t>(payload, 17))};
    validateCursor(shape, payload.size() - cursorHeaderSize);
    shape.rgba.assign(payload.begin() + cursorHeaderSize, payload.end());
    return shape;
}

std::vector<std::uint8_t> encodeKeyEvent(const KeyEvent& event) {
    std::vector<std::uint8_t> bytes(4);
    writeBigEndian(bytes, 0, event.hid_usage);
    bytes[2] = event.down;
    bytes[3] = event.modifiers;
    return bytes;
}

KeyEvent decodeKeyEvent(ByteView payload) {
    require(payload.size() == 4 && payload[2] <= 1, "Invalid key payload");
    return {readBigEndian<std::uint16_t>(payload, 0), payload[2] != 0, payload[3]};
}

std::array<std::uint8_t, 8> encodeHeartbeat(std::uint64_t timestamp_us) {
    std::array<std::uint8_t, 8> payload{};
    writeBigEndian(payload, 0, timestamp_us);
    return payload;
}

std::uint64_t decodeHeartbeat(ByteView payload) {
    require(payload.size() == 8, "Invalid heartbeat length");
    return readBigEndian<std::uint64_t>(payload, 0);
}

std::string sha256Hex(ByteView data) {
    std::array<std::uint8_t, 32> digest{};
    unsigned length{};
    if (EVP_Digest(data.data(), data.size(), digest.data(), &length, EVP_sha256(), nullptr) != 1 ||
        length != digest.size()) {
        throw std::runtime_error("OpenSSL SHA-256 failed");
    }
    return toHex(digest);
}

namespace {

constexpr std::size_t clipboardHeader = 36; // two big-endian lengths followed by SHA-256

void validateClipboardMetadata(std::string_view origin, std::string_view mime) {
    constexpr std::string_view allowed = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-";
    require(!origin.empty() && origin.size() <= 64 && origin.find_first_not_of(allowed) == std::string_view::npos,
            "Invalid clipboard origin");
    require(mime == clipboardTextMime || mime == clipboardPngMime, "Unsupported clipboard MIME type");
}

} // namespace

std::vector<std::uint8_t> encodeClipboardSync(const ClipboardMessage& message) {
    validateClipboardMetadata(message.origin_id, message.mime_type);
    require(message.sha256.size() == 64, "Invalid clipboard SHA-256");
    const auto digest = fromHex(message.sha256);
    const auto overhead = clipboardHeader + message.origin_id.size() + message.mime_type.size();
    require(!message.data.empty() && message.data.size() <= maxPayloadSize - overhead, "Invalid clipboard size");

    std::vector<std::uint8_t> result;
    result.reserve(overhead + message.data.size());
    result.resize(4);
    writeBigEndian(result, 0, static_cast<std::uint16_t>(message.origin_id.size()));
    writeBigEndian(result, 2, static_cast<std::uint16_t>(message.mime_type.size()));
    result.insert(result.end(), digest.begin(), digest.end());
    result.insert(result.end(), message.origin_id.begin(), message.origin_id.end());
    result.insert(result.end(), message.mime_type.begin(), message.mime_type.end());
    result.insert(result.end(), message.data.begin(), message.data.end());
    return result;
}

ClipboardMessage decodeClipboardSync(ByteView payload) {
    require(payload.size() > clipboardHeader && payload.size() <= maxPayloadSize, "Invalid clipboard payload size");
    const auto originLength = readBigEndian<std::uint16_t>(payload, 0);
    const auto mimeLength = readBigEndian<std::uint16_t>(payload, 2);
    const auto dataOffset = clipboardHeader + originLength + mimeLength;
    require(originLength <= 64 && mimeLength <= clipboardTextMime.size() && dataOffset < payload.size(),
            "Truncated or oversized clipboard metadata");

    const auto* origin = reinterpret_cast<const char*>(payload.data() + clipboardHeader);
    const std::string_view mime(origin + originLength, mimeLength);
    const std::string_view id(origin, originLength);
    validateClipboardMetadata(id, mime);
    return {std::string(id), toHex(payload.subspan(4, 32)), std::string(mime),
            {payload.begin() + static_cast<std::ptrdiff_t>(dataOffset), payload.end()}};
}

std::string generatePin6() {
    constexpr std::uint32_t outcomes = 1'000'000;
    constexpr std::uint32_t limit = UINT32_MAX - (UINT32_MAX % outcomes);
    std::array<std::uint8_t, 4> bytes{};
    std::uint32_t value;
    do {
        if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
            throw std::runtime_error("OpenSSL random generation failed");
        }
        value = readBigEndian<std::uint32_t>(bytes, 0);
    } while (value >= limit);
    auto digits = std::to_string(value % outcomes);
    return std::string(6 - digits.size(), '0') + digits;
}

std::string generateRandomHex(std::size_t bytes) {
    require(bytes <= INT_MAX, "Random byte count exceeds OpenSSL limit");
    std::vector<std::uint8_t> random(bytes);
    if (bytes != 0 && RAND_bytes(random.data(), static_cast<int>(bytes)) != 1) {
        throw std::runtime_error("OpenSSL random generation failed");
    }
    return toHex(random);
}

std::string computeAuthHmac(std::string_view pin, std::string_view nonce_hex,
                            std::string_view server_fp, std::string_view client_fp) {
    require(pin.size() == 6 && pin.find_first_not_of("0123456789") == std::string_view::npos,
            "PIN must contain six decimal digits");
    auto input = fromHex(nonce_hex);
    const auto server = fromHex(server_fp, true);
    const auto client = fromHex(client_fp, true);
    input.insert(input.end(), server.begin(), server.end());
    input.insert(input.end(), client.begin(), client.end());
    std::array<std::uint8_t, 32> mac{};
    unsigned int size{};
    if (!HMAC(EVP_sha256(), pin.data(), static_cast<int>(pin.size()), input.data(), input.size(),
              mac.data(), &size) || size != mac.size()) {
        throw std::runtime_error("OpenSSL HMAC-SHA256 failed");
    }
    return toHex(mac);
}

bool constantTimeEquals(std::string_view lhs, std::string_view rhs) noexcept {
    return lhs.size() == rhs.size() && (lhs.empty() || CRYPTO_memcmp(lhs.data(), rhs.data(), lhs.size()) == 0);
}

} // namespace lanremote
