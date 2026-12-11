#pragma once

#include "core/drag_drop_controller.hpp"
#include "core/types.hpp"
#include "core/protocol.hpp"
#include "net/channel.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

class TlsContext;
class TrustStore;
class IClipboard;
struct FileTransferProgress;
struct FileTransferRequest;

struct ViewerOptions {
    std::string host;
    std::uint16_t port{17890};
    std::string pin;
    std::string device_name{"LanRemote Viewer"};
    std::string peer_name;
    OsType os{OsType::Unknown};
    bool remember_peer{};
    std::string expected_fingerprint;
    std::function<PreboundChannels(std::stop_token)> reconnect_connector;
    std::chrono::milliseconds reconnect_window{30000};
    std::vector<std::chrono::milliseconds> reconnect_backoffs{
        std::chrono::milliseconds{1000},
        std::chrono::milliseconds{2000},
        std::chrono::milliseconds{4000},
        std::chrono::milliseconds{8000},
    };
};

struct ViewerStats {
    double rtt_ms{};
    double fps{};
    double bitrate_kbps{};
    std::string backend;
    std::string input_backend{};
    std::string decoder_backend{};
    TransportKind transport_kind{TransportKind::LanTls};
    double loss_rate{};
    std::string remote_app_version;
    int video_width{};
    int video_height{};
};

struct ViewerCallbacks {
    std::function<void(RawVideoFrame)> onFrame;
    std::function<void(bool, bool)> onCursorOffload; // Offloaded and embedded flags.
    std::function<void(CursorShape)> onCursorShape;
    std::function<void(std::vector<DisplayInfo>)> onConnected;
    std::function<void(int, std::string)> onReconnecting; // attempt > 0 while reconnecting, 0 when recovered.
    std::function<void(std::string)> onDisconnected;
    std::function<void(ViewerStats)> onStats;
    std::function<bool(const std::string&, const std::string&)> onVerifyPeerFingerprint;
    std::function<bool()> onRememberPeer;
    std::function<void(FileTransferProgress)> onTransferProgress;
    std::function<void(DragFeedback)> onDragFeedback{};
    std::function<void(DragReverseOffer)> onReverseOffer{};
    std::function<void(DragTargetHint)> onDragTargetHint{};
    std::function<void(FileListResponse)> onRemoteFileList{};
    std::function<void()> onClipboardFilesTooLarge{};
    bool nativeVideoOutput{};
    std::function<void(PrivacyModeState)> onPrivacyStateChanged{};
};

class SessionViewer {
public:
    SessionViewer(const TlsContext& identity, TrustStore& trust, ViewerCallbacks callbacks);
    ~SessionViewer();

    // Callbacks run on a background thread. A fingerprint decision must be able to finish
    // while the owner is disconnecting.
    void connect(ViewerOptions options);
    void connect(ViewerOptions options, PreboundChannels channels);
    void disconnect();
    void sendMouseEvent(const MouseEvent& event);
    void sendKeyEvent(const KeyEvent& event);
    void requestIdr();
    void selectDisplay(std::uint32_t id, int bitrate_kbps, int max_fps, int max_width = 0, int max_height = 0,
                       std::string_view quality_mode = "clarity");
    PrivacyCapabilities peerPrivacyCapabilities() const;
    PrivacyModeState privacyState() const;
    bool setPrivacyMode(const PrivacyModeRequest& request);
    OsType remoteOs() const noexcept;
    std::string peerFingerprint() const;
    std::string remoteHostName() const;
    TransportKind transportKind() const noexcept;

    // Setup before connect(). Keep the clipboard adapter alive until disconnect() returns.
    void setClipboard(IClipboard* clipboard);
    void setDownloadDirectory(std::filesystem::path directory);
    void setClipboardEnabled(bool enabled);
    void clipboardChanged();
    std::string sendFile(const std::filesystem::path& path, std::string filename = {});
    std::string sendFile(const FileTransferRequest& request);
    void cancelFile(std::string_view transfer_id);
    bool peerSupportsRemoteFilePull() const;
    std::string requestRemoteFileList(const std::string& path = {});
    bool requestRemoteDownload(const std::vector<std::string>& paths, std::filesystem::path directory = {});
    bool peerSupportsDragDrop() const;
    bool peerSupportsReverseDrag() const;
    bool probeReverseDrag(const DragReverseProbe& probe);
    bool pullReverseDrag(std::string_view drag, ReversePullCallback completion);
    ReversePullResult finishReverseDrag(std::string_view drag, bool save);
    void cancelReverseDrag(std::string_view drag);
    DndBackend peerDragBackend() const;
    bool sendDragEnter(const DragEnter& message);
    bool sendDragMove(const DragMove& message);
    bool sendDragLeave(const DragLeave& message);
    bool sendDragDrop(const DragDrop& message);
    bool openDropDirectory(std::string_view drag_id);

private:
    bool sendDrag(const DragMessage& message, bool required);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
