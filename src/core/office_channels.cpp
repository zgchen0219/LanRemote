#include "core/office_channels.hpp"

#include "core/clipboard_sync.hpp"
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

OfficeChannels::OfficeChannels(std::shared_ptr<IChannel> control, OfficeOptions options)
    : control_(std::move(control)), options_(std::move(options)) {
    if (options_.clipboard) {
        clipboard_ = std::make_unique<ClipboardSync>(*options_.clipboard, [this](ChannelType lane, Packet packet) {
            return sendClipboard(lane, std::move(packet));
        });
        clipboard_->setEnabled(options_.clipboard_enabled);
        clipboardWorker_ = std::jthread([this](std::stop_token stop) { clipboardLoop(stop); });
    }
}

OfficeChannels::~OfficeChannels() { close(); }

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
        }, options_.on_transfer);
        bulk_ = bulk;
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
    return true;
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
}

std::string OfficeChannels::sendFile(const std::filesystem::path& path, std::string filename) {
    std::shared_ptr<FileTransferManager> files;
    {
        std::lock_guard lock(mutex_);
        files = files_;
    }
    if (!files) {
        throw std::runtime_error("The file transfer channel is not connected");
    }
    return files->sendFile(path, std::move(filename));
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
}

void OfficeChannels::clipboardLoop(std::stop_token stop) {
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock(mutex_);
            if (!ready_.wait(lock, stop, [this] { return clipboardChanged_; })) {
                return;
            }
            clipboardChanged_ = false;
        }
        try {
            if (!clipboard_->publish() && !stop.stop_requested()) {
                // A new change may replace the pending clipboard while the transport drains.
                std::unique_lock lock(mutex_);
                ready_.wait_for(lock, stop, 25ms, [this] { return clipboardChanged_; });
                clipboardChanged_ = true;
            }
        } catch (const std::exception& error) {
            spdlog::debug("Clipboard content skipped: {}", error.what());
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
        connection = lane == ChannelType::Bulk ? bulk_ : control_;
    }
    // There may be only a Control connection when interoperating with a previous release.
    return !connection || connection->trySendPacket(std::move(packet));
}

} // namespace lanremote
