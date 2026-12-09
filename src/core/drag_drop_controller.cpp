#include "core/drag_drop_controller.hpp"

#include "core/staging_store.hpp"
#include "core/file_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <spdlog/spdlog.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr std::uint64_t maxClipboardFileBytes = 200ULL * 1024 * 1024;

struct Source {
    fs::path path;
    DragFile file;
    file_paths::Descriptor pinned;
    dev_t device{};
    ino_t inode{};
};

struct Registered {
    std::string id;
    std::map<std::string, Source> items;
    DragDropController::Clock::time_point expires;
};

struct IncomingItem {
    std::string item;
    std::optional<DragFile> offer;
    bool offered{};
    bool finished{};
    fs::path saved;
};

struct IncomingBatch {
    std::string id;
    std::map<std::string, DragFile> manifest;
    std::map<std::string, IncomingItem> transfers;
    std::vector<std::string> order;
    std::optional<DragDrop> drop;
    DragDropController::Clock::time_point last_progress;
    std::optional<DragDropController::Clock::time_point> delivery_deadline;
    std::optional<DeliveryResult> delivery_result;
    std::string failure;
    std::uint64_t clipboard_revision{};
    bool pull_sent{};
    bool cancelling{};
};

bool matches(const DragFile& file, const FileOffer& offer) {
    return file.filename == offer.filename && file.size == offer.size;
}

} // namespace

struct DragDropController::Impl {
    Impl(StagingStore& store, std::string id, fs::path directory, OfficeCapabilities local, OfficeCapabilities peer,
         Callbacks handlers, std::function<Clock::time_point()> clock, std::chrono::milliseconds timeout)
        : staging(store), session(std::move(id)), downloads(std::move(directory)), callbacks(std::move(handlers)),
          now(std::move(clock)), dnd(local.dnd && peer.dnd), reverse(local.reverse && peer.reverse),
          clipboard(local.file_clipboard && peer.file_clipboard), targetHint(local.target_hint && peer.target_hint),
          deliveryTimeout(timeout) {}

    void hover(const std::string& id, const DragPosition& position, std::unique_lock<std::mutex>& lock) {
        const auto at = now();
        const bool probe = targetHint && callbacks.probe_target &&
                           (hoverDrag != id || at - lastProbe >= 50ms);
        if (probe) {
            hoverDrag = id;
            lastProbe = at;
        }
        lock.unlock();
        if (callbacks.on_hover) callbacks.on_hover(position);
        if (!probe) return;
        auto hint = callbacks.probe_target(position);
        if (!hint) return;
        hint->drag_id = id;
        hint->display_id = position.display_id;
        lock.lock();
        if (!forward || forward->id != id || forward->drop || lastHint == hint) return;
        lock.unlock();
        if (callbacks.send_control && callbacks.send_control(encodeDragMessage(*hint))) {
            lock.lock();
            lastHint = std::move(hint);
        }
    }

    IncomingBatch* batch(TransferPurpose purpose, std::string_view id) {
        if (purpose == TransferPurpose::ClipboardStaging) {
            return incomingClipboard && incomingClipboard->id == id ? &*incomingClipboard : nullptr;
        }
        if (incomingReverse && incomingReverse->id == id) return &*incomingReverse;
        return forward && forward->id == id ? &*forward : nullptr;
    }

    IncomingBatch makePull(const ClipboardFileList& list) const {
        IncomingBatch current;
        current.id = list.drag_id;
        current.last_progress = now();
        for (const auto& file : list.files) {
            auto id = generateRandomHex(16);
            current.transfers.emplace(id, IncomingItem{file.item_id, {}, false, false, {}});
            current.order.push_back(std::move(id));
            current.manifest.emplace(file.item_id, file);
        }
        return current;
    }

    void sendPull(IncomingBatch& current) {
        if (!current.pull_sent && files() && callbacks.send_control) {
            DragPullRequest pull{current.id, {}};
            for (const auto& id : current.order) pull.items.push_back({current.transfers.at(id).item, id});
            current.pull_sent = callbacks.send_control(encodeDragMessage(pull));
        }
    }

    bool acceptPulledFile(IncomingBatch& current, const FileOffer& offer) {
        if (!current.pull_sent || !current.failure.empty()) return false;
        const auto item = current.transfers.find(offer.transfer_id);
        const auto file = current.manifest.find(offer.item_id);
        if (item == current.transfers.end() || item->second.offered || item->second.item != offer.item_id ||
            file == current.manifest.end() || !matches(file->second, offer)) return false;
        item->second.offered = true;
        return true;
    }

    IncomingBatch& startForward(std::string_view id) {
        if (!forward) {
            forward.emplace();
            forward->id = id;
            forward->last_progress = now();
        }
        return *forward;
    }

    std::shared_ptr<FileTransferManager> files() const {
        return callbacks.files ? callbacks.files() : nullptr;
    }

    void queueFeedback(DragFeedback message) {
        // Native absolute paths can exceed the Control budget for a large batch.
        // Preserve the complete list by emitting multiple feedback packets.
        auto paths = std::move(message.saved_paths);
        message.saved_paths.clear();
        if (paths.empty()) {
            feedback.push_back(encodeDragMessage(message));
        }
        for (auto& path : paths) {
            message.saved_paths.push_back(std::move(path));
            try {
                static_cast<void>(encodeDragMessage(message));
            } catch (const std::invalid_argument&) {
                auto last = std::move(message.saved_paths.back());
                message.saved_paths.pop_back();
                if (!message.saved_paths.empty()) feedback.push_back(encodeDragMessage(message));
                message.saved_paths.clear();
                if (last.size() <= 4096) message.saved_paths.push_back(std::move(last));
            }
        }
        if (!message.saved_paths.empty()) feedback.push_back(encodeDragMessage(message));
        while (feedback.size() > 64) feedback.pop_front();
    }

    void pull(const DragPullRequest& request) {
        auto* allowed = request.drag_id == clipboardSources.id && clipboard ? &clipboardSources
            : request.drag_id == reverseSources.id && reverse ? &reverseSources : nullptr;
        if (!allowed || allowed->expires <= now()) {
            spdlog::debug("Rejected drag pull for an unregistered or expired batch");
            return;
        }
        const auto sender = files();
        if (!sender) {
            // Control can receive a pull before the local Bulk attach completes.
            if (deferredPulls.size() < 4) deferredPulls.push_back(request);
            return;
        }
        // Validate the whole request before opening any local files.
        for (const auto& entry : request.items) {
            if (!allowed->items.contains(entry.item_id) || usedPullIds.contains(entry.transfer_id)) {
                spdlog::debug("Rejected drag pull for an unknown item or reused transfer ID");
                return;
            }
        }
        const auto purpose = allowed == &clipboardSources ? TransferPurpose::ClipboardStaging : TransferPurpose::DndStaging;
        for (const auto& entry : request.items) {
            const auto& source = allowed->items.at(entry.item_id);
            try {
                std::error_code error;
                if (fs::canonical(source.path, error) != source.path || error) {
                    throw std::runtime_error("Registered file path changed");
                }
                const FileTransferRequest transfer{source.path, source.file.filename, purpose,
                                                   request.drag_id, entry.item_id, entry.transfer_id};
                file_paths::Descriptor fd(::open(source.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
                struct stat info {};
                if (fd.get() < 0 || ::fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
                    info.st_dev != source.device || info.st_ino != source.inode ||
                    static_cast<std::uint64_t>(info.st_size) != source.file.size) {
                    throw std::runtime_error("Registered file was replaced or resized");
                }
                sender->sendOpenedFile(transfer, fd.release());
                usedPullIds.insert(entry.transfer_id);
                // Bound replay tracking. The manifest items are also single-use.
                if (usedPullIds.size() > 4 * dragFileLimit) usedPullIds.erase(usedPullIds.begin());
                allowed->items.erase(entry.item_id);
            } catch (const std::exception& error) {
                spdlog::debug("Rejected registered drag file: {}", error.what());
                queueFeedback({request.drag_id, "complete", DragResult::Failed, {}, "Registered file unavailable"});
                return;
            }
        }
    }

    void rememberCompletion(const IncomingBatch& current) {
        retired.push_back(current.id);
        if (retired.size() > 64) retired.pop_front();
        try {
            if (std::ranges::any_of(current.transfers, [](const auto& entry) { return entry.second.offered; })) {
                staging.markCompleted(session, current.id);
            }
        } catch (const std::exception& error) {
            spdlog::debug("Could not record staging completion: {}", error.what());
        }
    }

    bool isRetired(std::string_view id) const {
        return std::ranges::find(retired, id) != retired.end();
    }

    Paths completedPaths(const IncomingBatch& current) const {
        Paths result;
        for (const auto& id : current.order) {
            const auto found = current.transfers.find(id);
            if (found != current.transfers.end() && !found->second.saved.empty()) {
                result.push_back(found->second.saved);
            }
        }
        // Include already received files if the drop never arrived or omitted one.
        for (const auto& [id, item] : current.transfers) {
            if (!item.saved.empty() && std::ranges::find(current.order, id) == current.order.end()) {
                result.push_back(item.saved);
            }
        }
        return result;
    }

    void cancelTransfers(IncomingBatch& current) {
        if (current.cancelling) return;
        current.cancelling = true;
        if (const auto manager = files()) {
            for (const auto& [id, item] : current.transfers) {
                if (item.offered && !item.finished) manager->cancel(id);
            }
        }
    }

    bool waitingForCancellation(const IncomingBatch& current) const {
        return std::ranges::any_of(current.transfers, [](const auto& entry) {
            return entry.second.offered && !entry.second.finished;
        });
    }

    void cancelDelivery(const IncomingBatch& current) {
        if (current.delivery_deadline && !current.delivery_result && callbacks.cancel_delivery) {
            callbacks.cancel_delivery(current.id);
        }
    }

    DragFeedback promote(const IncomingBatch& current) {
        DragFeedback result{current.id, "complete", DragResult::FallbackDefault, {}, current.failure};
        for (const auto& path : completedPaths(current)) {
            try {
                result.saved_paths.push_back(staging.promoteToDefaultDirectory(path, downloads).string());
            } catch (const std::exception& error) {
                spdlog::debug("Could not promote staged file: {}", error.what());
                result.reason = "One or more staged files could not be moved to Downloads";
                result.result = DragResult::Failed;
                result.saved_paths.push_back(path.string());
            }
        }
        return result;
    }

    std::optional<std::pair<DragDrop, Paths>> advanceForward() {
        if (!forward) return {};
        auto& current = *forward;
        if (current.delivery_deadline && !current.delivery_result && now() >= *current.delivery_deadline) {
            current.failure = "Delivery timed out";
        } else if (!current.delivery_deadline && (current.drop || !current.transfers.empty()) &&
                   now() - current.last_progress >= 30s) {
            current.failure = "Drag transfer timed out";
        }
        if (current.failure.empty() && current.delivery_result) {
            switch (*current.delivery_result) {
            case DeliveryResult::Unsupported: current.failure = "Target delivery unsupported"; break;
            case DeliveryResult::Failed: current.failure = "Target delivery failed"; break;
            default: break;
            }
        }
        if (!current.failure.empty()) {
            cancelTransfers(current);
            if (waitingForCancellation(current)) return {};
            cancelDelivery(current);
            auto result = promote(current);
            if (result.result == DragResult::FallbackDefault && !result.saved_paths.empty()) {
                savedBatches.push_back(current.id);
                if (savedBatches.size() > 64) savedBatches.pop_front();
            }
            rememberCompletion(current);
            forward.reset();
            queueFeedback(std::move(result));
            return {};
        }
        if (!current.drop || current.order.empty()) return {};
        auto paths = completedPaths(current);
        if (paths.size() != current.order.size()) return {};
        if (!current.delivery_deadline) {
            current.delivery_deadline = now() + deliveryTimeout;
            return std::pair{*current.drop, std::move(paths)};
        }
        if (!current.delivery_result) return {};
        const auto result = *current.delivery_result == DeliveryResult::FallbackPaste
            ? DragResult::FallbackPaste : DragResult::Delivered;
        rememberCompletion(current);
        queueFeedback({current.id, "complete", result, {}, {}});
        forward.reset();
        return {};
    }

    void advanceClipboard() {
        if (!incomingClipboard) return;
        auto& current = *incomingClipboard;
        if (now() - current.last_progress >= 30s) current.failure = "Clipboard transfer timed out";
        if (!current.failure.empty()) {
            cancelTransfers(current);
            if (!waitingForCancellation(current)) {
                rememberCompletion(current);
                incomingClipboard.reset();
            }
            return;
        }
        sendPull(current);
        auto paths = completedPaths(current);
        if (paths.size() == current.order.size()) {
            rememberCompletion(current);
            const auto revision = current.clipboard_revision;
            incomingClipboard.reset();
            if (callbacks.write_clipboard) callbacks.write_clipboard(std::move(paths), revision);
        }
    }

    ReversePullResult saveReverse(const IncomingBatch& current) {
        auto feedback = promote(current);
        ReversePullResult result{{}, feedback.result == DragResult::FallbackDefault, std::move(feedback.reason)};
        for (auto& path : feedback.saved_paths) result.paths.emplace_back(std::move(path));
        return result;
    }

    std::optional<std::pair<ReversePullCallback, ReversePullResult>> advanceReverse() {
        if (!incomingReverse) return {};
        auto& current = *incomingReverse;
        if (now() - current.last_progress >= 30s) current.failure = "Reverse transfer timed out";
        if (!current.failure.empty()) {
            cancelTransfers(current);
            if (waitingForCancellation(current)) return {};
            auto result = saveReverse(current);
            rememberCompletion(current);
            incomingReverse.reset();
            return std::pair{std::move(onReverseComplete), std::move(result)};
        }
        sendPull(current);
        auto paths = completedPaths(current);
        if (paths.size() != current.order.size()) return {};
        rememberCompletion(current);
        completedReverse = std::exchange(incomingReverse, std::nullopt);
        return std::pair{std::move(onReverseComplete), ReversePullResult{std::move(paths), false, {}}};
    }

    StagingStore& staging;
    const std::string session;
    const fs::path downloads;
    Callbacks callbacks;
    std::function<Clock::time_point()> now;
    const bool dnd;
    const bool reverse;
    const bool clipboard;
    const bool targetHint;
    std::optional<DragTargetHint> lastHint;
    Clock::time_point lastProbe{};
    std::string hoverDrag;
    const std::chrono::milliseconds deliveryTimeout;
    std::mutex mutex;
    Registered reverseSources;
    Registered clipboardSources;
    std::optional<IncomingBatch> forward;
    std::optional<IncomingBatch> incomingClipboard;
    std::optional<IncomingBatch> incomingReverse;
    std::optional<IncomingBatch> completedReverse;
    ReversePullCallback onReverseComplete;
    std::optional<DragReverseOffer> reverseOffer;
    std::string pendingProbe;
    Clock::time_point probeExpires{};
    Clock::time_point reverseOfferExpires{};
    std::optional<std::pair<ClipboardFileList, std::uint64_t>> pendingClipboard;
    std::deque<Packet> feedback;
    std::deque<DragPullRequest> deferredPulls;
    std::deque<std::string> retired;
    std::deque<std::string> savedBatches;
    std::set<std::string> usedPullIds;
};

DragDropController::DragDropController(StagingStore& staging, std::string session, fs::path downloads,
                                       OfficeCapabilities local, OfficeCapabilities peer, Callbacks callbacks,
                                       std::function<Clock::time_point()> now,
                                       std::chrono::milliseconds delivery_timeout)
    : impl_(std::make_unique<Impl>(staging, std::move(session), std::move(downloads), local, peer,
                                   std::move(callbacks), std::move(now), delivery_timeout)) {}

DragDropController::~DragDropController() = default;

void DragDropController::receive(const DragMessage& message) {
    auto& self = *impl_;
    std::unique_lock lock(self.mutex);
    if (const auto* hint = std::get_if<DragTargetHint>(&message)) {
        lock.unlock();
        if (self.targetHint && self.callbacks.on_target_hint) self.callbacks.on_target_hint(*hint);
        return;
    }
    if (const auto* request = std::get_if<DragPullRequest>(&message)) {
        self.pull(*request);
        return;
    }
    if (const auto* feedback = std::get_if<DragFeedback>(&message)) {
        if (feedback->state == "open_directory") {
            const bool authorized = self.dnd && feedback->result == DragResult::FallbackDefault &&
                feedback->saved_paths.empty() && feedback->reason.empty() &&
                std::ranges::find(self.savedBatches, feedback->drag_id) != self.savedBatches.end();
            lock.unlock();
            if (authorized && self.callbacks.open_directory) self.callbacks.open_directory(self.downloads);
            return;
        }
        if (self.incomingClipboard && self.incomingClipboard->id == feedback->drag_id &&
            feedback->result == DragResult::Failed) {
            self.incomingClipboard->failure = "Peer could not supply clipboard files";
            return;
        }
        if (self.incomingReverse && self.incomingReverse->id == feedback->drag_id &&
            feedback->result == DragResult::Failed) {
            self.incomingReverse->failure = "Peer could not supply drag files";
            return;
        }
        if (!self.dnd && !self.reverse) return;
    } else if (const auto* probe = std::get_if<DragReverseProbe>(&message)) {
        if (!self.reverse || !self.callbacks.capture_reverse) return;
        lock.unlock();
        const auto paths = self.callbacks.capture_reverse(*probe);
        auto files = paths.empty() ? ClipboardFileList{}
                                   : registerFiles(paths, TransferPurpose::DndStaging, probe->drag_id);
        const bool ok = !files.files.empty();
        auto packet = encodeDragMessage(DragReverseOffer{probe->drag_id, ok, std::move(files.files),
                                                        ok ? "" : "No local regular files are being dragged"});
        if (self.callbacks.send_control && self.callbacks.send_control(packet)) return;
        lock.lock();
        self.feedback.push_back(std::move(packet));
        while (self.feedback.size() > 64) self.feedback.pop_front();
        return;
    } else if (const auto* offer = std::get_if<DragReverseOffer>(&message)) {
        if (!self.reverse || self.pendingProbe != offer->drag_id || self.now() >= self.probeExpires) return;
        self.pendingProbe.clear();
        if (offer->ok) {
            self.reverseOffer = *offer;
            self.reverseOfferExpires = self.now() + 60s;
        }
    } else if (const auto* leave = std::get_if<DragLeave>(&message); leave && leave->reason == "reverse_cancelled") {
        if (self.reverse && self.reverseSources.id == leave->drag_id) self.reverseSources = {};
        return;
    } else if (!self.dnd) {
        return;
    }
    if (const auto* enter = std::get_if<DragEnter>(&message)) {
        if (!self.callbacks.accept_forward || self.isRetired(enter->drag_id) || (self.forward && self.forward->id != enter->drag_id)) return;
        auto& current = self.startForward(enter->drag_id);
        if (current.manifest.empty()) {
            for (const auto& file : enter->files) current.manifest.emplace(file.item_id, file);
            for (const auto& [id, item] : current.transfers) {
                const auto file = current.manifest.find(item.item);
                if (item.offer && (file == current.manifest.end() || file->second != *item.offer)) {
                    current.failure = "Staged file did not match the drag manifest";
                    break;
                }
            }
        }
        if (!current.drop && current.failure.empty()) self.hover(enter->drag_id, enter->position, lock);
    } else if (const auto* move = std::get_if<DragMove>(&message)) {
        if (self.callbacks.accept_forward && self.forward && self.forward->id == move->drag_id &&
            !self.forward->manifest.empty() && !self.forward->drop && self.forward->failure.empty()) {
            self.hover(move->drag_id, move->position, lock);
        }
    } else if (const auto* drop = std::get_if<DragDrop>(&message)) {
        if (!self.callbacks.accept_forward || self.isRetired(drop->drag_id) || (self.forward && self.forward->id != drop->drag_id)) return;
        auto& current = self.startForward(drop->drag_id);
        if (current.drop) return;
        current.drop = *drop;
        current.order = drop->transfer_ids;
        current.last_progress = self.now();
        for (const auto& [id, item] : current.transfers) {
            if (std::ranges::find(current.order, id) == current.order.end()) {
                current.failure = "Drop did not include all staged transfers";
                break;
            }
        }
    } else if (const auto* leave = std::get_if<DragLeave>(&message)) {
        if (self.forward && self.forward->id == leave->drag_id &&
            (!self.forward->drop || leave->reason == "cancelled")) {
            if (self.forward->transfers.empty() && !self.forward->drop) {
                self.rememberCompletion(*self.forward);
                self.forward.reset();
            } else {
                self.forward->failure = "Drag cancelled";
            }
        }
    }
    if (lock.owns_lock()) lock.unlock();
    if (self.callbacks.on_message) self.callbacks.on_message(message);
}

bool DragDropController::send(const DragMessage& message) {
    const auto& self = *impl_;
    const auto packet = encodeDragMessage(message);
    const auto type = packet.header.type;
    const bool enabled = type == MsgType::DragReverseProbe || type == MsgType::DragReverseOffer ||
                         type == MsgType::DragPullRequest ? self.reverse : self.dnd;
    if (type == MsgType::DragTargetHint && !self.targetHint) return false;
    return enabled && self.callbacks.send_control && self.callbacks.send_control(packet);
}

bool DragDropController::acceptOffer(const FileOffer& offer) {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    if (self.isRetired(offer.drag_id)) return false;
    if (offer.purpose == TransferPurpose::ClipboardStaging ||
        (self.incomingReverse && self.incomingReverse->id == offer.drag_id)) {
        auto* current = self.batch(offer.purpose, offer.drag_id);
        return current && self.acceptPulledFile(*current, offer);
    }
    if (offer.purpose != TransferPurpose::DndStaging || !self.dnd || !self.callbacks.accept_forward ||
        (self.forward && self.forward->id != offer.drag_id)) return false;
    auto& current = self.startForward(offer.drag_id);
    if (current.transfers.size() >= dragFileLimit || current.transfers.contains(offer.transfer_id) ||
        !current.failure.empty() || std::ranges::any_of(current.transfers, [&](const auto& entry) {
            return entry.second.item == offer.item_id;
        })) return false;
    if (current.drop && std::ranges::find(current.order, offer.transfer_id) == current.order.end()) return false;
    if (!current.manifest.empty()) {
        const auto file = current.manifest.find(offer.item_id);
        if (file == current.manifest.end() || !matches(file->second, offer)) return false;
    }
    current.transfers.emplace(offer.transfer_id,
                              IncomingItem{offer.item_id, DragFile{offer.item_id, offer.filename, offer.size},
                                           true, false, {}});
    return true;
}

fs::path DragDropController::destination(TransferPurpose purpose, std::string_view drag) {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    if (!self.batch(purpose, drag)) return {};
    return self.staging.batchDirectory(self.session, drag, purpose == TransferPurpose::ClipboardStaging);
}

void DragDropController::progress(const FileTransferProgress& progress) {
    if (progress.purpose == TransferPurpose::Default) return;
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    auto* current = self.batch(progress.purpose, progress.drag_id);
    if (!current) return;
    const auto item = current->transfers.find(progress.transfer_id);
    if (item == current->transfers.end() || !item->second.offered || item->second.finished) return;
    current->last_progress = self.now();
    if (progress.state == FileTransferState::Completed) {
        item->second.finished = true;
        item->second.saved = progress.saved_path_or_error;
    } else if (progress.state == FileTransferState::Cancelled || progress.state == FileTransferState::Failed) {
        item->second.finished = true;
        current->failure = "A staged transfer failed or was cancelled";
    }
}

void DragDropController::completeDelivery(std::string_view drag, DeliveryResult result) {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    if (self.forward && self.forward->id == drag && self.forward->delivery_deadline &&
        self.now() < *self.forward->delivery_deadline && !self.forward->delivery_result &&
        result != DeliveryResult::Pending) {
        self.forward->delivery_result = result;
    }
}

void DragDropController::tick() {
    auto& self = *impl_;
    std::unique_lock lock(self.mutex);
    if (!self.deferredPulls.empty() && self.files()) {
        auto pending = std::move(self.deferredPulls);
        self.deferredPulls.clear();
        for (const auto& pull : pending) self.pull(pull);
    }
    if (self.reverseSources.expires <= self.now()) self.reverseSources = {};
    if (self.reverseOfferExpires <= self.now()) self.reverseOffer.reset();
    if (self.clipboardSources.expires <= self.now()) self.clipboardSources = {};
    auto delivery = self.advanceForward();
    self.advanceClipboard();
    auto reverse = self.advanceReverse();
    if (self.callbacks.send_control) {
        while (!self.feedback.empty() && self.callbacks.send_control(self.feedback.front())) self.feedback.pop_front();
    }
    if (!self.incomingClipboard && self.pendingClipboard) {
        auto pending = std::move(*self.pendingClipboard);
        self.pendingClipboard.reset();
        lock.unlock();
        pullClipboard(pending.first, pending.second);
        lock.lock();
    }
    lock.unlock();
    if (reverse && reverse->first) reverse->first(std::move(reverse->second));
    if (delivery) {
        DeliveryResult result = DeliveryResult::Unsupported;
        try {
            if (self.callbacks.deliver) result = self.callbacks.deliver(delivery->first, delivery->second);
        } catch (const std::exception& error) {
            spdlog::debug("Target delivery failed: {}", error.what());
            result = DeliveryResult::Failed;
        }
        completeDelivery(delivery->first.drag_id, result);
    }
}

void DragDropController::reset() {
    auto& self = *impl_;
    std::unique_lock lock(self.mutex);
    auto forward = std::exchange(self.forward, std::nullopt);
    if (forward) self.cancelTransfers(*forward);
    if (self.incomingClipboard) {
        self.cancelTransfers(*self.incomingClipboard);
        self.rememberCompletion(*self.incomingClipboard);
    }
    auto reverse = std::exchange(self.incomingReverse, std::nullopt);
    auto reverseCompletion = std::move(self.onReverseComplete);
    if (reverse) self.cancelTransfers(*reverse);
    self.completedReverse.reset();
    self.reverseOffer.reset();
    self.pendingProbe.clear();
    self.incomingClipboard.reset();
    self.pendingClipboard.reset();
    self.reverseSources = {};
    self.clipboardSources = {};
    self.feedback.clear();
    self.deferredPulls.clear();
    self.usedPullIds.clear();
    self.savedBatches.clear();
    self.lastHint.reset();
    self.hoverDrag.clear();
    lock.unlock();
    if (reverse) {
        reverse->failure = "Session disconnected";
        auto result = self.saveReverse(*reverse);
        {
            std::lock_guard guard(self.mutex);
            self.rememberCompletion(*reverse);
        }
        if (reverseCompletion) reverseCompletion(std::move(result));
    }
    if (forward) {
        if (self.callbacks.cancel_delivery) self.callbacks.cancel_delivery(forward->id);
        const auto delivered = forward->delivery_result == DeliveryResult::Delivered ||
                               forward->delivery_result == DeliveryResult::FallbackPaste;
        if (!delivered) static_cast<void>(self.promote(*forward));
        lock.lock();
        self.rememberCompletion(*forward);
    }
}

ClipboardFileList DragDropController::registerFiles(const Paths& paths, TransferPurpose purpose, std::string drag) {
    auto& self = *impl_;
    if ((purpose == TransferPurpose::ClipboardStaging && !self.clipboard) ||
        (purpose == TransferPurpose::DndStaging && !self.reverse) || purpose == TransferPurpose::Default) return {};
    if (drag.empty()) drag = generateRandomHex(16);
    if (!validTransferId(drag)) throw std::invalid_argument("Invalid registration batch ID");
    Registered batch{drag, {}, self.now() + 60s};
    ClipboardFileList result{std::move(drag), {}};
    for (const auto& path : paths) {
        if (result.files.size() == dragFileLimit) break;
        if (path.native().find('\0') != std::string::npos) continue;
        file_paths::Descriptor pin(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        struct stat info {};
        std::error_code error;
        if (pin.get() < 0 || ::fstat(pin.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0) continue;
        auto canonical = fs::canonical(path, error);
        if (error) continue;
        DragFile file{generateRandomHex(16), sanitizeFilename(path.filename().string()),
                      static_cast<std::uint64_t>(info.st_size)};
        batch.items.emplace(file.item_id, Source{std::move(canonical), file, std::move(pin), info.st_dev, info.st_ino});
        result.files.push_back(std::move(file));
        // Escaping filenames may grow the JSON beyond the Control budget before the item limit.
        try {
            if (purpose == TransferPurpose::ClipboardStaging) {
                static_cast<void>(encodeClipboardFileList(result));
            } else {
                static_cast<void>(encodeDragMessage(DragReverseOffer{result.drag_id, true, result.files, {}}));
            }
        } catch (const std::invalid_argument&) {
            batch.items.erase(result.files.back().item_id);
            result.files.pop_back();
        }
    }
    std::lock_guard lock(self.mutex);
    auto& target = purpose == TransferPurpose::ClipboardStaging ? self.clipboardSources : self.reverseSources;
    target = std::move(batch);
    return result;
}

bool DragDropController::probeReverse(const DragReverseProbe& probe) {
    auto& self = *impl_;
    if (!self.reverse || !self.callbacks.send_control) return false;
    auto packet = encodeDragMessage(probe);
    std::lock_guard lock(self.mutex);
    if (self.incomingReverse || self.completedReverse || self.reverseOffer ||
        (!self.pendingProbe.empty() && self.now() < self.probeExpires)) return false;
    if (!self.callbacks.send_control(packet)) return false;
    self.pendingProbe = probe.drag_id;
    self.probeExpires = self.now() + reverseDragProbeTimeout;
    return true;
}

bool DragDropController::pullReverse(std::string_view drag, ReversePullCallback completion) {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    if (!self.reverseOffer || self.reverseOffer->drag_id != drag || self.now() >= self.reverseOfferExpires ||
        self.incomingReverse || !completion) return false;
    self.incomingReverse = self.makePull({self.reverseOffer->drag_id, self.reverseOffer->files});
    self.reverseOffer.reset();
    self.onReverseComplete = std::move(completion);
    self.sendPull(*self.incomingReverse);
    return true;
}

ReversePullResult DragDropController::finishReverse(std::string_view drag, bool save) {
    auto& self = *impl_;
    std::optional<IncomingBatch> completed;
    {
        std::lock_guard lock(self.mutex);
        if (self.completedReverse && self.completedReverse->id == drag) {
            completed = std::exchange(self.completedReverse, std::nullopt);
        }
    }
    if (!completed) return {{}, false, "Verified drag batch is unavailable"};
    return save ? self.saveReverse(*completed) : ReversePullResult{self.completedPaths(*completed), false, {}};
}

void DragDropController::cancelReverse(std::string_view drag) {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    if (self.pendingProbe == drag) self.pendingProbe.clear();
    if (self.reverseOffer && self.reverseOffer->drag_id == drag) self.reverseOffer.reset();
    if (self.incomingReverse && self.incomingReverse->id == drag) self.incomingReverse->failure = "Reverse drag cancelled";
    if (self.reverse && validTransferId(drag) && self.callbacks.send_control) {
        self.callbacks.send_control(encodeDragMessage(DragLeave{std::string(drag), "reverse_cancelled"}));
    }
}

void DragDropController::pullClipboard(const ClipboardFileList& list, std::uint64_t revision) {
    auto& self = *impl_;
    if (!self.clipboard) return;
    std::unique_lock lock(self.mutex);
    if (self.isRetired(list.drag_id)) return;
    std::uint64_t total{};
    for (const auto& file : list.files) {
        if (file.size > maxClipboardFileBytes - total) {
            self.pendingClipboard.reset();
            if (self.incomingClipboard && self.incomingClipboard->id != list.drag_id) {
                self.incomingClipboard->failure = "Replaced by a newer file clipboard";
            }
            lock.unlock();
            if (self.callbacks.on_clipboard_too_large) self.callbacks.on_clipboard_too_large();
            return;
        }
        total += file.size;
    }
    if (self.incomingClipboard) {
        if (self.incomingClipboard->id != list.drag_id) {
            self.incomingClipboard->failure = "Replaced by a newer file clipboard";
            self.pendingClipboard = {list, revision};
        }
        return;
    }
    if (list.files.empty()) return;
    self.incomingClipboard = self.makePull(list);
    self.incomingClipboard->clipboard_revision = revision;
}

void DragDropController::cancelIncomingClipboard() {
    auto& self = *impl_;
    std::lock_guard lock(self.mutex);
    self.pendingClipboard.reset();
    if (self.incomingClipboard) self.incomingClipboard->failure = "Clipboard changed";
}

void DragDropController::invalidateClipboardFiles() {
    std::lock_guard lock(impl_->mutex);
    impl_->clipboardSources = {};
}

} // namespace lanremote
