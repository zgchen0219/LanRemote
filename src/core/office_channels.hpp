#pragma once

#include "core/drag_drop_controller.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

namespace lanremote {

class IClipboard;
class IDragDropBackend;
class ClipboardSync;
class IChannel;
class StagingStore;

struct OfficeOptions {
    IClipboard* clipboard{};
    std::filesystem::path download_directory;
    std::function<void(FileTransferProgress)> on_transfer;
    bool clipboard_enabled{true};
    OfficeCapabilities local_capabilities{};
    OfficeCapabilities peer_capabilities{};
    std::filesystem::path staging_root{};
    DragDropController::Callbacks drag_callbacks{};
    std::chrono::milliseconds delivery_timeout{10000};
    bool expect_bulk{false};
};

OfficeCapabilities localOfficeCapabilities(const IClipboard* clipboard, bool bulk,
                                           const IDragDropBackend* backend, bool viewer = false);

// Each authenticated Control connection owns at most one OfficeChannels instance.
class OfficeChannels : public std::enable_shared_from_this<OfficeChannels> {
public:
    OfficeChannels(std::shared_ptr<IChannel> control, OfficeOptions options);
    ~OfficeChannels();

    void markBulkUnavailable();
    bool attachBulk(const std::shared_ptr<IChannel>& bulk);
    bool hasBulk() const;
    bool remoteFilePullAvailable() const;
    bool requestRemoteDownload(const FileDownloadRequest& request, std::filesystem::path directory);
    void receiveRemoteFileRequest(const Packet& packet);
    void noteRemoteFileResponse(const FileListResponse& response);
    void receiveDragMessage(const Packet& packet);
    DragDropController* dragController() const { return drag_.get(); }
    bool canSendDrag() const;
    bool canReverseDrag() const;
    bool reverseNegotiated() const;
    DndBackend peerDragBackend() const { return options_.peer_capabilities.backend; }
    std::string sendFile(const FileTransferRequest& request);
    void receiveClipboard(const Packet& packet, ChannelType lane);
    void publishClipboard();
    void setClipboardEnabled(bool enabled);
    std::string sendFile(const std::filesystem::path& path, std::string filename);
    void cancelFile(std::string_view id);
    void close();

private:
    void serviceRemoteFileRequest(const RemoteFileMessage& message, std::stop_token stop);
    void queueRemoteFileReply(FileListResponse response);
    bool flushRemoteFileReplies();
    void sendRemoteFileError(std::string id, std::string message);
    std::filesystem::path defaultDestination(const FileOffer& offer, const std::filesystem::path& directory);
    void consumeDownloadLocked(const std::string& id);
    void receiveBulk(Packet packet);
    void detachBulk();
    std::shared_ptr<FileTransferManager> fileManager();
    void clipboardLoop(std::stop_token stop);
    bool sendClipboard(ChannelType lane, Packet packet);

    std::shared_ptr<IChannel> control_;
    OfficeOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable_any ready_;
    std::shared_ptr<IChannel> bulk_;
    std::shared_ptr<FileTransferManager> files_;
    std::unique_ptr<StagingStore> staging_;
    std::unique_ptr<DragDropController> drag_;
    std::unique_ptr<ClipboardSync> clipboard_;
    const std::chrono::steady_clock::time_point createdAt_{std::chrono::steady_clock::now()};
    bool bulkDetached_{};
    bool waitingForBulk_{};
    bool closed_{};
    bool clipboardChanged_{};
    struct DownloadBatch {
        std::filesystem::path directory;
        std::size_t remaining;
    };
    std::map<std::string, DownloadBatch> downloads_;
    std::deque<RemoteFileMessage> pendingRemoteFiles_;
    std::deque<Packet> pendingRemoteReplies_;
    std::deque<DragMessage> pendingDrag_;
    std::jthread clipboardWorker_;
};

} // namespace lanremote
