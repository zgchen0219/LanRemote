#pragma once

#include "core/types.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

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
    FileOffer = 0x0050, FileAccept = 0x0051, FileChunk = 0x0052, FileComplete = 0x0053,
    FileListRequest = 0x0054, FileListResponse = 0x0055, FileDownloadRequest = 0x0056,
    DragEnter = 0x0060, DragMove = 0x0061, DragLeave = 0x0062, DragDrop = 0x0063,
    DragFeedback = 0x0064, DragReverseProbe = 0x0065, DragReverseOffer = 0x0066, DragPullRequest = 0x0067,
    DragTargetHint = 0x0068,
    TunnelData = 0x0070, TunnelEof = 0x0071, TunnelClose = 0x0072,
    PrivacyModeRequest = 0x0080, PrivacyModeState = 0x0081
};

inline constexpr std::size_t privacyPayloadLimit = 4096;
constexpr bool isPrivacyMessage(MsgType type) {
    return type == MsgType::PrivacyModeRequest || type == MsgType::PrivacyModeState;
}

struct PrivacyCapabilities {
    bool supported{};
    bool allowed{};
    std::string backend{"none"};
    bool supports_input_lock{};
    bool supports_audio_mute{};
    std::string detail;
    bool operator==(const PrivacyCapabilities&) const = default;
};

struct PrivacyModeRequest {
    bool enabled{};
    bool lock_local_input{true};
    bool mute_audio{true};
    bool all_displays{true};
    bool operator==(const PrivacyModeRequest&) const = default;
};

struct PrivacyModeState {
    bool active{};
    bool input_locked{};
    bool audio_muted{};
    std::string backend{"none"};
    std::string reason{"idle"};
    std::string message;
    bool operator==(const PrivacyModeState&) const = default;
};

void writePrivacyCapabilities(nlohmann::json& auth_result, const PrivacyCapabilities& caps);
PrivacyCapabilities readPrivacyCapabilities(const nlohmann::json& auth_result);
nlohmann::json encodePrivacyRequest(const PrivacyModeRequest& req);
std::optional<PrivacyModeRequest> decodePrivacyRequest(const nlohmann::json& json);
nlohmann::json encodePrivacyState(const PrivacyModeState& state);
std::optional<PrivacyModeState> decodePrivacyState(const nlohmann::json& json);

inline constexpr std::size_t tunnelMaxChunkSize = 32U * 1024;
inline constexpr auto tunnelKeepaliveInterval = std::chrono::seconds{5};
inline constexpr std::uint32_t sshTunnelId = 1;

constexpr bool isTunnelMessage(MsgType type) {
    return type >= MsgType::TunnelData && type <= MsgType::TunnelClose;
}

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

inline constexpr std::size_t dragPayloadLimit = 16 * 1024;
inline constexpr std::size_t dragFileLimit = 64;

inline constexpr std::size_t remoteFilePayloadLimit = 256 * 1024;
inline constexpr std::size_t remoteFileListLimit = 500;
constexpr bool isRemoteFileMessage(MsgType type) {
    return type >= MsgType::FileListRequest && type <= MsgType::FileDownloadRequest;
}

constexpr bool isDragMessage(MsgType type) {
    return type >= MsgType::DragEnter && type <= MsgType::DragTargetHint;
}
bool validTransferId(std::string_view id);

enum class DndBackend { None, MacOS, X11, WaylandFallback };
struct OfficeCapabilities {
    bool dnd{};
    bool reverse{};
    bool file_clipboard{};
    DndBackend backend{};
    bool target_hint{};
    bool remote_file_pull{};
};

void writeOfficeCapabilities(nlohmann::json& handshake, OfficeCapabilities caps);
OfficeCapabilities readOfficeCapabilities(const nlohmann::json& handshake);

struct RemoteFileEntry {
    std::string name;
    std::string path;
    bool is_dir{};
    std::uint64_t size{};
    std::int64_t mtime_sec{};
    bool operator==(const RemoteFileEntry&) const = default;
};

struct FileListRequest {
    std::string req_id;
    std::string path;
    bool operator==(const FileListRequest&) const = default;
};

struct FileListResponse {
    std::string req_id;
    bool ok{};
    std::string current_path;
    std::string parent_path;
    std::vector<RemoteFileEntry> entries;
    bool truncated{};
    std::string error;
    bool operator==(const FileListResponse&) const = default;
};

struct FileDownloadRequest {
    std::string req_id;
    std::vector<std::string> paths;
    bool operator==(const FileDownloadRequest&) const = default;
};

using RemoteFileMessage = std::variant<FileListRequest, FileListResponse, FileDownloadRequest>;
Packet encodeRemoteFileMessage(const RemoteFileMessage& message);
RemoteFileMessage decodeRemoteFileMessage(const Packet& packet);

struct DragPosition {
    std::uint32_t display_id{};
    double norm_x{};
    double norm_y{};
    bool operator==(const DragPosition&) const = default;
};

struct DragFile {
    std::string item_id;
    std::string filename;
    std::uint64_t size{};
    bool operator==(const DragFile&) const = default;
};

struct DragEnter {
    std::string drag_id;
    DragPosition position;
    std::vector<DragFile> files;
    bool operator==(const DragEnter&) const = default;
};
struct DragMove {
    std::string drag_id;
    DragPosition position;
    bool operator==(const DragMove&) const = default;
};
struct DragLeave {
    std::string drag_id;
    std::string reason;
    bool operator==(const DragLeave&) const = default;
};
struct DragDrop {
    std::string drag_id;
    DragPosition position;
    std::vector<std::string> transfer_ids;
    bool operator==(const DragDrop&) const = default;
};

enum class DragResult { Pending, Delivered, FallbackPaste, FallbackDefault, Failed };
struct DragFeedback {
    std::string drag_id;
    std::string state;
    DragResult result{};
    std::vector<std::string> saved_paths;
    std::string reason;
    bool operator==(const DragFeedback&) const = default;
};
inline constexpr auto reverseDragProbeTimeout = std::chrono::milliseconds{1200};

struct DragReverseProbe {
    std::string drag_id;
    DragPosition position;
    bool operator==(const DragReverseProbe&) const = default;
};
struct DragReverseOffer {
    std::string drag_id;
    bool ok{};
    std::vector<DragFile> files;
    std::string reason;
    bool operator==(const DragReverseOffer&) const = default;
};
struct DragPullItem {
    std::string item_id;
    std::string transfer_id;
    bool operator==(const DragPullItem&) const = default;
};
struct DragPullRequest {
    std::string drag_id;
    std::vector<DragPullItem> items;
    bool operator==(const DragPullRequest&) const = default;
};
struct DragTargetHint {
    std::string drag_id;
    std::uint32_t display_id{};
    bool has_bounds{};
    double norm_x{};
    double norm_y{};
    double norm_w{};
    double norm_h{};
    bool accepts_drop{true};
    std::string title;
    bool operator==(const DragTargetHint&) const = default;
};

using DragMessage = std::variant<DragEnter, DragMove, DragLeave, DragDrop, DragFeedback,
                                 DragReverseProbe, DragReverseOffer, DragPullRequest, DragTargetHint>;

std::string truncateDragTargetTitle(std::string_view title);

Packet encodeDragMessage(const DragMessage& message);
DragMessage decodeDragMessage(const Packet& packet);

struct ClipboardFileList {
    std::string drag_id;
    std::vector<DragFile> files;
};
std::vector<std::uint8_t> encodeClipboardFileList(const ClipboardFileList& list);
ClipboardFileList decodeClipboardFileList(ByteView data);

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
inline constexpr std::string_view clipboardFileListMime = "application/x-lanremote-filelist+json";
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
