#pragma once

#include "core/file_transfer.hpp"

#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>

namespace lanremote {

class IClipboard;
class ClipboardSync;
class IChannel;

struct OfficeOptions {
    IClipboard* clipboard{};
    std::filesystem::path download_directory;
    std::function<void(FileTransferProgress)> on_transfer;
    bool clipboard_enabled{true};
};

// Each authenticated Control connection owns at most one OfficeChannels instance.
class OfficeChannels : public std::enable_shared_from_this<OfficeChannels> {
public:
    OfficeChannels(std::shared_ptr<IChannel> control, OfficeOptions options);
    ~OfficeChannels();

    bool attachBulk(const std::shared_ptr<IChannel>& bulk);
    void receiveClipboard(const Packet& packet, ChannelType lane);
    void publishClipboard();
    void setClipboardEnabled(bool enabled);
    std::string sendFile(const std::filesystem::path& path, std::string filename);
    void cancelFile(std::string_view id);
    void close();

private:
    void receiveBulk(Packet packet);
    void detachBulk();
    void clipboardLoop(std::stop_token stop);
    bool sendClipboard(ChannelType lane, Packet packet);

    std::shared_ptr<IChannel> control_;
    OfficeOptions options_;
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::shared_ptr<IChannel> bulk_;
    std::shared_ptr<FileTransferManager> files_;
    std::unique_ptr<ClipboardSync> clipboard_;
    bool closed_{};
    bool clipboardChanged_{};
    std::jthread clipboardWorker_;
};

} // namespace lanremote
