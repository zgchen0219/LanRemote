#pragma once

#include "net/connection_arbiter.hpp"

#include <chrono>
#include <string>

#include <unistd.h>

namespace lanremote {

struct SshProxyOptions {
    std::string device;
    ConnectionMode mode{ConnectionMode::PreferLan};
    std::chrono::seconds timeout{15};
};

// Takes ownership of both descriptors, including on authentication failure.
// Throws on setup, authentication or local I/O errors.
void runSshProxy(const SshProxyOptions& options, int inFd = STDIN_FILENO, int outFd = STDOUT_FILENO);

} // namespace lanremote
