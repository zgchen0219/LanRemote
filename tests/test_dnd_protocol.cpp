#include "core/file_transfer.hpp"
#include "core/protocol.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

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

TEST(DndProtocol, TargetHintRoundTripsBoundsAndPointOnly) {
    const DragTargetHint window{drag, 42, true, 0.1, 0.2, 0.7, 0.8, true, "Files · Fixture"};
    const DragTargetHint point{drag, 42, false, 0.25, 0.5, 0, 0, false, {}};
    for (const auto& hint : {window, point}) {
        const auto packet = encodeDragMessage(hint);
        EXPECT_EQ(packet.header.type, MsgType::DragTargetHint);
        EXPECT_EQ(std::get<DragTargetHint>(decodeDragMessage(decodePacket(encodePacket(packet)))), hint);
    }
    EXPECT_EQ(truncateDragTargetTitle(std::string(126, 'x') + "目录"), std::string(126, 'x'));
    EXPECT_EQ(truncateDragTargetTitle(std::string(125, 'x') + "目录"), std::string(125, 'x') + "目");
}

TEST(DndProtocol, RejectsInvalidTargetHintFields) {
    const DragTargetHint valid{drag, 1, true, 0, 0, 0.5, 0.5, true, "Fixture"};
    auto hint = valid;
    hint.norm_w = 1.1;
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);
    hint = valid;
    hint.norm_h = -0.1;
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);
    hint = valid;
    hint.norm_h = 0;
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);
    hint = valid;
    hint.norm_x = std::numeric_limits<double>::quiet_NaN();
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);
    hint = valid;
    hint.title = std::string(129, 'a');
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);
    hint.title = std::string("a\0b", 3);
    EXPECT_THROW(encodeDragMessage(hint), std::invalid_argument);

    auto json = decodeJson(encodeDragMessage(valid));
    json["has_bounds"] = 1;
    EXPECT_THROW(decodeDragMessage(makeJsonPacket(MsgType::DragTargetHint, 0, json)), std::invalid_argument);
    json["has_bounds"] = true;
    json["norm_h"] = 2;
    EXPECT_THROW(decodeDragMessage(makeJsonPacket(MsgType::DragTargetHint, 0, json)), std::invalid_argument);
}

TEST(DndProtocol, RemoteFileMessagesRoundTripAndNegotiateIndependently) {
    const std::vector<RemoteFileMessage> messages{
        FileListRequest{drag, {}},
        FileListResponse{drag, true, "/fixture", "/",
            {{"folder", "/fixture/folder", true, 0, 123}, {"file.txt", "/fixture/file.txt", false, 7, -1}}, true, {}},
        FileDownloadRequest{drag, {"/fixture/file.txt", "/fixture/other.txt"}}};
    for (std::size_t i = 0; i < messages.size(); ++i) {
        const auto packet = encodeRemoteFileMessage(messages[i]);
        EXPECT_EQ(static_cast<std::uint16_t>(packet.header.type), 0x54u + i);
        EXPECT_EQ(decodeRemoteFileMessage(decodePacket(encodePacket(packet))), messages[i]);
    }
    nlohmann::json handshake;
    writeOfficeCapabilities(handshake, {true, true, true, DndBackend::MacOS, true, true});
    EXPECT_TRUE(readOfficeCapabilities(handshake).remote_file_pull);
    EXPECT_EQ(handshake["capabilities"].back(), "remote_file_pull_v1");
    handshake["capabilities"].erase(handshake["capabilities"].size() - 1);
    EXPECT_FALSE(readOfficeCapabilities(handshake).remote_file_pull);
    EXPECT_TRUE(readOfficeCapabilities(handshake).target_hint);
}

TEST(DndProtocol, RejectsInvalidRemoteFilePathsCountsAndPayloads) {
    EXPECT_THROW(encodeRemoteFileMessage(FileListRequest{"bad-id", {}}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileListRequest{drag, std::string(4097, 'a')}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileListRequest{drag, std::string("a\0b", 3)}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileDownloadRequest{drag, {"relative"}}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileDownloadRequest{drag, {std::string("/a\0b", 4)}}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileDownloadRequest{drag, {"/" + std::string(4096, 'a')}}), std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileDownloadRequest{drag, std::vector<std::string>(65, "/fixture")}),
                 std::invalid_argument);
    EXPECT_THROW(encodeRemoteFileMessage(FileDownloadRequest{drag, std::vector<std::string>(64, "/" + std::string(4095, 'x'))}),
                 std::invalid_argument);
    auto packet = encodeRemoteFileMessage(FileListRequest{drag, {}});
    packet.payload.resize(remoteFilePayloadLimit + 1);
    packet.header.payload_len = static_cast<std::uint32_t>(packet.payload.size());
    EXPECT_THROW(decodeRemoteFileMessage(packet), std::invalid_argument);
    EXPECT_THROW(encodeHeader(packet.header), std::invalid_argument);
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
    EXPECT_FALSE(old.target_hint);
    EXPECT_FALSE(caps.target_hint);
    writeOfficeCapabilities(handshake, {true, false, true, DndBackend::WaylandFallback, true});
    EXPECT_TRUE(readOfficeCapabilities(handshake).target_hint);
    EXPECT_EQ(handshake["capabilities"].back(), "dnd_target_hint_v1");
}

} // namespace
} // namespace lanremote
