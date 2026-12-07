#pragma once

#include "core/protocol.hpp"
#include "platform/interfaces.hpp"

#include <atomic>
#include <mutex>

namespace lanremote {

class ClipboardSync {
public:
    using Send = std::function<bool(ChannelType, Packet)>;

    ClipboardSync(IClipboard& clipboard, Send send);
    void setEnabled(bool enabled) noexcept;
    // Returns false for transport backpressure. The caller can retry the current snapshot.
    bool publish();
    bool receive(ByteView payload);

private:
    IClipboard& clipboard_;
    Send send_;
    const std::string origin_;
    std::mutex mutex_;
    std::string last_remote_sha256_;
    std::string last_sent_sha256_;
    std::atomic<bool> enabled_{true};
};

} // namespace lanremote
