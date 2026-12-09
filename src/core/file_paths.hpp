#pragma once

#include <string>
#include <utility>

#include <unistd.h>

namespace lanremote::file_paths {

class Descriptor {
public:
    explicit Descriptor(int value = -1) : fd_(value) {}
    ~Descriptor() { if (fd_ >= 0) ::close(fd_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    Descriptor(Descriptor&& other) noexcept : fd_(other.release()) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        std::swap(fd_, other.fd_);
        return *this;
    }

    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

std::string versionedName(const std::string& name, std::size_t version);
// Uses an exclusive rename when available. A successful link fallback leaves the old entry to unlink.
int renameExclusive(int fromDirectory, const char* from, int toDirectory, const char* to, bool& linked);

} // namespace lanremote::file_paths
