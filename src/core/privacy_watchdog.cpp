#include "core/privacy_watchdog.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstdint>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <sys/prctl.h>
#endif

extern char** environ;

namespace lanremote {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::size_t snapshotLimit = 16 * 1024 * 1024;

void closeFd(int& fd) {
    if (fd >= 0) close(std::exchange(fd, -1));
}

bool writeAll(int fd, std::string_view message, Clock::time_point deadline = Clock::time_point::max()) {
    sigset_t blocked, previous, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &blocked, &previous) != 0) return false;
    sigpending(&pending);
    const bool alreadyPending = sigismember(&pending, SIGPIPE) == 1;
    bool broken = false;
    while (!message.empty()) {
        const auto n = write(fd, message.data(), message.size());
        if (n > 0) {
            message.remove_prefix(static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EAGAIN) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            pollfd ready{fd, POLLOUT, 0};
            if (remaining <= 0ms || poll(&ready, 1, static_cast<int>(remaining.count())) <= 0) break;
        } else if (n == 0 || errno != EINTR) {
            broken = n < 0 && errno == EPIPE;
            break;
        }
    }
    if (broken && !alreadyPending) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE) == 1) {
            int signal{};
            sigwait(&blocked, &signal);
        }
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    return message.empty();
}

std::string executablePath() {
#ifdef __APPLE__
    std::uint32_t size{};
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    if (_NSGetExecutablePath(path.data(), &size) != 0) return {};
    path.resize(path.find('\0'));
    return path;
#elif defined(__linux__)
    return "/proc/self/exe";
#else
    return {};
#endif
}

bool makePipe(int (&fds)[2]) {
#ifdef __linux__
    if (pipe2(fds, O_CLOEXEC) != 0) return false;
#else
    if (pipe(fds) != 0) return false;
#endif
    for (int& fd : fds) {
        const auto duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        closeFd(fd);
        fd = duplicate;
        if (fd < 0) return false;
    }
    return true;
}

#ifdef __linux__
volatile std::sig_atomic_t parentTerminated{};
void parentDied(int) { parentTerminated = 1; }
#endif

} // namespace

#ifdef __linux__
bool muteLinuxPrivacySnapshotAudio(const nlohmann::json& snapshot);
#endif

int runPrivacyWatchdogLoop(int in_fd, int ack_fd, RestoreFn restore, RestoreFn mute_audio) {
    nlohmann::json snapshot;
    std::string line;
    std::array<char, 8192> bytes{};
    try {
        for (;;) {
#ifdef __linux__
            if (parentTerminated && !snapshot.is_null()) break;
#endif
            const auto n = read(in_fd, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            for (decltype(+n) i = 0; i < n; ++i) {
                if (bytes[i] != '\n') {
                    if (line.size() >= snapshotLimit) throw std::runtime_error("Privacy snapshot too large");
                    line.push_back(bytes[i]);
                    continue;
                }
                const auto command = nlohmann::json::parse(line, nullptr, false);
                line.clear();
                if (!command.is_object()) continue;
                const auto op = command.value("op", std::string{});
                if (op == "disarm") return 0;
                if (op == "mute_audio") {
                    bool muted = false;
                    if (!snapshot.is_null() && mute_audio) {
                        try { muted = mute_audio(snapshot); } catch (...) {}
                    }
                    if (!writeAll(ack_fd, muted ? "OK\n" : "NO\n")) throw std::runtime_error("Watchdog pipe closed");
                } else if (op == "arm" && command.contains("snapshot") && command["snapshot"].is_object()) {
                    snapshot = command["snapshot"];
                    if (!writeAll(ack_fd, "OK\n")) throw std::runtime_error("Watchdog pipe closed");
                }
            }
        }
    } catch (...) {
    }
    try {
        return snapshot.is_null() || restore(snapshot) ? 0 : 1;
    } catch (...) {
        return 1;
    }
}

int runPlatformPrivacyWatchdog() {
#ifdef __linux__
    struct sigaction action{};
    action.sa_handler = parentDied;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, nullptr) != 0 || prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) return 1;
#endif
#ifdef __linux__
    return runPrivacyWatchdogLoop(STDIN_FILENO, STDOUT_FILENO, restorePrivacySnapshot, muteLinuxPrivacySnapshotAudio);
#else
    return runPrivacyWatchdogLoop(STDIN_FILENO, STDOUT_FILENO, restorePrivacySnapshot);
#endif
}

PrivacyWatchdogClient::PrivacyWatchdogClient(std::vector<std::string> command) : command_(std::move(command)) {}
PrivacyWatchdogClient::~PrivacyWatchdogClient() { recover(); }

bool PrivacyWatchdogClient::start() {
    if (command_.empty()) command_ = {executablePath(), "--privacy-watchdog"};
    if (command_.front().empty()) return false;
    std::vector<char*> arguments;
    for (auto& arg : command_) arguments.push_back(arg.data());
    arguments.push_back(nullptr);

    int input[2]{-1, -1};
    int ack[2]{-1, -1};
    if (makePipe(input) && makePipe(ack)) {
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) == 0) {
            if (posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO) == 0 &&
                posix_spawn_file_actions_adddup2(&actions, ack[1], STDOUT_FILENO) == 0) {
                pid_t child{};
                if (posix_spawnp(&child, arguments[0], &actions, nullptr, arguments.data(), environ) == 0) {
                    pid_ = child;
                    input_ = std::exchange(input[1], -1);
                    ack_ = std::exchange(ack[0], -1);
                }
            }
            posix_spawn_file_actions_destroy(&actions);
        }
    }
    for (auto& fd : input) closeFd(fd);
    for (auto& fd : ack) closeFd(fd);
    if (pid_ < 0) return false;
    if (fcntl(input_, F_SETFL, O_NONBLOCK) == 0 && fcntl(ack_, F_SETFL, O_NONBLOCK) == 0) return true;
    recover();
    return false;
}

bool PrivacyWatchdogClient::arm(const nlohmann::json& snapshot) {
    auto line = nlohmann::json{{"op", "arm"}, {"snapshot", snapshot}}.dump();
    if (line.size() >= snapshotLimit || (pid_ < 0 && !start())) return false;
    line += '\n';
    if (command(line)) return true;
    // Close the command pipe without disarming so the last acknowledged snapshot is restored.
    recover();
    return false;
}

bool PrivacyWatchdogClient::muteAudio() {
    return pid_ >= 0 && command("{\"op\":\"mute_audio\"}\n");
}

bool PrivacyWatchdogClient::command(std::string_view line) {
    const auto deadline = Clock::now() + 4s;
    if (writeAll(input_, line, deadline)) {
        std::string reply;
        while (Clock::now() < deadline && reply.size() < 3) {
            pollfd ready{ack_, POLLIN, 0};
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
            if (poll(&ready, 1, static_cast<int>(remaining.count())) <= 0) break;
            char bytes[3];
            const auto count = read(ack_, bytes, 3 - reply.size());
            if (count <= 0) break;
            reply.append(bytes, static_cast<std::size_t>(count));
        }
        if (reply == "OK\n") return true;
    }
    return false;
}

void PrivacyWatchdogClient::finish() noexcept {
    closeFd(input_);
    closeFd(ack_);
    if (pid_ >= 0) {
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
    }
}
void PrivacyWatchdogClient::disarm() noexcept {
    if (pid_ >= 0) writeAll(input_, "{\"op\":\"disarm\"}\n", Clock::now() + 2s);
    finish();
}
void PrivacyWatchdogClient::recover() noexcept { finish(); }
} // namespace lanremote
