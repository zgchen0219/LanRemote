#include "core/staging_store.hpp"

#include "core/file_paths.hpp"
#include "core/file_transfer.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace lanremote {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr std::string_view completedPrefix = ".completed-";

[[noreturn]] void stagingError(const char* message) {
    throw std::system_error(errno, std::generic_category(), message);
}

using file_paths::Descriptor;

bool safeComponent(std::string_view value) {
    return !value.empty() && value.size() <= 96 &&
        value.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-") == value.npos;
}

void checkBatch(std::string_view session, std::string_view drag) {
    if (!safeComponent(session) || !safeComponent(drag)) {
        throw std::invalid_argument("Invalid staging session or batch ID");
    }
}

Descriptor openDirectory(const fs::path& path, bool create = false) {
    const auto absolute = fs::absolute(path);
    Descriptor directory(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.get() < 0) {
        stagingError("Open filesystem root");
    }
    for (const auto& component : absolute.relative_path()) {
        if (component == "..") {
            throw std::invalid_argument("Path traversal in staging directory");
        }
        if (component.empty() || component == ".") {
            continue;
        }
        if (create && ::mkdirat(directory.get(), component.c_str(), 0700) != 0 && errno != EEXIST) {
            stagingError("Create staging directory");
        }
        const int next = ::openat(directory.get(), component.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) {
            stagingError("Open staging directory");
        }
        directory = Descriptor(next);
    }
    return Descriptor(directory.release());
}

Descriptor privateDirectory(const fs::path& path) {
    auto directory = openDirectory(path, true);
    if (::fchmod(directory.get(), 0700) != 0) {
        stagingError("Set staging directory permissions");
    }
    return Descriptor(directory.release());
}

std::uint64_t addBytes(std::uint64_t a, std::uint64_t b) {
    return b > std::numeric_limits<std::uint64_t>::max() - a ? std::numeric_limits<std::uint64_t>::max() : a + b;
}

std::uint64_t batchBytes(const fs::path& path) {
    std::uint64_t bytes{};
    std::error_code error;
    for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        std::error_code entryError;
        if (fs::is_regular_file(it->symlink_status(entryError))) {
            const auto size = it->file_size(entryError);
            if (!entryError) {
                bytes = addBytes(bytes, size);
            }
        }
    }
    return bytes;
}

bool realDirectory(const fs::directory_entry& entry) {
    std::error_code error;
    return fs::is_directory(entry.symlink_status(error));
}

void copyData(int input, int output) {
    std::array<char, 64 * 1024> buffer;
    for (;;) {
        const auto count = ::read(input, buffer.data(), buffer.size());
        if (count == 0) {
            break;
        }
        if (count < 0) {
            if (errno == EINTR) continue;
            stagingError("Read staged file");
        }
        for (ssize_t offset = 0; offset < count;) {
            const auto written = ::write(output, buffer.data() + offset, static_cast<std::size_t>(count - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) stagingError("Copy staged file");
            offset += written;
        }
    }
    if (::fsync(output) != 0) stagingError("Flush copied staged file");
}

std::string publish(int source, const char* oldName, int target, const std::string& newName) {
    for (std::size_t version = 0; version < 10000; ++version) {
        auto candidate = file_paths::versionedName(newName, version);
        bool linked{};
        if (file_paths::renameExclusive(source, oldName, target, candidate.c_str(), linked) == 0) {
            if (linked && ::unlinkat(source, oldName, 0) != 0) {
                const int saved = errno;
                ::unlinkat(target, candidate.c_str(), 0);
                errno = saved;
                stagingError("Unlink old staging name");
            }
            return candidate;
        }
        if (errno != EEXIST) stagingError("Move staged file");
    }
    throw std::runtime_error("No available download filename");
}

} // namespace

StagingStore::StagingStore(fs::path root) : root_(fs::absolute(root)) {
    if (root.empty() || root_ == root_.root_path() || root_.filename().empty() || root_.filename() == ".") {
        throw std::invalid_argument("Invalid staging root");
    }
}

StagingStore::~StagingStore() {
    for (const auto& [session, fd] : sessions_) {
        ::close(fd);
    }
}

fs::path StagingStore::defaultRoot() {
    const auto* home = std::getenv("HOME");
#ifndef __APPLE__
    const auto* cache = std::getenv("XDG_CACHE_HOME");
    if (cache && fs::path(cache).is_absolute()) {
        return fs::path(cache) / "lanremote" / "staging";
    }
#endif
    if (!home || !*home) {
        throw std::runtime_error("The home directory is unavailable");
    }
#ifdef __APPLE__
    return fs::path(home) / "Library" / "Caches" / "LanRemote" / "staging";
#else
    return fs::path(home) / ".cache" / "lanremote" / "staging";
#endif
}

fs::path StagingStore::batchDirectory(std::string_view session, std::string_view drag, bool clipboard) {
    checkBatch(session, drag);
    std::lock_guard lock(mutex_);
    static_cast<void>(privateDirectory(root_));
    const auto sessionPath = root_ / session;
    if (!sessions_.contains(session)) {
        auto lease = privateDirectory(sessionPath);
        if (::flock(lease.get(), LOCK_SH | LOCK_NB) != 0) {
            stagingError("Lease staging session");
        }
        sessions_.emplace(std::string(session), lease.get());
        static_cast<void>(lease.release());
    }
    auto batch = sessionPath / drag;
    static_cast<void>(privateDirectory(batch));
    if (clipboard) {
        batch /= "clipboard_staging";
        static_cast<void>(privateDirectory(batch));
    }
    return batch;
}

void StagingStore::markCompleted(std::string_view session, std::string_view drag) {
    checkBatch(session, drag);
    std::lock_guard lock(mutex_);
    const auto directory = openDirectory(root_ / session);
    const auto marker = std::string(completedPrefix) + std::string(drag);
    Descriptor file(::openat(directory.get(), marker.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_WRONLY, 0600));
    if (file.get() < 0 && errno != EEXIST) {
        stagingError("Record staging completion");
    }
}

void StagingStore::pruneExpired(std::chrono::seconds ttl, std::uint64_t quota_bytes) {
    std::lock_guard lock(mutex_);
    static_cast<void>(privateDirectory(root_));
    const auto now = fs::file_time_type::clock::now();
    struct Batch {
        fs::path path;
        fs::path marker;
        fs::file_time_type completed;
        std::uint64_t bytes;
    };
    std::vector<Batch> eligible;
    std::uint64_t total{};
    for (const auto& session : fs::directory_iterator(root_)) {
        if (!realDirectory(session) || !safeComponent(session.path().filename().string())) continue;
        std::error_code error;
        const auto modified = session.last_write_time(error);
        if (!error && now - modified >= ttl && !sessions_.contains(session.path().filename().string())) {
            auto lease = openDirectory(session.path());
            if (::flock(lease.get(), LOCK_EX | LOCK_NB) == 0) {
                fs::remove_all(session.path(), error);
                if (!error) continue;
            }
        }
        for (const auto& batch : fs::directory_iterator(session.path(), error)) {
            const auto name = batch.path().filename().string();
            if (!realDirectory(batch) || !safeComponent(name)) continue;
            const auto bytes = batchBytes(batch.path());
            total = addBytes(total, bytes);
            const auto marker = session.path() / (std::string(completedPrefix) + name);
            std::error_code markerError;
            if (!fs::is_regular_file(fs::symlink_status(marker, markerError))) continue;
            const auto completed = fs::last_write_time(marker, markerError);
            if (!markerError && now - completed >= 10min) {
                eligible.push_back({batch.path(), marker, completed, bytes});
            }
        }
    }
    std::ranges::sort(eligible, {}, &Batch::completed);
    for (const auto& batch : eligible) {
        if (total <= quota_bytes) break;
        std::error_code error;
        fs::remove_all(batch.path, error);
        if (!error) {
            fs::remove(batch.marker, error);
            total -= batch.bytes;
        }
    }
}

fs::path StagingStore::promoteToDefaultDirectory(const fs::path& staged, const fs::path& default_dir) {
    std::lock_guard lock(mutex_);
    const auto absolute = fs::absolute(staged);
    const auto relative = absolute.lexically_relative(root_);
    auto part = relative.begin();
    for (int field = 0; field < 2; ++field) {
        if (part == relative.end() || !safeComponent(part->string())) {
            throw std::invalid_argument("Source is outside the staging batches");
        }
        ++part;
    }
    if (part != relative.end() && *part == "clipboard_staging" && std::next(part) != relative.end()) ++part;
    if (part == relative.end() || std::next(part) != relative.end() || *part == "." || *part == "..") {
        throw std::invalid_argument("Invalid staged filename");
    }
    auto from = openDirectory(absolute.parent_path());
    Descriptor input(::openat(from.get(), part->c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat info {};
    if (input.get() < 0 || ::fstat(input.get(), &info) != 0 || !S_ISREG(info.st_mode)) {
        throw std::invalid_argument("Staged source must be a regular file");
    }
    // Match the legacy download path policy. The final directory must be real.
    fs::create_directories(default_dir);
    Descriptor target(::open(default_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (target.get() < 0) stagingError("Open default downloads directory");
    const auto name = sanitizeFilename(part->string());
    try {
        return default_dir / publish(from.get(), part->c_str(), target.get(), name);
    } catch (const std::system_error& error) {
        if (error.code() != std::errc::cross_device_link) throw;
    }
    const auto temp = ".lanremote-" + generateRandomHex(16) + ".part";
    Descriptor output(::openat(target.get(), temp.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600));
    if (output.get() < 0) stagingError("Create temporary download");
    try {
        copyData(input.get(), output.get());
        const auto saved = publish(target.get(), temp.c_str(), target.get(), name);
        if (::unlinkat(from.get(), part->c_str(), 0) != 0) {
            const int savedError = errno;
            ::unlinkat(target.get(), saved.c_str(), 0);
            errno = savedError;
            stagingError("Remove copied staging source");
        }
        return default_dir / saved;
    } catch (...) {
        ::unlinkat(target.get(), temp.c_str(), 0);
        throw;
    }
}

} // namespace lanremote
