#pragma once

#include "core/protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace lanremote {

inline constexpr std::size_t fileTransferChunkSize = 64 * 1024;

enum class FileTransferState { Offered, Transferring, Completed, Cancelled, Failed };

enum class TransferPurpose { Default, DndStaging, ClipboardStaging };

struct FileTransferRequest {
    std::filesystem::path source;
    std::string filename;
    TransferPurpose purpose{TransferPurpose::Default};
    std::string drag_id;
    std::string item_id;
    std::string transfer_id;
};

struct FileOffer {
    std::string transfer_id;
    std::string filename;
    std::uint64_t size{};
    TransferPurpose purpose{TransferPurpose::Default};
    std::string drag_id;
    std::string item_id;
};

FileOffer decodeFileOffer(const Packet& packet);

struct FileTransferProgress {
    std::string transfer_id;
    std::string filename;
    std::uint64_t bytes_transferred{};
    std::uint64_t total_bytes{};
    double speed_mbps{}; // Megabytes per second.
    FileTransferState state{};
    std::string saved_path_or_error;
    TransferPurpose purpose{TransferPurpose::Default};
    std::string drag_id{};
    bool incoming{false};
    bool offered{true};
};

std::string sanitizeFilename(std::string_view filename);

class FileTransferManager {
public:
    // The transport must preserve order. Returning false applies backpressure.
    using SendPacket = std::function<bool(const Packet&)>;
    using ProgressCallback = std::function<void(FileTransferProgress)>;

    using DestinationResolver = std::function<std::filesystem::path(TransferPurpose, std::string_view)>;
    using DefaultDestinationResolver = std::function<std::filesystem::path(const FileOffer&)>;
    using OfferValidator = std::function<bool(const FileOffer&)>;

    FileTransferManager(std::filesystem::path download_directory, SendPacket send, ProgressCallback progress = {},
                        DestinationResolver destination = {}, OfferValidator validate = {},
                        DefaultDestinationResolver default_destination = {});
    ~FileTransferManager();

    // Returns the transfer ID synchronously. File IO and progress callbacks run on the transfer worker.
    std::string sendFile(const std::filesystem::path& source, std::string filename = {});
    std::string sendFile(const FileTransferRequest& request);
    // False indicates that the incoming queue is closed or full.
    bool receive(Packet packet);
    void cancel(std::string_view transfer_id);
    void close();

    static std::filesystem::path defaultDownloadDirectory();

private:
    friend class DragDropController;
    // Takes ownership of an already verified local source descriptor.
    std::string sendOpenedFile(const FileTransferRequest& request, int descriptor);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
