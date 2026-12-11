#include "core/ssh_config_writer.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace lanremote {
namespace {

constexpr std::string_view beginMarker = "# BEGIN LANREMOTE ";
constexpr std::string_view endMarker = "# END LANREMOTE ";

bool safeName(char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
}

char asciiLower(char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
}

bool safeShortIdChar(char ch) {
    return safeName(ch) || ch == '*' || ch == '~' || ch == '$' || ch == '=';
}

std::string sanitizeHostKeyAliasSuffix(std::string_view short_id) {
    std::string out;
    out.reserve(short_id.size() + 6);
    for (const auto ch : short_id) {
        switch (ch) {
        case '*': out += "-star"; break;
        case '~': out += "-tilde"; break;
        case '$': out += "-dollar"; break;
        case '=': out += "-eq"; break;
        default: out += asciiLower(ch); break;
        }
    }
    return out;
}

bool control(unsigned char ch) { return ch < 32 || ch == 127; }

void validateDeviceId(std::string_view id) {
    if (id.empty() || std::ranges::any_of(id, [](unsigned char ch) { return ch == ' ' || control(ch); })) {
        throw std::invalid_argument("Invalid SSH device ID");
    }
}

std::string shellArgument(std::string_view value) {
    std::string quoted = "\"";
    for (const auto ch : value) {
        // OpenSSH expands percent tokens before passing ProxyCommand to the shell.
        if (ch == '%') quoted += '%';
        if (ch == '"' || ch == '\\' || ch == '$' || ch == '`') quoted += '\\';
        quoted += ch;
    }
    return quoted + '"';
}

[[noreturn]] void fileError(const char* action) {
    throw std::system_error(errno, std::generic_category(), action);
}

class File {
public:
    explicit File(int fd) : fd_(fd) {}
    ~File() { if (fd_ >= 0) ::close(fd_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    int get() const { return fd_; }

private:
    int fd_;
};

std::string readConfig(const std::filesystem::path& path, bool& privateMode) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return {};
        fileError("Inspect SSH config");
    }
    if (!S_ISREG(st.st_mode)) throw std::runtime_error("SSH config must be a regular file");
    const File file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (file.get() < 0 || ::fstat(file.get(), &st) != 0) fileError("Open SSH config");
    if (!S_ISREG(st.st_mode)) throw std::runtime_error("SSH config must be a regular file");
    privateMode = (st.st_mode & 0777) == 0600;
    std::string contents;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto count = ::read(file.get(), buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) fileError("Read SSH config");
        if (!count) return contents;
        contents.append(buffer.data(), static_cast<std::size_t>(count));
    }
}

void writeConfig(const std::filesystem::path& path, std::string_view contents) {
    const auto pattern = path.string() + ".XXXXXX";
    std::vector<char> temporary(pattern.begin(), pattern.end());
    temporary.push_back('\0');
    const File file(::mkstemp(temporary.data()));
    if (file.get() < 0) fileError("Create temporary SSH config");
    try {
        if (::fchmod(file.get(), 0600) != 0) fileError("Protect temporary SSH config");
        while (!contents.empty()) {
            const auto count = ::write(file.get(), contents.data(), contents.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) fileError("Write SSH config");
            contents.remove_prefix(static_cast<std::size_t>(count));
        }
        if (::fsync(file.get()) != 0) fileError("Flush SSH config");
        if (::rename(temporary.data(), path.c_str()) != 0) fileError("Replace SSH config");
    } catch (...) {
        ::unlink(temporary.data());
        throw;
    }
}

std::string rewriteConfig(std::string_view original, std::string_view id, std::string_view block,
                          std::string_view alias) {
    std::string output;
    const auto begin = std::string(beginMarker) + std::string(id);
    const auto end = std::string(endMarker) + std::string(id);
    bool inside = false;
    bool replaced = false;
    bool otherManaged = false;
    std::size_t firstSection = std::string::npos;
    while (!original.empty()) {
        const auto newline = original.find('\n');
        const auto count = newline == original.npos ? original.size() : newline + 1;
        const auto fullLine = original.substr(0, count);
        auto line = fullLine;
        if (line.ends_with('\n')) line.remove_suffix(1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        original.remove_prefix(count);
        if (inside) {
            if (line == end) inside = false;
            else if (line.starts_with(beginMarker) || line.starts_with(endMarker)) {
                throw std::runtime_error("Malformed LanRemote SSH config block");
            }
            continue;
        }
        if (line == begin) {
            inside = true;
            if (!replaced) output += block;
            replaced = true;
            continue;
        }
        if (line.starts_with(beginMarker)) {
            // Insert before the marker as well as its Host header, so blocks
            // for different devices never become nested.
            if (firstSection == std::string::npos) firstSection = output.size();
            otherManaged = true;
        } else if (line.starts_with(endMarker)) {
            otherManaged = false;
        } else if (otherManaged && !alias.empty() && line.starts_with("Host ") &&
                   std::ranges::equal(line.substr(5), alias, {}, asciiLower, asciiLower)) {
            throw std::invalid_argument("SSH alias is already managed for another LanRemote device");
        }
        const auto first = line.find_first_not_of(" \t");
        if (firstSection == std::string::npos && first != line.npos) {
            const auto keywordEnd = line.find_first_of(" \t=", first);
            auto keyword = std::string(line.substr(first, keywordEnd - first));
            std::ranges::transform(keyword, keyword.begin(), asciiLower);
            if (keyword == "host" || keyword == "match") firstSection = output.size();
        }
        output += fullLine;
    }
    if (inside) throw std::runtime_error("Missing end of LanRemote SSH config block");
    if (!replaced && !block.empty()) {
        if (firstSection != std::string::npos) {
            output.insert(firstSection, block);
        } else {
            if (!output.empty() && output.back() != '\n') output += '\n';
            output += block;
        }
    }
    return output;
}

void update(const std::filesystem::path& path, std::string_view id, std::string_view block, std::string_view alias) {
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
    struct stat st{};
    if (::lstat(parent.c_str(), &st) != 0) {
        if (errno != ENOENT) fileError("Inspect SSH config directory");
        if (block.empty()) return;
        if (parent.has_parent_path()) std::filesystem::create_directories(parent.parent_path());
        if (::mkdir(parent.c_str(), 0700) != 0 && errno != EEXIST) fileError("Create SSH config directory");
        if (::lstat(parent.c_str(), &st) != 0) fileError("Inspect SSH config directory");
    }
    if (!S_ISDIR(st.st_mode)) throw std::runtime_error("SSH config parent must be a regular directory");
    const auto lockPath = parent / ("." + path.filename().string() + ".lanremote.lock");
    const File lock(::open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (lock.get() < 0) fileError("Open SSH config lock");
    int locked;
    do {
        locked = ::flock(lock.get(), LOCK_EX);
    } while (locked != 0 && errno == EINTR);
    if (locked != 0) fileError("Lock SSH config");
    bool privateMode = false;
    const auto original = readConfig(path, privateMode);
    const auto result = rewriteConfig(original, id, block, alias);
    if (original != result || (!block.empty() && !privateMode)) writeConfig(path, result);
}

} // namespace

std::string suggestSshAlias(std::string_view device_name, std::string_view short_id) {
    std::string alias = "lr-";
    const auto append = [&](std::string_view source) {
        for (const auto ch : source) {
            if (alias.size() >= 64) break;
            if (safeName(ch) && ch != '-') alias += asciiLower(ch);
            else if (alias.back() != '-') alias += '-';
        }
        if (alias.size() > 3 && alias.back() == '-') alias.pop_back();
    };
    append(device_name);
    if (alias.size() == 3) append(short_id);
    if (alias.size() == 3) alias += "device";
    return alias;
}

std::string formatSshConfigBlock(const SshConfigEntry& entry) {
    const auto validName = [](std::string_view name) {
        return !name.empty() && name.size() <= 64 && std::ranges::all_of(name, safeName);
    };
    const auto validShortId = [](std::string_view id) {
        return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, safeShortIdChar);
    };
    validateDeviceId(entry.device_id);
    if (!validName(entry.alias) || (!entry.user.empty() && !validName(entry.user))) {
        throw std::invalid_argument("SSH alias and user must use 1 to 64 letters, digits, ., _ or -");
    }
    if (!validShortId(entry.short_id)) {
        throw std::invalid_argument("Invalid SSH device short ID");
    }
    if (entry.proxy_binary.empty() || std::ranges::any_of(entry.proxy_binary, control)) {
        throw std::invalid_argument("Invalid SSH proxy binary");
    }
    if (entry.mode != "auto" && entry.mode != "lan" && entry.mode != "wan") {
        throw std::invalid_argument("Invalid SSH connection mode");
    }
    const auto hostKeySuffix = sanitizeHostKeyAliasSuffix(entry.short_id);
    auto block = std::string(beginMarker) + entry.device_id + "\nHost " + entry.alias +
        "\n    HostName " + entry.alias + "\n    HostKeyAlias lr-" + hostKeySuffix + '\n';
    if (!entry.user.empty()) block += "    User " + entry.user + '\n';
    block += "    ProxyCommand " + shellArgument(entry.proxy_binary) + " --ssh-proxy --device " +
        shellArgument(entry.device_id);
    if (entry.mode != "auto") block += " --mode " + entry.mode;
    return block + "\n    ServerAliveInterval 15\n    ServerAliveCountMax 3\n    ControlMaster auto\n"
        "    ControlPath ~/.ssh/lr-cm-%C\n    ControlPersist 10m\n" + std::string(endMarker) + entry.device_id + '\n';
}

void upsertSshConfig(const std::filesystem::path& path, const SshConfigEntry& entry) {
    update(path, entry.device_id, formatSshConfigBlock(entry), entry.alias);
}

void removeSshConfig(const std::filesystem::path& path, std::string_view device_id) {
    validateDeviceId(device_id);
    update(path, device_id, {}, {});
}

} // namespace lanremote
