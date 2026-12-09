#include "core/file_transfer.hpp"
#include "core/file_paths.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/syscall.h>
#endif

namespace lanremote {
namespace {

using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
using namespace std::chrono_literals;

constexpr std::size_t idSize = 16;
constexpr std::size_t chunkHeaderSize = idSize + 8;
constexpr std::size_t windowSize = 16 * fileTransferChunkSize;
constexpr std::size_t ackInterval = 4 * fileTransferChunkSize;
constexpr std::size_t maxActive = 8;
constexpr std::size_t maxCommands = 160;
constexpr std::size_t maxIncomingBytes = 9 * 1024 * 1024;
constexpr std::size_t maxMetadata = 8192;
constexpr std::size_t maxNames = 10000;
constexpr auto peerTimeout = 30s;
constexpr std::string_view hexDigits = "0123456789abcdef";

[[noreturn]] void ioError(std::string_view action) {
    throw std::system_error(errno, std::generic_category(), std::string(action));
}

using file_paths::Descriptor;

class Digest {
public:
    Digest() : context_(EVP_MD_CTX_new(), EVP_MD_CTX_free) {
        if (!context_ || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1) {
            throw std::runtime_error("Could not initialize SHA-256");
        }
    }

    void add(ByteView data) {
        if (EVP_DigestUpdate(context_.get(), data.data(), data.size()) != 1) {
            throw std::runtime_error("Could not update SHA-256");
        }
    }

    std::string finish() {
        std::array<unsigned char, 32> hash{};
        unsigned int length{};
        if (EVP_DigestFinal_ex(context_.get(), hash.data(), &length) != 1 || length != hash.size()) {
            throw std::runtime_error("Could not finalize SHA-256");
        }
        std::string result;
        result.reserve(hash.size() * 2);
        for (const auto byte : hash) {
            result.push_back(hexDigits[byte >> 4]);
            result.push_back(hexDigits[byte & 15]);
        }
        return result;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
};

bool validId(std::string_view id) {
    return validTransferId(id);
}

bool validDigest(std::string_view digest) {
    return digest.size() == 64 && digest.find_first_not_of(hexDigits) == std::string_view::npos;
}

std::uint64_t jsonUnsigned(const Json& value, const char* field) {
    const auto& number = value.at(field);
    if (!number.is_number_unsigned()) {
        throw std::invalid_argument("Invalid unsigned file-transfer field");
    }
    return number.get<std::uint64_t>();
}

std::string chunkId(ByteView payload) {
    std::string id;
    if (payload.size() >= idSize) {
        id.reserve(2 * idSize);
        for (const auto byte : payload.first(idSize)) {
            id.push_back(hexDigits[byte >> 4]);
            id.push_back(hexDigits[byte & 15]);
        }
    }
    return id;
}

std::uint64_t chunkOffset(ByteView payload) {
    std::uint64_t offset{};
    for (const auto byte : payload.subspan(idSize, 8)) {
        offset = (offset << 8) | byte;
    }
    return offset;
}

std::vector<std::uint8_t> readChunk(int fd, const std::string& id, std::uint64_t offset, std::size_t amount) {
    std::vector<std::uint8_t> bytes(chunkHeaderSize + amount);
    for (std::size_t i = 0; i < idSize; ++i) {
        const auto hi = hexDigits.find(id[2 * i]);
        const auto lo = hexDigits.find(id[2 * i + 1]);
        bytes[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[idSize + i] = static_cast<std::uint8_t>(offset >> ((7 - i) * 8));
    }
    for (std::size_t i = chunkHeaderSize; i < bytes.size();) {
        const auto count = ::read(fd, bytes.data() + i, bytes.size() - i);
        if (count == 0) {
            throw std::runtime_error("Source file was truncated");
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            ioError("Read source file");
        }
        i += static_cast<std::size_t>(count);
    }
    return bytes;
}

void writeChunk(int fd, ByteView data) {
    while (!data.empty()) {
        const auto count = ::write(fd, data.data(), data.size());
        if (count == 0) {
            throw std::runtime_error("Could not write the next file chunk");
        }
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            ioError("Write partial file");
        }
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

} // namespace

namespace file_paths {

std::string versionedName(const std::string& name, std::size_t version) {
    if (version == 0) {
        return name;
    }
    const auto dot = name.find_last_of('.');
    const auto suffix = " (" + std::to_string(version) + ")";
    if (dot == std::string::npos || dot == 0) {
        return name + suffix;
    }
    return name.substr(0, dot) + suffix + name.substr(dot);
}

int renameExclusive(int fromDirectory, const char* from, int toDirectory, const char* to, bool& linked) {
    linked = false;
#ifdef __APPLE__
    const int result = ::renameatx_np(fromDirectory, from, toDirectory, to, RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    const int result = static_cast<int>(::syscall(SYS_renameat2, fromDirectory, from, toDirectory, to, RENAME_NOREPLACE));
#else
    errno = ENOSYS;
    const int result = -1;
#endif
    if (result == 0 || (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP)) {
        return result;
    }
    // Filesystems lacking exclusive rename can still publish a verified file atomically.
    if (::linkat(fromDirectory, from, toDirectory, to, 0) != 0) {
        return -1;
    }
    linked = true;
    return 0;
}

} // namespace file_paths

namespace {

class PartialFile {
public:
    PartialFile(const std::filesystem::path& path, const std::string& name) {
        std::filesystem::create_directories(path);
        directory_ = Descriptor(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (directory_.get() < 0) {
            ioError("Open downloads directory");
        }
        for (std::size_t version = 0; version < maxNames; ++version) {
            auto candidate = file_paths::versionedName(name, version) + ".part";
            const int fd = ::openat(directory_.get(), candidate.c_str(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0) {
                part_ = std::move(candidate);
                file_ = Descriptor(fd);
                return;
            }
            if (errno != EEXIST) {
                ioError("Create partial file");
            }
        }
        throw std::runtime_error("No available temporary filename");
    }

    ~PartialFile() {
        if (!part_.empty()) {
            ::unlinkat(directory_.get(), part_.c_str(), 0);
        }
    }

    int descriptor() const { return file_.get(); }

    std::string publish(const std::string& name) {
        int result;
        do {
            result = ::fsync(file_.get());
        } while (result != 0 && errno == EINTR);
        if (result != 0) {
            ioError("Flush partial file");
        }
        for (std::size_t version = 0; version < maxNames; ++version) {
            auto candidate = file_paths::versionedName(name, version);
            bool linked{};
            if (file_paths::renameExclusive(directory_.get(), part_.c_str(), directory_.get(), candidate.c_str(), linked) == 0) {
                // A successful rename already removed the old entry. Another receiver may now claim it.
                if (!linked || ::unlinkat(directory_.get(), part_.c_str(), 0) == 0 || errno == ENOENT) {
                    part_.clear();
                }
                return candidate;
            }
            if (errno != EEXIST) {
                ioError("Publish partial file");
            }
        }
        throw std::runtime_error("No available destination filename");
    }

private:
    Descriptor directory_;
    Descriptor file_;
    std::string part_;
};

struct Transfer {
    Transfer(std::string name, std::uint64_t size) : filename(std::move(name)), total(size) {}

    std::string filename;
    std::uint64_t total{};
    std::uint64_t progressed{};
    Clock::time_point touched{Clock::now()};
    Clock::time_point started{touched};
    Clock::time_point last_report{};
    std::optional<FileTransferState> last_reported_state;
    Digest digest;
    TransferPurpose purpose{};
    std::string drag_id;
    bool incoming{};
};

struct Incoming {
    Incoming(const std::filesystem::path& directory, std::string name, std::uint64_t size)
        : transfer{std::move(name), size}, file(directory, transfer.filename), directory(directory) {}

    Transfer transfer;
    PartialFile file;
    std::filesystem::path directory;
    std::uint64_t acked{};
};

struct Outgoing {
    Outgoing(std::string name, std::uint64_t size, Descriptor descriptor)
        : transfer{std::move(name), size}, file(std::move(descriptor)) {}

    Transfer transfer;
    Descriptor file;
    std::uint64_t enqueued{};
    bool accepted{};
    bool awaiting_confirmation{};
    std::string digest;
    std::optional<Packet> staged;
};

struct Start {
    std::string id;
    FileTransferRequest request;
    Descriptor opened;
};

constexpr std::array<std::string_view, 3> purposeNames{"default", "dnd_staging", "clipboard_staging"};

void validatePurpose(TransferPurpose purpose, std::string_view drag, std::string_view item) {
    if (static_cast<std::size_t>(purpose) >= purposeNames.size() ||
        ((!drag.empty() || purpose != TransferPurpose::Default) && !validId(drag)) ||
        ((!item.empty() || purpose != TransferPurpose::Default) && !validId(item)) ||
        (!item.empty() && drag.empty())) {
        throw std::invalid_argument("Invalid file transfer purpose or batch metadata");
    }
}

struct Cancel {
    std::string id;
};

using Command = std::variant<Start, Cancel, Packet>;

Packet acceptPacket(const std::string& id, bool ok, std::uint64_t next, std::string_view reason = {}) {
    return makeJsonPacket(MsgType::FileAccept, 0,
        {{"transfer_id", id}, {"ok", ok}, {"next_offset", next}, {"reason", reason}});
}

Packet completePacket(const std::string& id, std::string_view status, std::string_view digest = {},
                      std::string_view reason = {}) {
    return makeJsonPacket(MsgType::FileComplete, 0,
        {{"transfer_id", id}, {"status", status}, {"sha256", digest}, {"reason", reason}});
}

bool fileMessage(MsgType type) {
    return type == MsgType::FileOffer || type == MsgType::FileAccept || type == MsgType::FileChunk ||
           type == MsgType::FileComplete;
}

} // namespace

FileOffer decodeFileOffer(const Packet& packet) {
    if (packet.header.type != MsgType::FileOffer || packet.payload.size() != packet.header.payload_len ||
        packet.payload.size() > maxMetadata) {
        throw std::invalid_argument("Invalid file offer packet");
    }
    try {
        const auto value = decodeJson(packet);
        FileOffer offer{value.at("transfer_id").get<std::string>(), value.at("filename").get<std::string>(),
                        jsonUnsigned(value, "size"), TransferPurpose::Default,
                        value.value("drag_id", ""), value.value("item_id", "")};
        const auto purpose = std::ranges::find(purposeNames, value.value("purpose", "default"));
        if (!validId(offer.transfer_id) || purpose == purposeNames.end()) {
            throw std::invalid_argument("Invalid file offer ID or purpose");
        }
        offer.purpose = static_cast<TransferPurpose>(purpose - purposeNames.begin());
        validatePurpose(offer.purpose, offer.drag_id, offer.item_id);
        return offer;
    } catch (const Json::exception& error) {
        throw std::invalid_argument(error.what());
    }
}

std::string sanitizeFilename(std::string_view filename) {
    if (const auto split = filename.find_last_of("/\\"); split != std::string_view::npos) {
        filename.remove_prefix(split + 1);
    }
    if (filename.size() >= 2 && filename[1] == ':') {
        filename.remove_prefix(2);
    }
    std::string safe;
    safe.reserve(std::min<std::size_t>(200, filename.size()));
    for (std::size_t i = 0; i < filename.size(); ++i) {
        const auto ch = static_cast<unsigned char>(filename[i]);
        if (ch < 32 || ch == 127 || ch == ':') {
            continue;
        }
        if (ch == '.' && i + 1 < filename.size() && filename[i + 1] == '.') {
            ++i;
            continue;
        }
        safe.push_back(static_cast<char>(ch));
    }
    if (safe.size() > 200) {
        std::size_t boundary = 200;
        while (boundary > 0 && (static_cast<unsigned char>(safe[boundary]) & 0xc0) == 0x80) {
            --boundary;
        }
        safe.resize(boundary);
    }
    const auto first = safe.find_first_not_of(' ');
    const auto last = safe.find_last_not_of(" .");
    if (first == std::string::npos || last == std::string::npos) {
        return "unnamed_file";
    }
    return safe.substr(first, last - first + 1);
}

struct FileTransferManager::Impl {
    Impl(std::filesystem::path path, SendPacket transport, ProgressCallback progress,
         DestinationResolver resolver, OfferValidator validator, DefaultDestinationResolver defaultResolver)
        : directory(std::move(path)), send(std::move(transport)), callback(std::move(progress)),
          destination(std::move(resolver)), validate(std::move(validator)), defaultDestination(std::move(defaultResolver)) {
        if (directory.empty() || !send) {
            throw std::invalid_argument("File transfer requires a download directory and Bulk transport");
        }
        worker = std::thread([this] { run(); });
        workerId = worker.get_id();
    }

    void publish(std::string id, Transfer& transfer, FileTransferState state, std::string detail = {}) {
        const auto now = Clock::now();
        if (state == FileTransferState::Transferring && transfer.last_reported_state == state &&
            now - transfer.last_report < 50ms) {
            return;
        }
        transfer.last_report = now;
        transfer.last_reported_state = state;
        const auto seconds = std::chrono::duration<double>(now - transfer.started).count();
        const auto speed = seconds > 0 ? static_cast<double>(transfer.progressed) / seconds / 1'000'000.0 : 0;
        report({std::move(id), transfer.filename, transfer.progressed, transfer.total, speed, state, std::move(detail), transfer.purpose, transfer.drag_id, transfer.incoming});
    }

    void report(FileTransferProgress progress) const noexcept {
        if (callback) {
            try {
                callback(std::move(progress));
            } catch (...) {
                // Application callbacks must not interrupt file cleanup.
            }
        }
    }

    bool enqueue(Command command, std::size_t cost = 0) {
        {
            std::lock_guard lock(mutex);
            if (stopping || commands.size() >= maxCommands || cost > maxIncomingBytes - queuedBytes) {
                return false;
            }
            commands.emplace_back(std::move(command));
            queuedBytes += cost;
        }
        ready.notify_one();
        return true;
    }

    void cancel(std::string id) {
        {
            std::lock_guard lock(mutex);
            if (stopping || commands.size() >= maxCommands + 2 * maxActive) {
                return;
            }
            const auto alreadyQueued = std::ranges::any_of(commands, [&id](const Command& command) {
                const auto* stop = std::get_if<Cancel>(&command);
                return stop && stop->id == id;
            });
            if (alreadyQueued) {
                return;
            }
            const auto requested = std::ranges::find_if(commands, [&id](const Command& command) {
                const auto* start = std::get_if<Start>(&command);
                return start && start->id == id;
            });
            if (requested == commands.end()) {
                commands.emplace_front(Cancel{std::move(id)});
            } else {
                commands.emplace(std::next(requested), Cancel{std::move(id)});
            }
        }
        ready.notify_one();
    }

    void close() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_all();
        if (std::this_thread::get_id() != workerId) {
            std::lock_guard joinLock(joinMutex);
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    std::optional<Command> takeCommand() {
        std::lock_guard lock(mutex);
        if (stopping || commands.empty()) {
            return std::nullopt;
        }
        auto command = std::move(commands.front());
        commands.pop_front();
        if (const auto* packet = std::get_if<Packet>(&command)) {
            queuedBytes -= packet->payload.size();
        }
        return command;
    }

    bool isStopping() {
        std::lock_guard lock(mutex);
        return stopping;
    }

    void queueSignal(Packet packet) {
        if (signals.size() >= maxCommands) {
            throw std::runtime_error("Bulk signalling queue is full");
        }
        signals.push_back(std::move(packet));
    }

    template<class Map>
    static bool atCapacity(const Map& transfers, TransferPurpose purpose) {
        const bool staged = purpose != TransferPurpose::Default;
        const auto count = std::ranges::count_if(transfers, [staged](const auto& entry) {
            return (entry.second.transfer.purpose != TransferPurpose::Default) == staged;
        });
        return static_cast<std::size_t>(count) >= (staged ? dragFileLimit : maxActive);
    }

    void start(Start& command) {
        const auto& request = command.request;
        const auto& id = command.id;
        auto friendlyName = sanitizeFilename(request.filename);
        if (outgoing.contains(id) || incoming.contains(id)) {
            return;
        }
        try {
            if (atCapacity(outgoing, request.purpose)) {
                throw std::runtime_error("Too many outgoing file transfers");
            }
            const int noFollow = request.purpose != TransferPurpose::Default ? O_NOFOLLOW : 0;
            auto source = std::move(command.opened);
            if (source.get() < 0) {
                source = Descriptor(::open(request.source.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | noFollow));
            }
            if (source.get() < 0) {
                ioError("Open source file");
            }
            struct stat info {};
            if (::fstat(source.get(), &info) != 0) {
                ioError("Inspect source file");
            }
            if (!S_ISREG(info.st_mode) || info.st_size < 0) {
                throw std::runtime_error("Source must be a regular file");
            }
            const auto size = static_cast<std::uint64_t>(info.st_size);
            Json offer{{"transfer_id", id}, {"filename", request.filename}, {"size", size}};
            if (request.purpose != TransferPurpose::Default || !request.drag_id.empty()) {
                offer["purpose"] = purposeNames.at(static_cast<std::size_t>(request.purpose));
                offer["drag_id"] = request.drag_id;
                if (!request.item_id.empty()) {
                    offer["item_id"] = request.item_id;
                }
            }
            auto packet = makeJsonPacket(MsgType::FileOffer, 0, offer);
            if (packet.payload.size() > maxMetadata) {
                throw std::runtime_error("File offer metadata is too large");
            }
            auto it = outgoing.try_emplace(id, friendlyName, size, std::move(source)).first;
            it->second.transfer.purpose = request.purpose;
            it->second.transfer.drag_id = request.drag_id;
            queueSignal(std::move(packet));
            publish(id, it->second.transfer, FileTransferState::Offered);
        } catch (const std::exception& failure) {
            outgoing.erase(id);
            report({id, std::move(friendlyName), 0, 0, 0, FileTransferState::Failed, failure.what(),
                    request.purpose, request.drag_id, false, false});
        }
    }

    void offer(const FileOffer& offer) {
        const auto& id = offer.transfer_id;
        if (incoming.contains(id) || outgoing.contains(id)) {
            return;
        }
        auto filename = sanitizeFilename(offer.filename);
        try {
            if (offer.purpose != TransferPurpose::Default && (!destination || (validate && !validate(offer)))) {
                throw std::runtime_error("Unsolicited staged transfer");
            }
            const auto target = offer.purpose == TransferPurpose::Default
                ? (defaultDestination ? defaultDestination(offer) : directory)
                : destination(offer.purpose, offer.drag_id);
            if (atCapacity(incoming, offer.purpose)) {
                throw std::runtime_error("Too many incoming file transfers");
            }
            if (target.empty()) {
                throw std::runtime_error("No staging destination");
            }
            auto position = incoming.try_emplace(id, target, filename, offer.size).first;
            position->second.transfer.incoming = true;
            position->second.transfer.purpose = offer.purpose;
            position->second.transfer.drag_id = offer.drag_id;
            queueSignal(acceptPacket(id, true, 0));
            publish(id, position->second.transfer, FileTransferState::Offered);
        } catch (const std::exception& failure) {
            incoming.erase(id);
            queueSignal(acceptPacket(id, false, 0, "Could not open destination file"));
            report({id, std::move(filename), 0, offer.size, 0, FileTransferState::Failed, failure.what(),
                    offer.purpose, offer.drag_id, true});
        }
    }

    void accept(const std::string& id, const Json& value) {
        const auto it = outgoing.find(id);
        if (it == outgoing.end()) {
            return;
        }
        auto& item = it->second;
        if (!value.at("ok").get<bool>()) {
            fail(id, FileTransferState::Failed, value.value("reason", "Transfer was rejected"), false);
            return;
        }
        const auto offset = jsonUnsigned(value, "next_offset");
        if (offset > item.enqueued || offset < item.transfer.progressed) {
            throw std::invalid_argument("Invalid file acknowledgement offset");
        }
        if (!item.accepted || offset > item.transfer.progressed) {
            item.accepted = true;
            item.transfer.progressed = offset;
            item.transfer.touched = Clock::now();
            publish(id, item.transfer, FileTransferState::Transferring);
        }
    }

    void chunk(const std::string& id, ByteView payload) {
        const auto it = incoming.find(id);
        if (it == incoming.end()) {
            return;
        }
        auto& incomingFile = it->second;
        auto& item = incomingFile.transfer;
        if (payload.size() <= chunkHeaderSize || payload.size() > chunkHeaderSize + fileTransferChunkSize ||
            chunkOffset(payload) != item.progressed) {
            throw std::invalid_argument("Invalid file chunk size or offset");
        }
        const auto bytes = payload.subspan(chunkHeaderSize);
        const auto expected = std::min<std::uint64_t>(fileTransferChunkSize, item.total - item.progressed);
        if (bytes.size() != expected) {
            throw std::invalid_argument("File chunk does not match the advertised size");
        }
        writeChunk(incomingFile.file.descriptor(), bytes);
        item.digest.add(bytes);
        item.progressed += bytes.size();
        item.touched = Clock::now();
        if (item.progressed - incomingFile.acked >= ackInterval || item.progressed == item.total) {
            queueSignal(acceptPacket(id, true, item.progressed));
            incomingFile.acked = item.progressed;
        }
        publish(id, item, FileTransferState::Transferring);
    }

    void complete(const std::string& id, const Json& value) {
        const auto status = value.at("status").get<std::string>();
        if (status == "sent") {
            const auto it = incoming.find(id);
            if (it == incoming.end()) {
                return;
            }
            auto& item = it->second.transfer;
            const auto supplied = value.at("sha256").get<std::string>();
            if (item.progressed != item.total || !validDigest(supplied) ||
                !constantTimeEquals(item.digest.finish(), supplied)) {
                throw std::runtime_error("File SHA-256 verification failed");
            }
            const auto finalName = it->second.file.publish(item.filename);
            const auto saved = (it->second.directory / finalName).string();
            queueSignal(completePacket(id, "verified", supplied));
            publish(id, item, FileTransferState::Completed, saved);
            incoming.erase(it);
        } else if (status == "verified") {
            const auto it = outgoing.find(id);
            if (it == outgoing.end()) {
                return;
            }
            auto& out = it->second;
            if (!out.awaiting_confirmation || !constantTimeEquals(out.digest, value.at("sha256").get<std::string>())) {
                throw std::invalid_argument("Invalid file verification acknowledgement");
            }
            out.transfer.progressed = out.transfer.total;
            publish(id, out.transfer, FileTransferState::Completed);
            outgoing.erase(it);
        } else if (status == "failed" || status == "cancelled") {
            const auto state = status == "failed" ? FileTransferState::Failed : FileTransferState::Cancelled;
            fail(id, state, value.value("reason", "Peer ended the file transfer"), false);
        } else {
            throw std::invalid_argument("Unknown file completion status");
        }
    }

    void fail(const std::string& id, FileTransferState state, std::string reason, bool tellPeer) {
        bool found{};
        if (const auto it = incoming.find(id); it != incoming.end()) {
            auto finished = incoming.extract(it);
            auto& item = finished.mapped().transfer;
            // Partial file is destroyed before notifying the caller.
            FileTransferProgress progress{id, item.filename, item.progressed, item.total, 0, state, reason, item.purpose, item.drag_id, true};
            finished = {};
            report(std::move(progress));
            found = true;
        } else if (const auto queued = std::ranges::find(deferredStarts, id, &Start::id); queued != deferredStarts.end()) {
            report({id, sanitizeFilename(queued->request.filename), 0, 0, 0, state, reason,
                    queued->request.purpose, queued->request.drag_id});
            deferredStarts.erase(queued);
        } else if (const auto out = outgoing.find(id); out != outgoing.end()) {
            publish(id, out->second.transfer, state, reason);
            outgoing.erase(out);
            found = true;
        }
        if (found && tellPeer) {
            queueSignal(completePacket(id, state == FileTransferState::Cancelled ? "cancelled" : "failed",
                                       {}, reason.substr(0, 400)));
        }
    }

    void handle(Packet packet) {
        std::string id;
        try {
            if (packet.header.type == MsgType::FileChunk) {
                id = chunkId(packet.payload);
                chunk(id, packet.payload);
                return;
            }
            const auto value = decodeJson(packet);
            id = value.at("transfer_id").get<std::string>();
            if (!validId(id)) {
                return;
            }
            if (packet.header.type == MsgType::FileOffer) {
                offer(decodeFileOffer(packet));
            } else if (packet.header.type == MsgType::FileAccept) {
                accept(id, value);
            } else {
                complete(id, value);
            }
        } catch (const std::exception& failure) {
            if (validId(id)) {
                fail(id, FileTransferState::Failed, failure.what(), true);
                if (packet.header.type == MsgType::FileOffer) {
                    queueSignal(acceptPacket(id, false, 0, "Invalid file offer"));
                }
            }
        }
    }

    bool pump(Outgoing& item, const std::string& id) {
        if (!item.accepted || item.awaiting_confirmation) {
            return false;
        }
        if (!item.staged) {
            if (item.enqueued == item.transfer.total) {
                item.digest = item.transfer.digest.finish();
                item.staged = completePacket(id, "sent", item.digest);
            } else if (item.enqueued - item.transfer.progressed < windowSize) {
                const auto size = std::min<std::uint64_t>(fileTransferChunkSize, item.transfer.total - item.enqueued);
                auto payload = readChunk(item.file.get(), id, item.enqueued, static_cast<std::size_t>(size));
                item.transfer.digest.add(ByteView(payload).subspan(chunkHeaderSize));
                item.staged = makePacket(MsgType::FileChunk, 0, std::move(payload));
            }
        }
        if (!item.staged || !send(*item.staged)) {
            return false;
        }
        if (item.staged->header.type == MsgType::FileComplete) {
            item.awaiting_confirmation = true;
        } else {
            item.enqueued += item.staged->payload.size() - chunkHeaderSize;
        }
        item.staged.reset();
        return true;
    }

    bool pumpSends() {
        bool sent{};
        while (!signals.empty() && send(signals.front())) {
            signals.pop_front();
            sent = true;
        }
        if (!signals.empty()) {
            return sent;
        }
        for (auto it = outgoing.begin(); it != outgoing.end();) {
            auto& [id, transfer] = *it++;
            try {
                sent = pump(transfer, id) || sent;
            } catch (const std::exception& error) {
                const auto failed = id;
                fail(failed, FileTransferState::Failed, error.what(), true);
            }
        }
        return sent;
    }

    void expire() {
        const auto now = Clock::now();
        for (auto it = incoming.begin(); it != incoming.end();) {
            const auto& [id, item] = *it++;
            if (now - item.transfer.touched > peerTimeout) {
                const auto expired = id;
                fail(expired, FileTransferState::Failed, "File transfer timed out", true);
            }
        }
        for (auto it = outgoing.begin(); it != outgoing.end();) {
            const auto& [id, item] = *it++;
            if (now - item.transfer.touched > peerTimeout) {
                const auto expired = id;
                fail(expired, FileTransferState::Failed, "File transfer timed out", true);
            }
        }
    }

    void run() noexcept {
        std::string reason = "Bulk channel closed";
        try {
            auto nextExpiry = Clock::now();
            while (!isStopping()) {
                while (!deferredStarts.empty() && !atCapacity(outgoing, TransferPurpose::Default)) {
                    auto request = std::move(deferredStarts.front());
                    deferredStarts.pop_front();
                    start(request);
                }
                for (int i = 0; i < 32; ++i) {
                    auto command = takeCommand();
                    if (!command) {
                        break;
                    }
                    if (auto* request = std::get_if<Start>(&*command)) {
                        if (request->request.purpose == TransferPurpose::Default &&
                            atCapacity(outgoing, TransferPurpose::Default) && deferredStarts.size() < maxCommands) {
                            deferredStarts.push_back(std::move(*request));
                        } else {
                            start(*request);
                        }
                    } else if (auto* stop = std::get_if<Cancel>(&*command)) {
                        fail(stop->id, FileTransferState::Cancelled, "Cancelled locally", true);
                    } else {
                        handle(std::move(std::get<Packet>(*command)));
                    }
                }
                if (isStopping()) {
                    break;
                }
                const auto now = Clock::now();
                if (now >= nextExpiry) {
                    expire();
                    nextExpiry = now + 250ms;
                }
                if (!pumpSends()) {
                    const auto delay = signals.empty() && outgoing.empty() ? 250ms : 2ms;
                    std::unique_lock lock(mutex);
                    ready.wait_for(lock, delay, [this] { return stopping || !commands.empty(); });
                }
            }
        } catch (const std::exception& error) {
            reason = error.what();
        } catch (...) {
            reason = "File transfer worker failed";
        }
        std::deque<Command> remaining;
        {
            std::lock_guard lock(mutex);
            stopping = true;
            std::swap(remaining, commands);
            queuedBytes = 0;
        }

        try {
            while (!incoming.empty()) {
                const auto id = incoming.begin()->first;
                fail(id, FileTransferState::Cancelled, reason, false);
            }
            while (!outgoing.empty()) {
                const auto id = outgoing.begin()->first;
                fail(id, FileTransferState::Cancelled, reason, false);
            }
            while (!deferredStarts.empty()) {
                const auto id = deferredStarts.front().id;
                fail(id, FileTransferState::Cancelled, reason, false);
            }
            for (const auto& command : remaining) {
                if (const auto* start = std::get_if<Start>(&command)) {
                    report({start->id, sanitizeFilename(start->request.filename), 0, 0, 0, FileTransferState::Cancelled,
                            reason, start->request.purpose, start->request.drag_id});
                }
            }
        } catch (...) {
            incoming.clear();
            outgoing.clear();
        }
    }

    const std::filesystem::path directory;
    SendPacket send;
    ProgressCallback callback;
    DestinationResolver destination;
    OfferValidator validate;
    DefaultDestinationResolver defaultDestination;
    std::map<std::string, Incoming> incoming;
    std::map<std::string, Outgoing> outgoing;
    std::deque<Packet> signals;
    std::deque<Start> deferredStarts;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Command> commands;
    std::size_t queuedBytes{};
    bool stopping{};
    std::mutex joinMutex;
    std::thread worker;
    std::thread::id workerId;
};

FileTransferManager::FileTransferManager(std::filesystem::path download_directory, SendPacket send,
                                         ProgressCallback progress, DestinationResolver destination,
                                         OfferValidator validate, DefaultDestinationResolver defaultDestination)
    : impl_(std::make_unique<Impl>(std::move(download_directory), std::move(send), std::move(progress),
                                  std::move(destination), std::move(validate), std::move(defaultDestination))) {}
FileTransferManager::~FileTransferManager() { close(); }

std::string FileTransferManager::sendFile(const std::filesystem::path& source, std::string filename) {
    return sendFile(FileTransferRequest{source, std::move(filename), TransferPurpose::Default, {}, {}, {}});
}

std::string FileTransferManager::sendFile(const FileTransferRequest& request) {
    return sendOpenedFile(request, -1);
}

std::string FileTransferManager::sendOpenedFile(const FileTransferRequest& request, int descriptor) {
    Descriptor opened(descriptor);
    if (request.source.empty()) {
        throw std::invalid_argument("Source file path is empty");
    }
    validatePurpose(request.purpose, request.drag_id, request.item_id);
    auto copy = request;
    if (copy.filename.empty()) {
        copy.filename = copy.source.filename().string();
    }
    if (copy.filename.size() > 4096) {
        throw std::invalid_argument("Filename is too long");
    }
    auto id = copy.transfer_id.empty() ? generateRandomHex(idSize) : copy.transfer_id;
    if (!validId(id)) {
        throw std::invalid_argument("Invalid transfer ID");
    }
    if (!impl_->enqueue(Start{id, std::move(copy), std::move(opened)})) {
        throw std::runtime_error("File transfer queue is full or closed");
    }
    return id;
}

bool FileTransferManager::receive(Packet packet) {
    const auto size = packet.payload.size();
    if (!fileMessage(packet.header.type) || size != packet.header.payload_len ||
        size > (packet.header.type == MsgType::FileChunk ? chunkHeaderSize + fileTransferChunkSize : maxMetadata)) {
        return false;
    }
    return impl_->enqueue(std::move(packet), size);
}

void FileTransferManager::cancel(std::string_view transfer_id) {
    if (validId(transfer_id)) {
        impl_->cancel(std::string(transfer_id));
    }
}

void FileTransferManager::close() { impl_->close(); }

std::filesystem::path FileTransferManager::defaultDownloadDirectory() {
    const auto* home = std::getenv("HOME");
    if (!home || *home == '\0') {
        throw std::runtime_error("The home directory is unavailable");
    }
    return std::filesystem::path(home) / "Downloads" / "LanRemote";
}

} // namespace lanremote
