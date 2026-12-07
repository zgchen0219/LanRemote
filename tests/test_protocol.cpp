#include "core/protocol.hpp"

#include <gtest/gtest.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace lanremote {
namespace {

TEST(Protocol, CursorShapeRoundTripAndValidation) {
    const CursorShape shape{true, 0x0102030405060708, 2, 1, 1, 0, 1.5f, {0, 15, 25, 255, 1, 2, 3, 127}};
    const auto wire = encodeCursorShape(shape);
    EXPECT_EQ(wire[1], 1);
    EXPECT_EQ(wire[8], 8);
    const auto decoded = decodeCursorShape(wire);
    EXPECT_TRUE(decoded.visible);
    EXPECT_EQ(decoded.shape_id, shape.shape_id);
    EXPECT_EQ(decoded.width, shape.width);
    EXPECT_EQ(decoded.height, shape.height);
    EXPECT_EQ(decoded.hotspot_x, shape.hotspot_x);
    EXPECT_EQ(decoded.hotspot_y, shape.hotspot_y);
    EXPECT_EQ(decoded.scale_factor, shape.scale_factor);
    EXPECT_EQ(decoded.rgba, shape.rgba);

    CursorShape hidden;
    hidden.visible = false;
    EXPECT_FALSE(decodeCursorShape(encodeCursorShape(hidden)).visible);
    auto invalid = shape;
    invalid.width = 257;
    EXPECT_THROW(encodeCursorShape(invalid), std::invalid_argument);
    invalid = shape;
    invalid.scale_factor = std::numeric_limits<float>::infinity();
    EXPECT_THROW(encodeCursorShape(invalid), std::invalid_argument);
    invalid = shape;
    invalid.hotspot_y = 1;
    EXPECT_THROW(encodeCursorShape(invalid), std::invalid_argument);
    auto malformed = wire;
    malformed[9] = 1;
    EXPECT_THROW(decodeCursorShape(malformed), std::invalid_argument);
    malformed = wire;
    malformed.resize(21 + 256 * 256 * 4 + 1);
    EXPECT_THROW(decodeCursorShape(malformed), std::invalid_argument);
    EXPECT_THROW(decodeCursorShape(ByteView(wire).first(wire.size() - 1)), std::invalid_argument);
}

TEST(Protocol, HeaderUsesBigEndian) {
    const PacketHeader header{packetMagic, packetVersion, MsgType::VideoFrame, 0x00010203, 0x11223344};
    const std::array<std::uint8_t, 16> wire{
        0x4c, 0x52, 0x4d, 0x54, 0, 1, 0, 0x20, 0, 1, 2, 3, 0x11, 0x22, 0x33, 0x44};
    EXPECT_EQ(encodeHeader(header), wire);
    EXPECT_EQ(decodeHeader(wire), header);
}

TEST(Protocol, RejectsInvalidHeaderAndPacketLengths) {
    auto header = PacketHeader{};
    header.payload_len = maxPayloadSize;
    auto wire = encodeHeader(header);
    EXPECT_EQ(decodeHeader(wire), header);
    wire[11] = 1;
    EXPECT_THROW(decodeHeader(wire), std::invalid_argument);
    wire = encodeHeader(header);
    wire[0] = 0;
    EXPECT_THROW(decodeHeader(wire), std::invalid_argument);
    wire = encodeHeader(header);
    wire[5] = 2;
    EXPECT_THROW(decodeHeader(wire), std::invalid_argument);
    EXPECT_THROW(decodeHeader(ByteView(wire).first(15)), std::invalid_argument);
    const auto packet = encodePacket(makePacket(MsgType::Ping, 0, {1}));
    EXPECT_THROW(decodePacket(ByteView(packet).first(16)), std::invalid_argument);
    auto extra = packet;
    extra.push_back(0);
    EXPECT_THROW(decodePacket(extra), std::invalid_argument);
}

TEST(Protocol, JsonPacketAndHeartbeatRoundTrip) {
    const nlohmann::json message{{"channel", "control"}, {"session_id", "session-1"},
                                 {"device_name", "测试主机"}, {"os", "macos"}};
    const auto packet = makeJsonPacket(MsgType::ChannelHello, 8, message);
    EXPECT_EQ(decodePacket(encodePacket(packet)), packet);
    EXPECT_EQ(decodeJson(packet), message);
    const auto payload = encodeHeartbeat(0x1122334455667788ULL);
    const std::array<std::uint8_t, 8> expected{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    EXPECT_EQ(payload, expected);
    EXPECT_EQ(decodeHeartbeat(payload), 0x1122334455667788ULL);
}

TEST(Protocol, BinaryPayloadsRoundTripAndRejectInvalidFields) {
    MouseEvent mouse{9, MouseEventKind::Scroll, 0.25f, 1.0f, MouseButton::None, -12.5f, 0.125f, true};
    auto bytes = encodeMouseEvent(mouse);
    EXPECT_EQ(decodeMouseEvent(bytes), mouse);
    bytes.back() = 2;
    EXPECT_THROW(decodeMouseEvent(bytes), std::invalid_argument);
    mouse.norm_x = std::numeric_limits<float>::quiet_NaN();
    EXPECT_THROW(encodeMouseEvent(mouse), std::invalid_argument);
    const KeyEvent key{0x00e3, true, 0x89};
    bytes = encodeKeyEvent(key);
    EXPECT_EQ(bytes, (std::vector<std::uint8_t>{0, 0xe3, 1, 0x89}));
    EXPECT_EQ(decodeKeyEvent(bytes), key);
    const EncodedVideoPacket frame{-123456789, true, 640, 360, "h264", {0, 0, 0, 1, 0x65, 0x80}};
    bytes = encodeVideoFrame(frame);
    EXPECT_EQ(decodeVideoFrame(bytes), frame);
    bytes[17] = 0xff;
    EXPECT_THROW(decodeVideoFrame(bytes), std::invalid_argument);
}

TEST(Protocol, HmacMatchesKnownDigestAndRejectsIncorrectPin) {
    std::string server;
    std::string client;
    for (int i = 0; i < 32; ++i) {
        server += "ab";
        client += "cd";
    }
    constexpr auto expected = "7ad7ce7240703b5e3619fc9ee793900288b93fa348f889bace0313be9a2b6e04";
    EXPECT_TRUE(constantTimeEquals(computeAuthHmac("012345", "00112233", server, client), expected));
    EXPECT_FALSE(constantTimeEquals(computeAuthHmac("012346", "00112233", server, client), expected));
    EXPECT_FALSE(constantTimeEquals(computeAuthHmac("012345", "00112233", client, server), expected));
    EXPECT_FALSE(constantTimeEquals("a", "aa"));
    EXPECT_THROW(computeAuthHmac("012345", "0011zz", server, client), std::invalid_argument);
    const auto pin = generatePin6();
    EXPECT_EQ(pin.size(), 6U);
    EXPECT_EQ(pin.find_first_not_of("0123456789"), std::string::npos);
    const auto random = generateRandomHex(32);
    EXPECT_EQ(random.size(), 64U);
    EXPECT_EQ(random.find_first_not_of("0123456789abcdef"), std::string::npos);
}

} // namespace
} // namespace lanremote
