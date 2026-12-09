#include "core/office_channels.hpp"

#include "core/clipboard_sync.hpp"
#include "core/staging_store.hpp"
#include "net/channel.hpp"

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

namespace lanremote {
namespace {

using namespace std::chrono_literals;

bool isFileMessage(MsgType type) {
    return type == MsgType::FileOffer || type == MsgType::FileAccept ||
           type == MsgType::FileChunk || type == MsgType::FileComplete;
}

namespace fs = std::filesystem;

bool validFileText(const std::string& value) {
    try {
        static_cast<void>(nlohmann::json(value).dump());
        return true;
    } catch (const nlohmann::json::exception&) {
        return false;
    }
}

FileListResponse listRemoteDirectory(const FileListRequest& request, std::stop_token stop) {
    const auto* envHome = std::getenv("HOME");
    const fs::path home = envHome && *envHome ? fs::path(envHome) : fs::current_path();
    fs::path path(request.path);
    if (request.path.empty() || request.path == "~") path = home;
    else if (request.path.starts_with("~/")) path = home / request.path.substr(2);
    else if (!path.is_absolute()) path = home / path;
    path = fs::absolute(path).lexically_normal();
    const auto current = path.string();
    if (current.size() > 4096 || !validFileText(current) || ::access(path.c_str(), R_OK | X_OK) != 0 ||
        !fs::is_directory(fs::symlink_status(path))) {
        return {request.req_id, false, {}, {}, {}, false, "Could not access the requested directory"};
    }

    const auto order = [](const RemoteFileEntry& a, const RemoteFileEntry& b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        return a.name < b.name;
    };
    std::multiset<RemoteFileEntry, decltype(order)> best(order);
    bool truncated{};
    for (const auto& entry : fs::directory_iterator(path, fs::directory_options::skip_permission_denied)) {
        if (stop.stop_requested()) break;
        const auto filename = entry.path().filename().string();
        const auto full = entry.path().string();
        if (full.size() > 4096 || !validFileText(full)) continue;
        std::error_code error;
        const auto status = entry.symlink_status(error);
        if (error || (!fs::is_directory(status) && !fs::is_regular_file(status))) continue;
        struct stat info{};
        if (::lstat(entry.path().c_str(), &info) != 0 || (!S_ISDIR(info.st_mode) && !S_ISREG(info.st_mode))) continue;
        const bool directory = S_ISDIR(info.st_mode);
        best.insert({filename, full, directory, directory ? 0u : static_cast<std::uint64_t>(info.st_size),
                     static_cast<std::int64_t>(info.st_mtime)});
        if (best.size() > remoteFileListLimit) {
            best.erase(std::prev(best.end()));
            truncated = true;
        }
    }
    const auto parent = path.parent_path();
    FileListResponse reply{request.req_id, true, current, parent == path ? "" : parent.string(), {}, truncated, {}};
    // Budget the actual JSON string encoding, including escaping of path bytes.
    auto budget = remoteFilePayloadLimit - nlohmann::json(current).dump().size()
                  - nlohmann::json(reply.parent_path).dump().size() - 256;
    for (const auto& entry : best) {
        const auto bytes = nlohmann::json(entry.name).dump().size() + nlohmann::json(entry.path).dump().size() + 128;
        if (bytes > budget) {
            reply.truncated = true;
            break;
        }
        budget -= bytes;
        reply.entries.push_back(entry);
    }
    return reply;
}

} // namespace

OfficeCapabilities localOfficeCapabilities(const IClipboard* clipboard, bool bulk,
                                           const IDragDropBackend* backend, bool viewer) {
    const auto name = backend ? backend->backendName() : std::string_view{};
    auto kind = DndBackend::None;
    if (name == "macos") kind = DndBackend::MacOS;
    else if (name == "x11") kind = DndBackend::X11;
    else if (name == "wayland-fallback") kind = DndBackend::WaylandFallback;
    return {bulk && (viewer || (backend && backend->supportsOutboundDelivery())),
            bulk && (viewer || (backend && backend->supportsReverseCapture())),
            bulk && clipboard && clipboard->supportsFileClipboard(), kind,
            bulk && (viewer || (backend && backend->supportsTargetHint())), bulk};
}

OfficeChannels::OfficeChannels(std::shared_ptr<IChannel> control, OfficeOptions options)
    : control_(std::move(control)), options_(std::move(options)) {
    const auto& local = options_.local_capabilities;
    const auto& peer = options_.peer_capabilities;
    const bool fileClipboard = local.file_clipboard && peer.file_clipboard && options_.clipboard;
    if ((local.dnd && peer.dnd) || (local.reverse && peer.reverse) || fileClipboard) {
        try {
            staging_ = options_.staging_root.empty() ? std::make_unique<StagingStore>()
                                                    : std::make_unique<StagingStore>(options_.staging_root);
            auto directory = options_.download_directory.empty() ? FileTransferManager::defaultDownloadDirectory()
                                                                 : options_.download_directory;
            auto callbacks = std::move(options_.drag_callbacks);
            callbacks.send_control = [this](const Packet& packet) { return sendClipboard(ChannelType::Control, packet); };
            callbacks.files = [this] { return fileManager(); };
            callbacks.write_clipboard = [this](DragDropController::Paths paths, std::uint64_t revision) {
                if (clipboard_ && clipboard_->enabled()) options_.clipboard->writeFiles({std::move(paths), revision});
            };
            drag_ = std::make_unique<DragDropController>(*staging_, generateRandomHex(16), std::move(directory),
                                                        local, peer, std::move(callbacks),
                                                        DragDropController::Clock::now, options_.delivery_timeout);
        } catch (const std::exception& error) {
            spdlog::debug("Staged transfers unavailable: {}", error.what());
        }
    }
    if (options_.clipboard) {
        ClipboardSync::FileCallbacks files;
        if (fileClipboard && drag_) {
            files.register_files = [this](const ClipboardFiles& snapshot) {
                return drag_->registerFiles(snapshot.paths, TransferPurpose::ClipboardStaging);
            };
            files.receive_files = [this](const ClipboardFileList& list, std::uint64_t revision) {
                drag_->pullClipboard(list, revision);
            };
            files.replace_files = [this] { drag_->cancelIncomingClipboard(); };
        }
        clipboard_ = std::make_unique<ClipboardSync>(*options_.clipboard, [this](ChannelType lane, Packet packet) {
            return sendClipboard(lane, std::move(packet));
        }, std::move(files));
        clipboard_->setEnabled(options_.clipboard_enabled);
    }
    if (clipboard_ || drag_ || (local.remote_file_pull && peer.remote_file_pull)) {
        clipboardWorker_ = std::jthread([this](std::stop_token stop) { clipboardLoop(stop); });
    }
}

OfficeChannels::~OfficeChannels() { close(); }

void OfficeChannels::markBulkUnavailable() {
    std::lock_guard lock(mutex_);
    bulkDetached_ = true;
    ready_.notify_one();
}

bool OfficeChannels::attachBulk(const std::shared_ptr<IChannel>& bulk) {
    {
        std::lock_guard lock(mutex_);
        if (closed_ || bulk_) {
            return false;
        }
        auto directory = options_.download_directory.empty()
            ? FileTransferManager::defaultDownloadDirectory() : options_.download_directory;
        const std::weak_ptr<IChannel> connection = bulk;
        files_ = std::make_shared<FileTransferManager>(directory, [connection](const Packet& packet) {
            if (auto target = connection.lock()) {
                return target->trySendPacket(packet, 12);
            }
            return false;
        }, [this](FileTransferProgress progress) {
            if (!progress.incoming && !progress.offered && progress.purpose == TransferPurpose::Default &&
                !progress.drag_id.empty() && progress.state == FileTransferState::Failed) {
                sendRemoteFileError(progress.drag_id, "Could not send one of the requested files");
            }
            if (drag_) drag_->progress(progress);
            if (options_.on_transfer) options_.on_transfer(std::move(progress));
        }, [this](TransferPurpose purpose, std::string_view drag) {
            return drag_ ? drag_->destination(purpose, drag) : std::filesystem::path{};
        }, [this](const FileOffer& offer) {
            if (!drag_) return false;
            if (offer.purpose == TransferPurpose::ClipboardStaging && (!clipboard_ || !clipboard_->enabled())) return false;
            return drag_->acceptOffer(offer);
        }, [this, directory](const FileOffer& offer) {
            return defaultDestination(offer, directory);
        });
        bulk_ = bulk;
        bulkDetached_ = false;
    }
    const auto weak = weak_from_this();
    try {
        bulk->startAsync([weak](Packet packet) {
            if (auto self = weak.lock()) {
                self->receiveBulk(std::move(packet));
            }
        }, [weak](std::string) {
            if (auto self = weak.lock()) {
                self->detachBulk();
            }
        });
    } catch (...) {
        detachBulk();
        throw;
    }
    ready_.notify_one();
    return true;
}

bool OfficeChannels::canSendDrag() const {
    std::lock_guard lock(mutex_);
    return !closed_ && files_ && drag_ && options_.local_capabilities.dnd && options_.peer_capabilities.dnd;
}

bool OfficeChannels::canReverseDrag() const {
    std::lock_guard lock(mutex_);
    return !closed_ && files_ && reverseNegotiated();
}

bool OfficeChannels::reverseNegotiated() const {
    return drag_ && options_.local_capabilities.reverse && options_.peer_capabilities.reverse;
}

bool OfficeChannels::hasBulk() const {
    std::lock_guard lock(mutex_);
    return !closed_ && files_;
}

bool OfficeChannels::remoteFilePullAvailable() const {
    return options_.local_capabilities.remote_file_pull && options_.peer_capabilities.remote_file_pull && hasBulk();
}

bool OfficeChannels::requestRemoteDownload(const FileDownloadRequest& request, fs::path directory) {
    auto packet = encodeRemoteFileMessage(request);
    if ((!directory.empty() && !directory.is_absolute()) || !remoteFilePullAvailable()) return false;
    {
        std::lock_guard lock(mutex_);
        if (closed_ || !files_ || downloads_.size() >= 32) return false;
        if (!downloads_.emplace(request.req_id, DownloadBatch{std::move(directory), request.paths.size()}).second) return false;
    }
    if (control_->trySendPacket(std::move(packet))) return true;
    std::lock_guard lock(mutex_);
    downloads_.erase(request.req_id);
    return false;
}

void OfficeChannels::consumeDownloadLocked(const std::string& id) {
    const auto batch = downloads_.find(id);
    if (batch != downloads_.end() && --batch->second.remaining == 0) downloads_.erase(batch);
}

void OfficeChannels::noteRemoteFileResponse(const FileListResponse& response) {
    if (!response.ok) {
        std::lock_guard lock(mutex_);
        consumeDownloadLocked(response.req_id);
    }
}

fs::path OfficeChannels::defaultDestination(const FileOffer& offer, const fs::path& directory) {
    if (offer.drag_id.empty() || !options_.local_capabilities.remote_file_pull ||
        !options_.peer_capabilities.remote_file_pull || options_.drag_callbacks.accept_forward) return directory;
    std::lock_guard lock(mutex_);
    const auto batch = downloads_.find(offer.drag_id);
    if (batch == downloads_.end()) return {};
    auto destination = batch->second.directory.empty() ? directory : batch->second.directory;
    consumeDownloadLocked(offer.drag_id);
    return destination;
}

void OfficeChannels::receiveRemoteFileRequest(const Packet& packet) {
    if (!options_.local_capabilities.remote_file_pull || !options_.peer_capabilities.remote_file_pull ||
        !options_.drag_callbacks.accept_forward || packet.header.type == MsgType::FileListResponse) return;
    auto message = decodeRemoteFileMessage(packet);
    std::unique_lock lock(mutex_);
    if (closed_ || bulkDetached_ || (!files_ && !options_.expect_bulk)) return;
    if (pendingRemoteFiles_.size() >= 16) {
        if (!files_) return;
        lock.unlock();
        // Drop excess requests as a unit. A status with an empty error path
        // and one notice per rejected file lets the Viewer retire the batch.
        const auto* download = std::get_if<FileDownloadRequest>(&message);
        const auto count = download ? download->paths.size() : 1;
        const auto id = std::visit([](const auto& request) { return request.req_id; }, message);
        for (std::size_t i = 0; i < count; ++i) sendRemoteFileError(id, "Remote file request queue is busy");
        return;
    }
    pendingRemoteFiles_.push_back(std::move(message));
    ready_.notify_one();
}

void OfficeChannels::queueRemoteFileReply(FileListResponse response) {
    auto packet = encodeRemoteFileMessage(response);
    std::lock_guard lock(mutex_);
    if (closed_ || !files_ || pendingRemoteReplies_.size() >= 1024) return;
    pendingRemoteReplies_.push_back(std::move(packet));
    ready_.notify_one();
}

bool OfficeChannels::flushRemoteFileReplies() {
    std::lock_guard lock(mutex_);
    while (!pendingRemoteReplies_.empty() && !closed_) {
        if (!control_->trySendPacket(pendingRemoteReplies_.front())) return false;
        pendingRemoteReplies_.pop_front();
    }
    return true;
}

void OfficeChannels::sendRemoteFileError(std::string id, std::string message) {
    queueRemoteFileReply({std::move(id), false, {}, {}, {}, false, std::move(message)});
}

void OfficeChannels::serviceRemoteFileRequest(const RemoteFileMessage& message, std::stop_token stop) {
    if (stop.stop_requested() || !remoteFilePullAvailable()) return;
    if (const auto* list = std::get_if<FileListRequest>(&message)) {
        try {
            auto reply = listRemoteDirectory(*list, stop);
            if (!stop.stop_requested()) queueRemoteFileReply(std::move(reply));
        } catch (const std::exception&) {
            sendRemoteFileError(list->req_id, "Could not read the requested directory");
        }
    } else if (const auto* request = std::get_if<FileDownloadRequest>(&message)) {
        const auto files = fileManager();
        if (!files) return;
        for (const auto& name : request->paths) {
            if (stop.stop_requested()) return;
            std::error_code error;
            const fs::path path(name);
            if (!fs::is_regular_file(fs::status(path, error))) {
                sendRemoteFileError(request->req_id, "Requested item is not an accessible regular file");
                continue;
            }
            try {
                // The transfer worker rechecks the opened descriptor with fstat.
                files->sendFile({path, path.filename().string(), TransferPurpose::Default, request->req_id, {}, {}});
            } catch (const std::exception&) {
                sendRemoteFileError(request->req_id, "Could not queue a requested file");
            }
        }
    }
}

void OfficeChannels::receiveDragMessage(const Packet& packet) {
    if (!drag_) return;
    try {
        auto message = decodeDragMessage(packet);
        // Keep source-file opens and native callbacks off the Control reader.
        std::lock_guard lock(mutex_);
        if (closed_) return;
        const auto* move = std::get_if<DragMove>(&message);
        const auto* previous = pendingDrag_.empty() ? nullptr : std::get_if<DragMove>(&pendingDrag_.back());
        if (move && previous && previous->drag_id == move->drag_id) {
            pendingDrag_.back() = std::move(message);
        } else if (pendingDrag_.size() < 64 || (!move && pendingDrag_.size() < 72)) {
            pendingDrag_.push_back(std::move(message));
        }
        ready_.notify_one();
    } catch (const std::exception& error) {
        spdlog::debug("Drag payload dropped: {}", error.what());
    }
}

void OfficeChannels::receiveClipboard(const Packet& packet, ChannelType lane) {
    const bool small = packet.payload.size() <= clipboardControlLimit;
    if (!clipboard_ || (lane == ChannelType::Control) != small) {
        return;
    }
    try {
        clipboard_->receive(packet.payload);
    } catch (const std::exception& error) {
        spdlog::debug("Clipboard payload dropped: {}", error.what());
    }
}

void OfficeChannels::receiveBulk(Packet packet) {
    if (packet.header.type == MsgType::ClipboardSync) {
        receiveClipboard(packet, ChannelType::Bulk);
        return;
    }
    std::shared_ptr<FileTransferManager> files;
    std::shared_ptr<IChannel> bulk;
    {
        std::lock_guard lock(mutex_);
        files = files_;
        bulk = bulk_;
    }
    if (files && isFileMessage(packet.header.type) && !files->receive(std::move(packet)) && bulk) {
        bulk->cancel();
    }
}

void OfficeChannels::publishClipboard() {
    if (!clipboard_) {
        return;
    }
    if (drag_) {
        drag_->invalidateClipboardFiles();
        drag_->cancelIncomingClipboard();
    }
    {
        std::lock_guard lock(mutex_);
        clipboardChanged_ = true;
    }
    ready_.notify_one();
}

void OfficeChannels::setClipboardEnabled(bool enabled) {
    if (clipboard_) {
        clipboard_->setEnabled(enabled);
    }
    if (!enabled && drag_) {
        drag_->invalidateClipboardFiles();
        drag_->cancelIncomingClipboard();
    }
}

std::shared_ptr<FileTransferManager> OfficeChannels::fileManager() {
    std::lock_guard lock(mutex_);
    return files_;
}

std::string OfficeChannels::sendFile(const std::filesystem::path& path, std::string filename) {
    auto files = fileManager();
    if (!files) throw std::runtime_error("The file transfer channel is not connected");
    return files->sendFile(path, std::move(filename));
}

std::string OfficeChannels::sendFile(const FileTransferRequest& request) {
    if (request.purpose != TransferPurpose::Default &&
        (request.purpose != TransferPurpose::DndStaging || !options_.local_capabilities.dnd ||
         !options_.peer_capabilities.dnd || !drag_)) {
        throw std::runtime_error("The peer did not negotiate staged drag transfers");
    }
    auto files = fileManager();
    if (!files) throw std::runtime_error("The file transfer channel is not connected");
    return files->sendFile(request);
}

void OfficeChannels::cancelFile(std::string_view id) {
    std::shared_ptr<FileTransferManager> files;
    {
        std::lock_guard lock(mutex_);
        files = files_;
    }
    if (files) {
        files->cancel(id);
    }
}

void OfficeChannels::detachBulk() {
    std::shared_ptr<IChannel> bulk;
    std::shared_ptr<FileTransferManager> files;
    {
        std::lock_guard lock(mutex_);
        bulkDetached_ = true;
        ready_.notify_one();
        bulk = std::exchange(bulk_, {});
        files = std::exchange(files_, {});
        downloads_.clear();
        pendingRemoteFiles_.clear();
        pendingRemoteReplies_.clear();
    }
    if (files) {
        files->close();
    }
    if (bulk) {
        bulk->close();
    }
}

void OfficeChannels::close() {
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return;
        }
        closed_ = true;
    }
    setClipboardEnabled(false);
    clipboardWorker_.request_stop();
    ready_.notify_all();
    if (clipboardWorker_.joinable()) {
        clipboardWorker_.join();
    }
    detachBulk();
    if (drag_) drag_->reset();
}

void OfficeChannels::clipboardLoop(std::stop_token stop) {
    auto nextPrune = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
        bool publish{};
        std::deque<RemoteFileMessage> requests;
        std::deque<DragMessage> messages;
        {
            std::unique_lock lock(mutex_);
            const auto pending = [this] {
                return clipboardChanged_ || !pendingDrag_.empty() ||
                       (files_ && (!pendingRemoteFiles_.empty() || !pendingRemoteReplies_.empty()));
            };
            if (drag_) ready_.wait_for(lock, stop, 50ms, pending);
            else ready_.wait(lock, stop, pending);
            if (stop.stop_requested()) return;
            publish = std::exchange(clipboardChanged_, false);
            messages.swap(pendingDrag_);
            if (files_) requests.swap(pendingRemoteFiles_);
        }
        try {
            if (drag_) {
                for (const auto& message : messages) drag_->receive(message);
                drag_->tick();
                const auto now = std::chrono::steady_clock::now();
                if (now >= nextPrune) {
                    nextPrune = now + 1min;
                    staging_->pruneExpired();
                }
            }
            for (const auto& request : requests) serviceRemoteFileRequest(request, stop);
            if (publish && clipboard_ && !clipboard_->publish() && !stop.stop_requested()) {
                std::unique_lock lock(mutex_);
                ready_.wait_for(lock, stop, 25ms, [this] { return clipboardChanged_ || (waitingForBulk_ && (bulk_ || bulkDetached_)); });
                clipboardChanged_ = true;
            }
            if (!flushRemoteFileReplies()) {
                std::unique_lock lock(mutex_);
                ready_.wait_for(lock, stop, 25ms, [this] { return clipboardChanged_ || !pendingDrag_.empty(); });
            }
        } catch (const std::exception& error) {
            spdlog::debug("Office channel work skipped: {}", error.what());
        }
    }
}

bool OfficeChannels::sendClipboard(ChannelType lane, Packet packet) {
    std::shared_ptr<IChannel> connection;
    {
        std::lock_guard lock(mutex_);
        if (closed_) {
            return true;
        }
        waitingForBulk_ = lane == ChannelType::Bulk && !bulk_ && options_.expect_bulk && !bulkDetached_ &&
                          std::chrono::steady_clock::now() - createdAt_ < 5s;
        if (waitingForBulk_) return false;
        connection = lane == ChannelType::Bulk ? bulk_ : control_;
    }
    // There may be only a Control connection when interoperating with a previous release.
    return !connection || connection->trySendPacket(std::move(packet));
}

} // namespace lanremote
