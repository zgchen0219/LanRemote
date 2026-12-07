#pragma once

#include "core/protocol.hpp"

#include <filesystem>
#include <functional>
#include <memory>

namespace lanremote {

inline constexpr std::size_t fileTransferChunkSize = 64 * 1024;

enum class FileTransferState { Offered, Transferring, Completed, Cancelled, Failed };

struct FileTransferProgress {
    std::string transfer_id;
    std::string filename;
    std::uint64_t bytes_transferred{};
    std::uint64_t total_bytes{};
    double speed_mbps{}; // Megabytes per second.
    FileTransferState state{};
    std::string saved_path_or_error;
};

std::string sanitizeFilename(std::string_view filename);

class FileTransferManager {
public:
    // The transport must preserve order. Returning false applies backpressure.
    using SendPacket = std::function<bool(const Packet&)>;
    using ProgressCallback = std::function<void(FileTransferProgress)>;

    FileTransferManager(std::filesystem::path download_directory, SendPacket send, ProgressCallback progress = {});
    ~FileTransferManager();

    // Returns the transfer ID synchronously. File IO and progress callbacks run on the transfer worker.
    std::string sendFile(const std::filesystem::path& source, std::string filename = {});
    // False indicates that the incoming queue is closed or full.
    bool receive(Packet packet);
    void cancel(std::string_view transfer_id);
    void close();

    static std::filesystem::path defaultDownloadDirectory();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
