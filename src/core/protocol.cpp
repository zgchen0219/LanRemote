#include "core/protocol.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

namespace lanremote {
namespace {

constexpr std::size_t payloadLimit(MsgType type) {
    if (type == MsgType::TunnelData) return tunnelMaxChunkSize;
    if (type == MsgType::TunnelEof) return 0;
    if (type == MsgType::TunnelClose) return 256;
    if (isPrivacyMessage(type)) return privacyPayloadLimit;
    if (isRemoteFileMessage(type)) return remoteFilePayloadLimit;
    return isDragMessage(type) ? dragPayloadLimit : maxPayloadSize;
}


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
    require(!isTunnelMessage(header.type) || header.seq_or_ts == sshTunnelId, "Invalid tunnel ID");
    require(header.payload_len <= payloadLimit(header.type), "Payload exceeds message limit");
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
    require(payload.size() <= payloadLimit(type), "Payload exceeds message limit");
    require(!isTunnelMessage(type) || seq_or_ts == sshTunnelId, "Invalid tunnel ID");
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

bool validTransferId(std::string_view id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

namespace {

using Json = nlohmann::json;
constexpr std::array<std::string_view, 4> backendNames{"none", "macos", "x11", "wayland-fallback"};
constexpr std::array<std::string_view, 5> dragResults{
    "pending", "delivered", "fallback_paste", "fallback_default", "failed"};

template<class T, std::size_t N>
T readEnum(const Json& value, const std::array<std::string_view, N>& names) {
    const auto name = value.get<std::string_view>();
    const auto it = std::ranges::find(names, name);
    require(it != names.end(), "Invalid drag enum value");
    return static_cast<T>(it - names.begin());
}

std::string readString(const Json& value, std::size_t limit) {
    auto result = value.get<std::string>();
    require(result.size() <= limit && result.find('\0') == std::string::npos, "Invalid drag string");
    return result;
}

std::string readId(const Json& value) {
    auto id = readString(value, 32);
    require(validTransferId(id), "Invalid drag, item or transfer ID");
    return id;
}

void requireObject(const Json& value, std::size_t fields) {
    require(value.is_object() && value.size() == fields, "Unexpected drag fields");
}

void requireList(const Json& value) {
    require(value.is_array() && value.size() <= dragFileLimit, "Invalid drag list length");
}

DragPosition readPosition(const Json& value) {
    const auto& display = value.at("display_id");
    const auto& x = value.at("norm_x");
    const auto& y = value.at("norm_y");
    require(display.is_number_unsigned() && display.get<std::uint64_t>() <= UINT32_MAX &&
            x.is_number() && y.is_number(), "Invalid drag position");
    DragPosition result{display.get<std::uint32_t>(), x.get<double>(), y.get<double>()};
    require(std::isfinite(result.norm_x) && result.norm_x >= 0 && result.norm_x <= 1 &&
            std::isfinite(result.norm_y) && result.norm_y >= 0 && result.norm_y <= 1,
            "Drag coordinates must be finite and normalized");
    return result;
}

Json writeFiles(const std::vector<DragFile>& files) {
    require(files.size() <= dragFileLimit, "Too many drag files");
    auto value = Json::array();
    for (const auto& file : files) {
        value.push_back({{"item_id", file.item_id}, {"filename", file.filename}, {"size", file.size}});
    }
    return value;
}

std::vector<DragFile> readFiles(const Json& value) {
    requireList(value);
    std::vector<DragFile> files;
    std::set<std::string> ids;
    for (const auto& entry : value) {
        requireObject(entry, 3);
        auto id = readId(entry.at("item_id"));
        auto name = readString(entry.at("filename"), 200);
        const auto& size = entry.at("size");
        require(!name.empty() && name.find_first_of("/\\") == std::string::npos && name != "." &&
                name != ".." && size.is_number_unsigned() && ids.insert(id).second, "Invalid drag file");
        files.push_back({std::move(id), std::move(name), size.get<std::uint64_t>()});
    }
    return files;
}

DragMessage readDrag(MsgType type, const Json& value) {
    auto id = readId(value.at("drag_id"));
    switch (type) {
    case MsgType::DragEnter: {
        requireObject(value, 5);
        auto files = readFiles(value.at("files"));
        require(!files.empty(), "Empty drag enter");
        return DragEnter{std::move(id), readPosition(value), std::move(files)};
    }
    case MsgType::DragMove:
        requireObject(value, 4);
        return DragMove{std::move(id), readPosition(value)};
    case MsgType::DragLeave:
        requireObject(value, 2);
        return DragLeave{std::move(id), readString(value.at("reason"), 512)};
    case MsgType::DragDrop: {
        requireObject(value, 5);
        const auto& list = value.at("transfer_ids");
        requireList(list);
        std::vector<std::string> ids;
        std::set<std::string> unique;
        for (const auto& entry : list) {
            auto entryId = readId(entry);
            require(unique.insert(entryId).second, "Duplicate drag transfer ID");
            ids.push_back(std::move(entryId));
        }
        require(!ids.empty(), "Empty drag drop");
        return DragDrop{std::move(id), readPosition(value), std::move(ids)};
    }
    case MsgType::DragFeedback: {
        requireObject(value, 5);
        const auto& list = value.at("saved_paths");
        requireList(list);
        std::vector<std::string> paths;
        for (const auto& entry : list) {
            paths.push_back(readString(entry, 4096));
        }
        auto state = readString(value.at("state"), 64);
        require(!state.empty(), "Missing drag state");
        return DragFeedback{std::move(id), std::move(state), readEnum<DragResult>(value.at("result"), dragResults),
                            std::move(paths), readString(value.at("reason"), 512)};
    }
    case MsgType::DragReverseProbe:
        requireObject(value, 4);
        return DragReverseProbe{std::move(id), readPosition(value)};
    case MsgType::DragReverseOffer: {
        requireObject(value, 4);
        const auto ok = value.at("ok").get<bool>();
        auto files = readFiles(value.at("files"));
        require(ok != files.empty(), "Inconsistent reverse offer");
        return DragReverseOffer{std::move(id), ok, std::move(files), readString(value.at("reason"), 512)};
    }
    case MsgType::DragPullRequest: {
        requireObject(value, 2);
        const auto& list = value.at("items");
        requireList(list);
        std::vector<DragPullItem> items;
        std::set<std::string> itemIds;
        std::set<std::string> transferIds;
        for (const auto& entry : list) {
            requireObject(entry, 2);
            auto item = readId(entry.at("item_id"));
            auto transfer = readId(entry.at("transfer_id"));
            require(itemIds.insert(item).second && transferIds.insert(transfer).second, "Duplicate pull ID");
            items.push_back({std::move(item), std::move(transfer)});
        }
        require(!items.empty(), "Empty pull request");
        return DragPullRequest{std::move(id), std::move(items)};
    }
    case MsgType::DragTargetHint: {
        requireObject(value, 9);
        const auto position = readPosition(value);
        require(value.at("has_bounds").is_boolean() && value.at("accepts_drop").is_boolean() &&
                value.at("norm_w").is_number() && value.at("norm_h").is_number(), "Invalid target hint");
        const auto width = value.at("norm_w").get<double>();
        const auto height = value.at("norm_h").get<double>();
        const bool hasBounds = value.at("has_bounds").get<bool>();
        require(std::isfinite(width) && std::isfinite(height) && width >= 0 && width <= 1 &&
                height >= 0 && height <= 1 && (!hasBounds || (width > 0 && height > 0)),
                "Invalid target bounds");
        return DragTargetHint{std::move(id), position.display_id, hasBounds, position.norm_x, position.norm_y,
                              width, height, value.at("accepts_drop").get<bool>(), readString(value.at("title"), 128)};
    }
    default:
        throw std::invalid_argument("Not a drag message");
    }
}

} // namespace

void writeOfficeCapabilities(Json& handshake, OfficeCapabilities caps) {
    auto& capabilities = handshake["capabilities"] = Json::array();
    if (caps.dnd) {
        capabilities.push_back("dnd_v1");
    }
    if (caps.reverse) {
        capabilities.push_back("dnd_reverse_v1");
    }
    if (caps.file_clipboard) {
        capabilities.push_back("file_clipboard_v1");
    }
    if (caps.target_hint) capabilities.push_back("dnd_target_hint_v1");
    if (caps.remote_file_pull) capabilities.push_back("remote_file_pull_v1");
    handshake["dnd_backend"] = backendNames.at(static_cast<std::size_t>(caps.backend));
}

OfficeCapabilities readOfficeCapabilities(const Json& handshake) {
    OfficeCapabilities result;
    if (const auto it = handshake.find("capabilities"); it != handshake.end() && it->is_array()) {
        for (const auto& cap : *it) {
            result.dnd |= cap == "dnd_v1";
            result.reverse |= cap == "dnd_reverse_v1";
            result.file_clipboard |= cap == "file_clipboard_v1";
            result.target_hint |= cap == "dnd_target_hint_v1";
            result.remote_file_pull |= cap == "remote_file_pull_v1";
        }
    }
    if (const auto it = handshake.find("dnd_backend"); it != handshake.end() && it->is_string()) {
        const auto backend = std::ranges::find(backendNames, it->get<std::string_view>());
        if (backend != backendNames.end()) {
            result.backend = static_cast<DndBackend>(backend - backendNames.begin());
        }
    }
    return result;
}

namespace {

std::string readRemotePath(const Json& value, bool absolute, bool allowEmpty = false) {
    auto path = readString(value, 4096);
    if (allowEmpty && path.empty()) return path;
    require(!path.empty() && (!absolute || std::filesystem::path(path).is_absolute()), "Invalid remote file path");
    return path;
}

RemoteFileMessage readRemoteFile(MsgType type, const Json& value) {
    auto id = readId(value.at("req_id"));
    if (type == MsgType::FileListRequest) {
        requireObject(value, 2);
        return FileListRequest{std::move(id), readRemotePath(value.at("path"), false, true)};
    }
    if (type == MsgType::FileDownloadRequest) {
        requireObject(value, 2);
        const auto& encoded = value.at("paths");
        requireList(encoded);
        require(!encoded.empty(), "No requested files");
        std::vector<std::string> paths;
        for (const auto& path : encoded) paths.push_back(readRemotePath(path, true));
        return FileDownloadRequest{std::move(id), std::move(paths)};
    }
    require(type == MsgType::FileListResponse, "Unknown remote file message");
    requireObject(value, 7);
    const auto& encoded = value.at("entries");
    require(encoded.is_array() && encoded.size() <= remoteFileListLimit &&
            value.at("ok").is_boolean() && value.at("truncated").is_boolean(), "Invalid remote directory response");
    FileListResponse result{std::move(id), value.at("ok").get<bool>(),
                            readRemotePath(value.at("current_path"), true, true),
                            readRemotePath(value.at("parent_path"), true, true), {},
                            value.at("truncated").get<bool>(), readString(value.at("error"), 4096)};
    for (const auto& item : encoded) {
        requireObject(item, 5);
        const auto& time = item.at("mtime_sec");
        auto name = readString(item.at("name"), 4096);
        require(!name.empty() && name != "." && name != ".." && name.find('/') == name.npos &&
                item.at("is_dir").is_boolean() && item.at("size").is_number_unsigned() &&
                time.is_number_integer() && (!time.is_number_unsigned() ||
                time.get<std::uint64_t>() <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())),
                "Invalid remote directory entry");
        result.entries.push_back({std::move(name), readRemotePath(item.at("path"), true),
                                  item.at("is_dir").get<bool>(), item.at("size").get<std::uint64_t>(),
                                  time.get<std::int64_t>()});
    }
    require((result.ok || result.entries.empty()) && (!result.current_path.empty() || result.entries.empty()),
            "Inconsistent remote directory response");
    return result;
}

} // namespace

Packet encodeRemoteFileMessage(const RemoteFileMessage& message) {
    try {
        return std::visit([](const auto& entry) {
            using T = std::decay_t<decltype(entry)>;
            Json value{{"req_id", entry.req_id}};
            auto type = MsgType::FileListRequest;
            if constexpr (std::is_same_v<T, FileListRequest>) {
                value["path"] = entry.path;
            } else if constexpr (std::is_same_v<T, FileDownloadRequest>) {
                type = MsgType::FileDownloadRequest;
                value["paths"] = entry.paths;
            } else {
                type = MsgType::FileListResponse;
                require(entry.entries.size() <= remoteFileListLimit, "Too many remote directory entries");
                auto items = Json::array();
                for (const auto& file : entry.entries) {
                    items.push_back({{"name", file.name}, {"path", file.path}, {"is_dir", file.is_dir},
                                     {"size", file.size}, {"mtime_sec", file.mtime_sec}});
                }
                value.update({{"ok", entry.ok}, {"current_path", entry.current_path}, {"parent_path", entry.parent_path},
                              {"entries", std::move(items)}, {"truncated", entry.truncated}, {"error", entry.error}});
            }
            static_cast<void>(readRemoteFile(type, value));
            return makeJsonPacket(type, 0, value);
        }, message);
    } catch (const Json::exception&) {
        throw std::invalid_argument("Invalid remote file message");
    }
}

RemoteFileMessage decodeRemoteFileMessage(const Packet& packet) {
    require(isRemoteFileMessage(packet.header.type) && packet.payload.size() == packet.header.payload_len &&
            packet.payload.size() <= remoteFilePayloadLimit, "Invalid remote file packet");
    try {
        return readRemoteFile(packet.header.type, decodeJson(packet));
    } catch (const Json::exception&) {
        throw std::invalid_argument("Invalid remote file message");
    }
}

std::string truncateDragTargetTitle(std::string_view title) {
    std::string result;
    while (!title.empty() && result.size() < 128) {
        const auto first = static_cast<unsigned char>(title.front());
        if (first == 0) break;
        std::size_t length = 1;
        if (first >= 0xc2 && first <= 0xdf) length = 2;
        else if (first >= 0xe0 && first <= 0xef) length = 3;
        else if (first >= 0xf0 && first <= 0xf4) length = 4;
        else if (first >= 0x80) {
            title.remove_prefix(1);
            continue;
        }
        if (length > title.size() || result.size() + length > 128) break;
        const auto tail = title.substr(1, length - 1);
        const bool continuations = std::ranges::all_of(tail, [](unsigned char ch) { return (ch & 0xc0) == 0x80; });
        const auto second = tail.empty() ? 0 : static_cast<unsigned char>(tail.front());
        if (!continuations || (first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
            (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) {
            title.remove_prefix(1);
            continue;
        }
        result.append(title.substr(0, length));
        title.remove_prefix(length);
    }
    return result;
}

Packet encodeDragMessage(const DragMessage& message) {
    return std::visit([](const auto& entry) {
        using T = std::decay_t<decltype(entry)>;
        constexpr auto type = [] {
            if constexpr (std::is_same_v<T, DragEnter>) return MsgType::DragEnter;
            if constexpr (std::is_same_v<T, DragMove>) return MsgType::DragMove;
            if constexpr (std::is_same_v<T, DragLeave>) return MsgType::DragLeave;
            if constexpr (std::is_same_v<T, DragDrop>) return MsgType::DragDrop;
            if constexpr (std::is_same_v<T, DragFeedback>) return MsgType::DragFeedback;
            if constexpr (std::is_same_v<T, DragReverseProbe>) return MsgType::DragReverseProbe;
            if constexpr (std::is_same_v<T, DragReverseOffer>) return MsgType::DragReverseOffer;
            if constexpr (std::is_same_v<T, DragTargetHint>) return MsgType::DragTargetHint;
            return MsgType::DragPullRequest;
        }();
        Json value{{"drag_id", entry.drag_id}};
        if constexpr (requires { entry.position; }) {
            require(std::isfinite(entry.position.norm_x) && std::isfinite(entry.position.norm_y),
                    "Invalid drag coordinates");
        }
        if constexpr (requires { entry.files; }) {
            value["files"] = writeFiles(entry.files);
        }
        if constexpr (requires { entry.reason; }) {
            value["reason"] = entry.reason;
        }
        if constexpr (type == MsgType::DragDrop) {
            value["transfer_ids"] = entry.transfer_ids;
        } else if constexpr (type == MsgType::DragFeedback) {
            require(static_cast<std::size_t>(entry.result) < dragResults.size(), "Invalid drag result");
            value.update({{"state", entry.state}, {"result", dragResults[static_cast<std::size_t>(entry.result)]},
                          {"saved_paths", entry.saved_paths}});
        } else if constexpr (type == MsgType::DragReverseOffer) {
            value["ok"] = entry.ok;
        } else if constexpr (type == MsgType::DragTargetHint) {
            value.update({{"display_id", entry.display_id}, {"has_bounds", entry.has_bounds},
                          {"norm_x", entry.norm_x}, {"norm_y", entry.norm_y},
                          {"norm_w", entry.norm_w}, {"norm_h", entry.norm_h},
                          {"accepts_drop", entry.accepts_drop}, {"title", entry.title}});
        } else if constexpr (type == MsgType::DragPullRequest) {
            require(entry.items.size() <= dragFileLimit, "Too many pull items");
            auto& items = value["items"] = Json::array();
            for (const auto& item : entry.items) {
                items.push_back({{"item_id", item.item_id}, {"transfer_id", item.transfer_id}});
            }
        }
        try {
            if constexpr (requires { entry.position; }) {
                value.update({{"display_id", entry.position.display_id}, {"norm_x", entry.position.norm_x},
                              {"norm_y", entry.position.norm_y}});
            }
            static_cast<void>(readDrag(type, value));
            return makeJsonPacket(type, 0, value);
        } catch (const Json::exception& error) {
            throw std::invalid_argument(error.what());
        }
    }, message);
}

DragMessage decodeDragMessage(const Packet& packet) {
    require(isDragMessage(packet.header.type) && packet.payload.size() <= dragPayloadLimit &&
            packet.payload.size() == packet.header.payload_len, "Invalid drag packet length or type");
    try {
        return readDrag(packet.header.type, decodeJson(packet));
    } catch (const Json::exception& error) {
        throw std::invalid_argument(error.what());
    }
}

std::vector<std::uint8_t> encodeClipboardFileList(const ClipboardFileList& list) {
    require(validTransferId(list.drag_id) && !list.files.empty(), "Invalid clipboard file list");
    const auto files = writeFiles(list.files);
    static_cast<void>(readFiles(files));
    try {
        return makeJsonPacket(MsgType::DragEnter, 0, {{"drag_id", list.drag_id}, {"files", files}}).payload;
    } catch (const Json::exception& error) {
        throw std::invalid_argument(error.what());
    }
}

ClipboardFileList decodeClipboardFileList(ByteView data) {
    require(data.size() <= dragPayloadLimit, "Clipboard file list too large");
    try {
        const auto value = Json::parse(data.begin(), data.end());
        requireObject(value, 2);
        auto files = readFiles(value.at("files"));
        require(!files.empty(), "Empty clipboard file list");
        return {readId(value.at("drag_id")), std::move(files)};
    } catch (const Json::exception& error) {
        throw std::invalid_argument(error.what());
    }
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
    require(mime == clipboardTextMime || mime == clipboardPngMime || mime == clipboardFileListMime, "Unsupported clipboard MIME type");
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
    require(originLength <= 64 && mimeLength <= clipboardFileListMime.size() && dataOffset < payload.size(),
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

namespace lanremote {
namespace {
bool privacyBool(const nlohmann::json& json, const char* key, bool& out) {
    const auto it = json.find(key);
    if (it == json.end()) return true;
    if (!it->is_boolean()) return false;
    out = it->get<bool>();
    return true;
}

bool privacyString(const nlohmann::json& json, const char* key, std::string& out, std::size_t limit) {
    const auto it = json.find(key);
    if (it == json.end()) return true;
    if (!it->is_string() || it->get_ref<const std::string&>().size() > limit) return false;
    out = it->get<std::string>();
    return true;
}
} // namespace

void writePrivacyCapabilities(nlohmann::json& auth, const PrivacyCapabilities& caps) {
    auth["privacy_mode"] = {{"supported", caps.supported}, {"allowed", caps.allowed},
        {"backend", caps.backend}, {"supports_input_lock", caps.supports_input_lock},
        {"supports_audio_mute", caps.supports_audio_mute}, {"detail", caps.detail}};
}

PrivacyCapabilities readPrivacyCapabilities(const nlohmann::json& auth) {
    const auto it = auth.find("privacy_mode");
    PrivacyCapabilities caps;
    if (it == auth.end() || !it->is_object() || !privacyBool(*it, "supported", caps.supported) ||
        !privacyBool(*it, "allowed", caps.allowed) || !privacyString(*it, "backend", caps.backend, 64) ||
        !privacyBool(*it, "supports_input_lock", caps.supports_input_lock) ||
        !privacyBool(*it, "supports_audio_mute", caps.supports_audio_mute) ||
        !privacyString(*it, "detail", caps.detail, 512)) return {};
    caps.allowed = caps.allowed && caps.supported;
    return caps;
}

nlohmann::json encodePrivacyRequest(const PrivacyModeRequest& req) {
    return {{"enabled", req.enabled}, {"lock_local_input", req.lock_local_input},
        {"mute_audio", req.mute_audio}, {"all_displays", req.all_displays}};
}

std::optional<PrivacyModeRequest> decodePrivacyRequest(const nlohmann::json& json) {
    PrivacyModeRequest req;
    if (!json.is_object() || !privacyBool(json, "enabled", req.enabled) ||
        !privacyBool(json, "lock_local_input", req.lock_local_input) ||
        !privacyBool(json, "mute_audio", req.mute_audio) ||
        !privacyBool(json, "all_displays", req.all_displays)) return std::nullopt;
    return req;
}

nlohmann::json encodePrivacyState(const PrivacyModeState& state) {
    return {{"active", state.active}, {"input_locked", state.input_locked}, {"audio_muted", state.audio_muted},
        {"backend", state.backend}, {"reason", state.reason}, {"message", state.message}};
}

std::optional<PrivacyModeState> decodePrivacyState(const nlohmann::json& json) {
    PrivacyModeState state;
    if (!json.is_object() || !privacyBool(json, "active", state.active) ||
        !privacyBool(json, "input_locked", state.input_locked) ||
        !privacyBool(json, "audio_muted", state.audio_muted) ||
        !privacyString(json, "backend", state.backend, 64) ||
        !privacyString(json, "reason", state.reason, 64) ||
        !privacyString(json, "message", state.message, 512)) return std::nullopt;
    return state;
}
} // namespace lanremote
