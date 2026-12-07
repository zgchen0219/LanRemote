#include "core/clipboard_sync.hpp"

namespace lanremote {

ClipboardSync::ClipboardSync(IClipboard& clipboard, Send send)
    : clipboard_(clipboard), send_(std::move(send)), origin_(generateRandomHex(16)) {}

void ClipboardSync::setEnabled(bool enabled) noexcept {
    enabled_ = enabled;
}

bool ClipboardSync::publish() {
    if (!enabled_) {
        return true;
    }
    auto content = clipboard_.read();
    if (!content || content->data.empty() || content->data.size() >= maxPayloadSize) {
        return true;
    }
    const auto digest = sha256Hex(content->data);
    {
        std::lock_guard lock(mutex_);
        if (digest == last_remote_sha256_ || digest == last_sent_sha256_) {
            return true;
        }
    }
    auto payload = encodeClipboardSync({origin_, digest, std::move(content->mime_type), std::move(content->data)});
    const auto channel = payload.size() <= clipboardControlLimit ? ChannelType::Control : ChannelType::Bulk;
    if (!enabled_ || !send_ || !send_(channel, makePacket(MsgType::ClipboardSync, 0, std::move(payload)))) {
        return !enabled_;
    }
    std::lock_guard lock(mutex_);
    last_sent_sha256_ = digest;
    return true;
}

bool ClipboardSync::receive(ByteView payload) {
    if (!enabled_) {
        return false;
    }
    auto message = decodeClipboardSync(payload);
    if (message.origin_id == origin_ || !constantTimeEquals(sha256Hex(message.data), message.sha256)) {
        return false;
    }
    const auto current = clipboard_.read();
    const bool same = current && sha256Hex(current->data) == message.sha256;
    {
        std::lock_guard lock(mutex_);
        if (!enabled_ || same) {
            return false;
        }
        last_remote_sha256_ = std::move(message.sha256);
        last_sent_sha256_.clear();
    }
    clipboard_.write({std::move(message.mime_type), std::move(message.data)});
    return true;
}

} // namespace lanremote
