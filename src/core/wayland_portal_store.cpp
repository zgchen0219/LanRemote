#include "core/wayland_portal_store.hpp"

#include "net/trust_store.hpp"

#include <array>
#include <cerrno>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace lanremote {
namespace {

constexpr std::size_t maxTokenBytes = 4096;
constexpr std::size_t maxDocumentBytes = 32 * 1024;

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    int get() const { return fd_; }

private:
    int fd_;
};

[[noreturn]] void fileError(const char* message) {
    throw std::system_error(errno, std::generic_category(), message);
}

bool validToken(std::string_view token) {
    return !token.empty() && token.size() <= maxTokenBytes &&
        token.find('\0') == std::string_view::npos;
}

} // namespace

WaylandPortalStore::WaylandPortalStore() : WaylandPortalStore(defaultConfigDirectory()) {}

WaylandPortalStore::WaylandPortalStore(std::filesystem::path directory)
    : path_(std::move(directory) / "wayland_portal.json") {}

std::optional<std::string> WaylandPortalStore::loadToken() const {
    auto state = loadState();
    return state ? std::optional(std::move(state->token)) : std::nullopt;
}

std::optional<PortalTokenState> WaylandPortalStore::loadState() const {
    const Descriptor input(::open(path_.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat status{};
    if (input.get() < 0 || ::fstat(input.get(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != ::geteuid() || (status.st_mode & 0777) != 0600 ||
        status.st_size < 0 || static_cast<std::uintmax_t>(status.st_size) > maxDocumentBytes) {
        return std::nullopt;
    }

    std::string contents;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto count = ::read(input.get(), buffer.data(), buffer.size());
        if (count == 0) {
            break;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count < 0 || static_cast<std::size_t>(count) > maxDocumentBytes - contents.size()) {
            return std::nullopt;
        }
        contents.append(buffer.data(), static_cast<std::size_t>(count));
    }

    auto document = nlohmann::json::parse(contents, nullptr, false);
    if (!document.is_object()) {
        return std::nullopt;
    }
    const auto entry = document.find("restore_token");
    if (entry == document.end() || !entry->is_string()) {
        return std::nullopt;
    }
    auto token = entry->get<std::string>();
    if (!validToken(token)) {
        return std::nullopt;
    }
    const auto checked = document.find("clipboard_checked");
    if (checked != document.end() && !checked->is_boolean()) return std::nullopt;
    return PortalTokenState{std::move(token), checked != document.end() && checked->get<bool>()};
}

void WaylandPortalStore::saveToken(std::string_view token) const {
    saveState(token, false);
}

void WaylandPortalStore::saveState(std::string_view token, bool clipboard_checked) const {
    if (!validToken(token)) {
        throw std::invalid_argument("Invalid Wayland restore token");
    }
    const auto contents = nlohmann::json{{"restore_token", token}, {"clipboard_checked", clipboard_checked}}.dump() + '\n';
    std::filesystem::create_directories(path_.parent_path());
    const auto pattern = path_.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const Descriptor output(::mkstemp(temporary.data()));
    if (output.get() < 0) {
        fileError("Create Wayland token file");
    }

    try {
        if (::fchmod(output.get(), 0600) != 0) {
            fileError("Set Wayland token file mode");
        }
        std::size_t offset{};
        while (offset < contents.size()) {
            const auto count = ::write(output.get(), contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                fileError("Write Wayland token");
            }
            offset += static_cast<std::size_t>(count);
        }
        if (::fsync(output.get()) != 0) {
            fileError("Flush Wayland token");
        }
        if (::rename(temporary.data(), path_.c_str()) != 0) {
            fileError("Publish Wayland token");
        }
    } catch (...) {
        ::unlink(temporary.data());
        throw;
    }
}

void WaylandPortalStore::clearToken() const {
    if (::unlink(path_.c_str()) != 0 && errno != ENOENT) {
        fileError("Clear Wayland token");
    }
}

} // namespace lanremote
