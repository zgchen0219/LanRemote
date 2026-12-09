#pragma once

#include "core/protocol.hpp"
#include "platform/interfaces.hpp"

#include <atomic>
#include <mutex>

namespace lanremote {

class ClipboardSync {
public:
    using Send = std::function<bool(ChannelType, Packet)>;

    struct FileCallbacks {
        std::function<ClipboardFileList(const ClipboardFiles&)> register_files;
        std::function<void(const ClipboardFileList&, std::uint64_t)> receive_files;
        std::function<void()> replace_files;
    };

    ClipboardSync(IClipboard& clipboard, Send send, FileCallbacks files = {});
    void setEnabled(bool enabled) noexcept;
    // Returns false for transport backpressure. The caller can retry the current snapshot.
    bool publish();
    bool receive(ByteView payload);
    bool enabled() const noexcept { return enabled_; }

private:
    bool publishContent(ClipboardContent content);

    IClipboard& clipboard_;
    Send send_;
    FileCallbacks files_;
    const std::string origin_;
    std::mutex mutex_;
    std::string last_remote_sha256_;
    std::string last_sent_sha256_;
    std::string last_file_origin_;
    std::string last_file_sha256_;
    // Only the publishing worker uses these fields.
    std::optional<std::uint64_t> outgoing_file_revision_;
    std::vector<std::uint8_t> outgoing_file_list_;
    std::atomic<bool> enabled_{true};
};

} // namespace lanremote
