#include "core/clipboard_sync.hpp"

namespace lanremote {

ClipboardSync::ClipboardSync(IClipboard& clipboard, Send send, FileCallbacks files)
    : clipboard_(clipboard), send_(std::move(send)), files_(std::move(files)), origin_(generateRandomHex(16)) {}

void ClipboardSync::setEnabled(bool enabled) noexcept {
    std::lock_guard lock(mutex_);
    if (enabled && !enabled_) last_sent_sha256_.clear();
    enabled_ = enabled;
}

bool ClipboardSync::publish() {
    if (!enabled_) {
        return true;
    }
    if (files_.register_files) {
        const auto snapshot = clipboard_.readFiles();
        if (!snapshot.paths.empty()) {
            if (outgoing_file_revision_ != snapshot.revision) {
                const auto list = files_.register_files(snapshot);
                outgoing_file_list_ = list.files.empty() ? std::vector<std::uint8_t>{} : encodeClipboardFileList(list);
                outgoing_file_revision_ = snapshot.revision;
            }
            if (!outgoing_file_list_.empty()) {
                if (clipboard_.revision() != snapshot.revision) {
                    return false;
                }
                return publishContent({std::string(clipboardFileListMime), outgoing_file_list_});
            }
        }
    }
    if (auto content = clipboard_.read()) {
        return publishContent(std::move(*content));
    }
    return true;
}

bool ClipboardSync::publishContent(ClipboardContent content) {
    if (content.data.empty() || content.data.size() >= maxPayloadSize) {
        return true;
    }
    const auto digest = sha256Hex(content.data);
    {
        std::lock_guard lock(mutex_);
        if (digest == last_remote_sha256_ || digest == last_sent_sha256_) {
            return true;
        }
    }
    auto payload = encodeClipboardSync({origin_, digest, std::move(content.mime_type), std::move(content.data)});
    const auto channel = payload.size() <= clipboardControlLimit ? ChannelType::Control : ChannelType::Bulk;
    if (!enabled_ || !send_ || !send_(channel, makePacket(MsgType::ClipboardSync, 0, std::move(payload)))) {
        return !enabled_;
    }
    std::lock_guard lock(mutex_);
    last_sent_sha256_ = digest;
    last_remote_sha256_.clear();
    return true;
}

bool ClipboardSync::receive(ByteView payload) {
    if (!enabled_) {
        return false;
    }
    auto message = decodeClipboardSync(payload);
    if ((message.mime_type == clipboardFileListMime && (!files_.receive_files || message.data.size() > dragPayloadLimit)) ||
        message.origin_id == origin_ || !constantTimeEquals(sha256Hex(message.data), message.sha256)) {
        return false;
    }
    if (message.mime_type == clipboardFileListMime) {
        auto list = decodeClipboardFileList(message.data);
        const auto revision = clipboard_.revision();
        std::lock_guard lock(mutex_);
        if (!enabled_ || (message.origin_id == last_file_origin_ && message.sha256 == last_file_sha256_)) {
            return false;
        }
        last_file_origin_ = std::move(message.origin_id);
        last_file_sha256_ = std::move(message.sha256);
        last_remote_sha256_.clear();
        last_sent_sha256_.clear();
        files_.receive_files(list, revision);
        return true;
    }

    const auto current = clipboard_.read();
    const bool same = current && current->mime_type == message.mime_type && sha256Hex(current->data) == message.sha256;
    {
        std::lock_guard lock(mutex_);
        if (!enabled_) return false;
        if (same) {
            last_remote_sha256_ = message.sha256;
            last_sent_sha256_.clear();
            return false;
        }
        last_remote_sha256_ = std::move(message.sha256);
        last_sent_sha256_.clear();
        if (files_.replace_files) files_.replace_files();
    }
    clipboard_.write({std::move(message.mime_type), std::move(message.data)});
    return true;
}

} // namespace lanremote
