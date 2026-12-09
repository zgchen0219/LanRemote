#pragma once

#include "core/file_transfer.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

class StagingStore;

struct ReversePullResult {
    std::vector<std::filesystem::path> paths;
    bool saved_to_downloads{};
    std::string error;
};
using ReversePullCallback = std::function<void(ReversePullResult)>;

enum class DeliveryResult { Pending, Delivered, FallbackPaste, Unsupported, Failed };

class DragDropController {
public:
    using Clock = std::chrono::steady_clock;
    using Paths = std::vector<std::filesystem::path>;
    struct Callbacks {
        std::function<bool(const Packet&)> send_control;
        std::function<std::shared_ptr<FileTransferManager>()> files;
        // Return promptly. For asynchronous delivery return Pending and call completeDelivery() later.
        std::function<DeliveryResult(const DragDrop&, const Paths&)> deliver;
        std::function<void(std::string_view)> cancel_delivery;
        std::function<void(const DragMessage&)> on_message;
        std::function<void(Paths, std::uint64_t)> write_clipboard;
        std::function<void(std::filesystem::path)> open_directory{};
        std::function<Paths(const DragReverseProbe&)> capture_reverse{};
        bool accept_forward{true};
        std::function<void(const DragPosition&)> on_hover{};
        std::function<void(const DragTargetHint&)> on_target_hint{};
        std::function<std::optional<DragTargetHint>(const DragPosition&)> probe_target{};
        std::function<void()> on_clipboard_too_large{};
    };

    DragDropController(StagingStore& staging, std::string session, std::filesystem::path downloads,
                       OfficeCapabilities local, OfficeCapabilities peer, Callbacks callbacks,
                       std::function<Clock::time_point()> now = Clock::now,
                       std::chrono::milliseconds delivery_timeout = std::chrono::seconds(10));
    ~DragDropController();

    void receive(const DragMessage& message);
    bool send(const DragMessage& message);
    bool acceptOffer(const FileOffer& offer);
    std::filesystem::path destination(TransferPurpose purpose, std::string_view drag);
    void progress(const FileTransferProgress& progress);
    void completeDelivery(std::string_view drag, DeliveryResult result);
    void tick();
    void reset();

    ClipboardFileList registerFiles(const Paths& paths, TransferPurpose purpose,
                                    std::string drag = {});
    bool probeReverse(const DragReverseProbe& probe);
    bool pullReverse(std::string_view drag, ReversePullCallback completion);
    // Save verified files from an unfinished gesture, or release the batch after native delivery.
    ReversePullResult finishReverse(std::string_view drag, bool save);
    void cancelReverse(std::string_view drag);
    void pullClipboard(const ClipboardFileList& list, std::uint64_t revision);
    void cancelIncomingClipboard();
    void invalidateClipboardFiles();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
