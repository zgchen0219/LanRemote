#include "core/office_channels.hpp"

#include "core/clipboard_sync.hpp"
#include "core/staging_store.hpp"
#include "net/channel.hpp"

#include <spdlog/spdlog.h>
#include <utility>

namespace lanremote {
namespace {

using namespace std::chrono_literals;

bool isFileMessage(MsgType type) {
    return type == MsgType::FileOffer || type == MsgType::FileAccept ||
           type == MsgType::FileChunk || type == MsgType::FileComplete;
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
            bulk && (viewer || (backend && backend->supportsTargetHint()))};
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
    if (clipboard_ || drag_) {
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
        files_ = std::make_shared<FileTransferManager>(std::move(directory), [connection](const Packet& packet) {
            if (auto target = connection.lock()) {
                return target->trySendPacket(packet, 12);
            }
            return false;
        }, [this](FileTransferProgress progress) {
            if (drag_) drag_->progress(progress);
            if (options_.on_transfer) options_.on_transfer(std::move(progress));
        }, [this](TransferPurpose purpose, std::string_view drag) {
            return drag_ ? drag_->destination(purpose, drag) : std::filesystem::path{};
        }, [this](const FileOffer& offer) {
            if (!drag_) return false;
            if (offer.purpose == TransferPurpose::ClipboardStaging && (!clipboard_ || !clipboard_->enabled())) return false;
            return drag_->acceptOffer(offer);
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
        std::deque<DragMessage> messages;
        {
            std::unique_lock lock(mutex_);
            const auto pending = [this] { return clipboardChanged_ || !pendingDrag_.empty(); };
            if (drag_) ready_.wait_for(lock, stop, 50ms, pending);
            else ready_.wait(lock, stop, pending);
            if (stop.stop_requested()) return;
            publish = std::exchange(clipboardChanged_, false);
            messages.swap(pendingDrag_);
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
            if (publish && clipboard_ && !clipboard_->publish() && !stop.stop_requested()) {
                std::unique_lock lock(mutex_);
                ready_.wait_for(lock, stop, 25ms, [this] { return clipboardChanged_ || (waitingForBulk_ && (bulk_ || bulkDetached_)); });
                clipboardChanged_ = true;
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
