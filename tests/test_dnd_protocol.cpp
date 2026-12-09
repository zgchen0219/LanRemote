#include "core/file_transfer.hpp"
#include "core/protocol.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <limits>

namespace lanremote {
namespace {

const std::string drag(32, 'a');
const std::string item(32, 'b');
const std::string transfer(32, 'c');

TEST(DndProtocol, AllEightControlMessagesRoundTrip) {
    const DragPosition position{42, 0.25, 1};
    const std::vector<DragFile> files{{item, "文件.txt", 123}};
    const std::vector<DragMessage> messages{
        DragEnter{drag, position, files}, DragMove{drag, position}, DragLeave{drag, "left"},
        DragDrop{drag, position, {transfer}},
        DragFeedback{drag, "complete", DragResult::FallbackDefault, {"/tmp/文件.txt"}, "unsupported"},
        DragReverseProbe{drag, position}, DragReverseOffer{drag, true, files, {}},
        DragPullRequest{drag, {{item, transfer}}}};
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto packet = encodeDragMessage(messages[i]);
        EXPECT_EQ(static_cast<std::uint16_t>(packet.header.type), 0x60u + i);
        EXPECT_EQ(decodeDragMessage(decodePacket(encodePacket(packet))), messages[i]);
    }
}

TEST(DndProtocol, InvalidFieldsAndPayloadsAreRejected) {
    EXPECT_THROW(encodeDragMessage(DragLeave{"not-hex", {}}), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragMove{drag, {0, std::numeric_limits<double>::infinity(), 0}}),
                 std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragMove{drag, {0, -0.1, 0}}), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragEnter{drag, {}, {{item, std::string(201, 'a'), 1}}}), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragEnter{drag, {}, {{item, "../a", 1}}}), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragEnter{drag, {}, std::vector<DragFile>(65, {item, "file", 1})}),
                 std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragPullRequest{drag, {{"illegal-id", transfer}}}), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragPullRequest{drag, {{item, transfer}, {item, drag}}}), std::invalid_argument);
    const auto packet = makeJsonPacket(MsgType::DragPullRequest, 0,
        {{"drag_id", drag}, {"items", {{{"item_id", item}, {"transfer_id", transfer}, {"path", "/tmp/a"}}}}});
    EXPECT_THROW(decodeDragMessage(packet), std::invalid_argument);
    auto oversized = encodeDragMessage(DragLeave{drag, {}});
    oversized.payload.resize(dragPayloadLimit + 1);
    oversized.header.payload_len = static_cast<std::uint32_t>(oversized.payload.size());
    EXPECT_THROW(decodeDragMessage(oversized), std::invalid_argument);
    EXPECT_THROW(encodeHeader(oversized.header), std::invalid_argument);
    EXPECT_THROW(encodeDragMessage(DragFeedback{drag, "complete", DragResult::FallbackDefault,
                                              std::vector<std::string>(8, std::string(3000, 'a')), {}}),
                 std::invalid_argument);
}

TEST(DndProtocol, LegacyFileOfferAndOptionalHandshakeFields) {
    using Json = nlohmann::json;
    const auto legacy = makeJsonPacket(MsgType::FileOffer, 0,
        {{"transfer_id", transfer}, {"filename", "file"}, {"size", 100}});
    const auto offer = decodeFileOffer(legacy);
    EXPECT_EQ(offer.transfer_id, transfer);
    EXPECT_EQ(offer.filename, "file");
    EXPECT_EQ(offer.size, 100u);
    EXPECT_EQ(offer.purpose, TransferPurpose::Default);
    EXPECT_TRUE(offer.drag_id.empty());
    EXPECT_TRUE(offer.item_id.empty());

    const auto old = readOfficeCapabilities(Json{{"ok", true}});
    EXPECT_FALSE(old.dnd || old.reverse || old.file_clipboard);
    EXPECT_EQ(old.backend, DndBackend::None);
    auto handshake = Json::object();
    writeOfficeCapabilities(handshake, {true, false, true, DndBackend::WaylandFallback});
    handshake["capabilities"].push_back("future_feature");
    const auto caps = readOfficeCapabilities(handshake);
    EXPECT_TRUE(caps.dnd);
    EXPECT_FALSE(caps.reverse);
    EXPECT_TRUE(caps.file_clipboard);
    EXPECT_EQ(caps.backend, DndBackend::WaylandFallback);
}

} // namespace
} // namespace lanremote
