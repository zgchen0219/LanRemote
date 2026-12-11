#include "core/privacy_watchdog.hpp"
#include "core/session_host.hpp"
#include "core/session_viewer.hpp"
#include "net/quic_transport.hpp"
#include "net/saved_devices.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_config.hpp"
#include "net/wan_udp_mux.hpp"

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

extern char** environ;

namespace lanremote {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;

struct Temp {
    const std::filesystem::path path = std::filesystem::temp_directory_path() / ("lr-privacy-" + generateRandomHex(8));
    Temp() { std::filesystem::create_directories(path); }
    ~Temp() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class Capture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{17, "Test display", 640, 480, 1.0f, true}}; }
    void start(std::uint32_t, unsigned, FrameCallback) override {}
    void stop() override {}
};

class Curtain final : public IPrivacyCurtain {
public:
    PrivacyCapabilities capabilities() const override { return {true, false, "test-curtain", true, true, {}}; }
    PrivacyApplyResult enable(const PrivacyEnableOptions& options, EscapeCallback escape) override {
        std::lock_guard lock(mutex_);
        options_ = options;
        escape_ = std::move(escape);
        ++enables;
        active = true;
        return {true, true, options.lock_local_input, options.mute_audio, "test-curtain", "user_toggle", {}};
    }
    void disable() noexcept override {
        std::lock_guard lock(mutex_);
        escape_ = {};
        ++disables;
        active = false;
        disabled_.notify_all();
    }
    bool isActive() const noexcept override { return active; }
    PrivacyEnableOptions options() const { std::lock_guard lock(mutex_); return options_; }
    void escape() {
        EscapeCallback callback;
        {
            std::lock_guard lock(mutex_);
            callback = escape_;
        }
        if (callback) callback("test_hotkey");
    }
    bool waitUntilOff(unsigned after) {
        std::unique_lock lock(mutex_);
        return disabled_.wait_for(lock, 3s, [this, after] { return disables > after && !active; });
    }

    std::atomic_uint enables{};
    std::atomic_uint disables{};
    std::atomic_bool active{};

private:
    mutable std::mutex mutex_;
    std::condition_variable disabled_;
    EscapeCallback escape_;
    PrivacyEnableOptions options_;
};

struct Events {
    ViewerCallbacks callbacks() {
        ViewerCallbacks out;
        out.onVerifyPeerFingerprint = [](const auto&, const auto&) { return true; };
        out.onConnected = [this](auto) {
            std::lock_guard lock(mutex);
            ++connections;
            changed.notify_all();
        };
        out.onPrivacyStateChanged = [this](auto next) {
            std::lock_guard lock(mutex);
            state = std::move(next);
            ++states;
            changed.notify_all();
        };
        return out;
    }

    bool connected(int count = 1) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 5s, [&] { return connections >= count; });
    }
    bool observe(bool active, std::string_view reason, int minimum = 1) {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, 3s, [&] { return states >= minimum && state.active == active && state.reason == reason; });
    }
    bool staysAt(int count) {
        std::unique_lock lock(mutex);
        return !changed.wait_for(lock, 300ms, [&] { return states != count; });
    }

    std::mutex mutex;
    std::condition_variable changed;
    int connections{};
    int states{};
    PrivacyModeState state;
};

class PrivacyMode : public testing::Test {
protected:
    Temp temporary;
    TlsContext hostId{temporary.path / "host"};
    TlsContext viewerId{temporary.path / "viewer"};
    TrustStore hostTrust{temporary.path / "host"};
    TrustStore viewerTrust{temporary.path / "viewer"};
    Capture capture;
    NullInputInjector input;
    Curtain curtain;
    Events events;
    SessionHost host{capture, input, hostId, hostTrust};
    SessionViewer viewer{viewerId, viewerTrust, events.callbacks()};

    void start(bool trusted) {
        if (trusted) {
            hostTrust.remember(viewerId.getCertFingerprintSha256(), "Viewer fixture");
            viewerTrust.remember(hostId.getCertFingerprintSha256(), "Host fixture");
        }
        host.setPrivacyCurtain(&curtain);
        host.start("246810", "127.0.0.1", 0);
    }

    void connectLan(bool remember = true) {
        ViewerOptions opts;
        opts.host = "127.0.0.1";
        opts.port = host.port();
        opts.pin = "246810";
        opts.remember_peer = remember;
        viewer.connect(std::move(opts));
    }
};

TEST_F(PrivacyMode, ProtocolRoundTripAndLegacyHandshakeCompatibility) {
    Json result = {{"ok", true}};
    EXPECT_EQ(readPrivacyCapabilities(result), PrivacyCapabilities{});
    const PrivacyCapabilities caps{true, true, "macos-sck-curtain", true, false, "test"};
    writePrivacyCapabilities(result, caps);
    EXPECT_EQ(readPrivacyCapabilities(result), caps);
    const PrivacyModeRequest request{true, false, true, false};
    EXPECT_EQ(decodePrivacyRequest(encodePrivacyRequest(request)), request);
    EXPECT_EQ(decodePrivacyRequest(Json::object()), PrivacyModeRequest{});
    EXPECT_FALSE(decodePrivacyRequest({{"enabled", 1}}));
    const PrivacyModeState state{true, false, true, "test", "user_toggle", "message"};
    EXPECT_EQ(decodePrivacyState(encodePrivacyState(state)), state);
    EXPECT_FALSE(decodePrivacyState({{"reason", std::string(65, 'a')}}));
    EXPECT_THROW(makePacket(MsgType::PrivacyModeRequest, 0, std::vector<std::uint8_t>(privacyPayloadLimit + 1)),
                 std::invalid_argument);
}

TEST_F(PrivacyMode, UntrustedPinPeerRejectedEvenWithRememberPeer) {
    start(false);
    connectLan();
    ASSERT_TRUE(events.connected());
    EXPECT_TRUE(hostTrust.contains(viewerId.getCertFingerprintSha256()));
    EXPECT_FALSE(viewer.peerPrivacyCapabilities().allowed);
    EXPECT_EQ(viewer.peerPrivacyCapabilities().detail, "trust_required");
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(false, "policy_denied"));
    EXPECT_EQ(curtain.enables, 0U);
}

TEST_F(PrivacyMode, TrustedPeerToggleEnableDisableAndAutoMuteFlag) {
    start(true);
    connectLan();
    ASSERT_TRUE(events.connected());
    ASSERT_TRUE(viewer.peerPrivacyCapabilities().allowed);
    ASSERT_TRUE(viewer.setPrivacyMode({true, false, true, false}));
    ASSERT_TRUE(events.observe(true, "user_toggle"));
    EXPECT_TRUE(host.isPrivacyModeActive());
    const auto options = curtain.options();
    EXPECT_FALSE(options.lock_local_input);
    EXPECT_TRUE(options.mute_audio);
    EXPECT_FALSE(options.all_displays);
    EXPECT_EQ(options.active_display_id, 17U);
    EXPECT_EQ(viewer.privacyState(), (PrivacyModeState{true, false, true, "test-curtain", "user_toggle", {}}));
    ASSERT_TRUE(viewer.setPrivacyMode({false}));
    EXPECT_TRUE(events.observe(false, "user_toggle", 2));
    EXPECT_FALSE(host.isPrivacyModeActive());
}

TEST_F(PrivacyMode, HostRuntimePolicyDisableImmediatelyRestoresScreen) {
    start(true);
    connectLan();
    ASSERT_TRUE(events.connected());
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(true, "user_toggle"));
    host.setPrivacyModeAllowed(false);
    EXPECT_FALSE(curtain.isActive());
    ASSERT_TRUE(events.observe(false, "policy_denied", 2));
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    EXPECT_TRUE(events.observe(false, "policy_denied", 3));
    EXPECT_EQ(curtain.enables, 1U);
}

TEST_F(PrivacyMode, LocalEscapeTriggersRestoreAndEnforcesCooldown) {
    start(true);
    connectLan();
    ASSERT_TRUE(events.connected());
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(true, "user_toggle"));
    curtain.escape();
    EXPECT_FALSE(curtain.isActive());
    ASSERT_TRUE(events.observe(false, "local_escape", 2));
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(false, "local_escape_cooldown", 3));
    EXPECT_EQ(curtain.enables, 1U);
    std::this_thread::sleep_for(10s);
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    EXPECT_TRUE(events.observe(true, "user_toggle", 4));
}

TEST_F(PrivacyMode, DisconnectAndHostStopAlwaysDisableCurtain) {
    start(true);
    connectLan();
    ASSERT_TRUE(events.connected());
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(true, "user_toggle"));
    auto count = curtain.disables.load();
    viewer.disconnect();
    ASSERT_TRUE(curtain.waitUntilOff(count));
    connectLan();
    ASSERT_TRUE(events.connected(2));
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(true, "user_toggle", 2));
    count = curtain.disables.load();
    host.stop();
    EXPECT_GT(curtain.disables, count);
    EXPECT_FALSE(curtain.isActive());
}

TEST_F(PrivacyMode, WanConfigAndSavedDevicesPrivacyFieldsRoundTrip) {
    WanConfigStore config(temporary.path);
    config.save({});
    auto wan = config.load();
    EXPECT_TRUE(wan.privacy_mode_enabled);
    wan.privacy_mode_enabled = false;
    config.save(wan);
    EXPECT_FALSE(config.load().privacy_mode_enabled);

    SavedDeviceStore store(temporary.path);
    SavedDevice device;
    device.fingerprint = viewerId.getCertFingerprintSha256();
    device.auto_privacy_mode = true;
    device.privacy_lock_input = false;
    device.privacy_mute_audio = false;
    std::vector<SavedDevice> devices;
    ASSERT_FALSE(SavedDeviceStore::upsertManual(devices, device).empty());
    store.save(devices);
    auto loaded = store.load();
    ASSERT_EQ(loaded.size(), 1U);
    ConnectedPeerRecord peer;
    peer.fingerprint = device.fingerprint;
    ASSERT_FALSE(SavedDeviceStore::upsertConnected(loaded, peer).empty());
    device = {};
    device.fingerprint = peer.fingerprint;
    ASSERT_FALSE(SavedDeviceStore::upsertManual(loaded, device).empty());
    ASSERT_EQ(loaded.size(), 1U);
    EXPECT_TRUE(loaded.front().auto_privacy_mode);
    EXPECT_FALSE(loaded.front().privacy_lock_input);
    EXPECT_FALSE(loaded.front().privacy_mute_audio);
}

class QuicLoop {
public:
    QuicLoop(const TlsContext& identity, QuicEndpoint::Listener callbacks = {})
        : endpoint(io, mux, identity, std::move(callbacks)), thread([this] { io.run(); }) {}
    ~QuicLoop() { io.stop(); }

    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work{asio::make_work_guard(io)};
    WanUdpMux mux{io};
    QuicEndpoint endpoint;
    std::jthread thread;
};

TEST_F(PrivacyMode, ReconnectReappliesPrivacyOnlyWhenNotLocallyEscaped) {
    start(true);
    QuicLoop server(hostId, {
        [this](PreboundChannels channels) { host.acceptPreboundSession(std::move(channels)); },
        [](const auto&) { return std::optional<std::string>{""}; }
    });
    QuicLoop clients[] = {QuicLoop(viewerId), QuicLoop(viewerId), QuicLoop(viewerId)};
    const auto dial = [&](QuicLoop& client) {
        auto promise = std::make_shared<std::promise<PreboundChannels>>();
        auto result = promise->get_future();
        client.endpoint.connect({asio::ip::address_v4::loopback(), server.mux.localPortV4()},
            hostId.getCertFingerprintSha256(),
            [promise](PreboundChannels channels, std::string) { promise->set_value(std::move(channels)); });
        return result.wait_for(3s) == std::future_status::ready ? result.get() : PreboundChannels{};
    };

    struct StopViewer {
        SessionViewer& viewer;
        ~StopViewer() { viewer.disconnect(); }
    } stop{viewer};
    auto first = dial(clients[0]);
    ASSERT_TRUE(first.control);
    PreboundChannels second;
    std::atomic_uint attempts{};
    ViewerOptions options;
    options.expected_fingerprint = hostId.getCertFingerprintSha256();
    options.reconnect_window = 6s;
    options.reconnect_backoffs = {150ms};
    options.reconnect_connector = [&](std::stop_token) {
        const auto index = ++attempts;
        if (index > 2) return PreboundChannels{};
        auto channels = dial(clients[index]);
        if (index == 1) second = channels;
        return channels;
    };
    viewer.connect(std::move(options), first);
    ASSERT_TRUE(events.connected());
    ASSERT_TRUE(viewer.setPrivacyMode({true}));
    ASSERT_TRUE(events.observe(true, "user_toggle"));
    first.cancel();
    ASSERT_TRUE(events.connected(2));
    ASSERT_TRUE(events.observe(true, "user_toggle", 2));
    EXPECT_EQ(curtain.enables, 2U);

    curtain.escape();
    ASSERT_TRUE(events.observe(false, "local_escape", 3));
    ASSERT_TRUE(second.control);
    second.cancel();
    ASSERT_TRUE(events.connected(3));
    EXPECT_TRUE(events.staysAt(3));
    EXPECT_EQ(curtain.enables, 2U);
    EXPECT_FALSE(viewer.privacyState().active);
}

struct FixtureProcess {
    pid_t pid{-1};
    int output{-1};

    FixtureProcess(const char* option, const std::filesystem::path& marker) {
        int fds[2];
        if (pipe(fds) != 0) return;
        char* args[]{const_cast<char*>(LANREMOTE_TEST_WATCHDOG), const_cast<char*>(option),
                     const_cast<char*>(marker.c_str()), nullptr};
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) == 0) {
            if (posix_spawn_file_actions_addclose(&actions, fds[0]) == 0 &&
                posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO) == 0 &&
                posix_spawn_file_actions_addclose(&actions, fds[1]) == 0) {
                pid_t child{};
                if (posix_spawn(&child, args[0], &actions, nullptr, args, environ) == 0) pid = child;
            }
            posix_spawn_file_actions_destroy(&actions);
        }
        close(fds[1]);
        output = fds[0];
    }
    int wait() {
        int status{};
        if (waitpid(std::exchange(pid, -1), &status, 0) < 0) return -1;
        return status;
    }
    ~FixtureProcess() {
        if (pid >= 0) {
            kill(pid, SIGKILL);
            wait();
        }
        if (output >= 0) close(output);
    }
};

TEST(PrivacyWatchdog, DisarmExitsCleanlyWithoutRestore) {
    const Temp dir;
    const auto marker = dir.path / "restored";
    FixtureProcess child("--disarm", marker);
    ASSERT_GT(child.pid, 0);
    EXPECT_EQ(child.wait(), 0);
    EXPECT_FALSE(std::filesystem::exists(marker));
}

TEST(PrivacyWatchdog, RestoresImmediatelyOnParentSigkill) {
    const Temp dir;
    const auto marker = dir.path / "restored";
    FixtureProcess child("--parent", marker);
    ASSERT_GT(child.pid, 0);
    pollfd ready{child.output, POLLIN, 0};
    ASSERT_EQ(poll(&ready, 1, 3000), 1);
    char ack[3]{};
    ASSERT_EQ(read(child.output, ack, sizeof(ack)), 3);
    ASSERT_EQ(std::string_view(ack, sizeof(ack)), "OK\n");
    const auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(kill(child.pid, SIGKILL), 0);
    auto status = child.wait();
    ASSERT_TRUE(WIFSIGNALED(status));
    const auto deadline = start + 500ms;
    bool restored = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream file(marker);
        if (file && Json::parse(file, nullptr, false) == Json::array({7, 9, true})) {
            restored = true;
            break;
        }
        std::this_thread::sleep_for(2ms);
    }
    EXPECT_TRUE(restored);
}

TEST(PrivacyWatchdog, OriginalMuteStateIsPreserved) {
    EXPECT_TRUE(privacyMuteTarget(false, true));
    EXPECT_FALSE(privacyMuteTarget(false, false));
    EXPECT_TRUE(privacyMuteTarget(true, true));
    EXPECT_TRUE(privacyMuteTarget(true, false));
}

TEST(PrivacyWatchdog, HandlesLargeMultiMegabyteGammaSnapshot) {
    int inPipe[2]{-1, -1};
    int ackPipe[2]{-1, -1};
    ASSERT_EQ(pipe(inPipe), 0);
    ASSERT_EQ(pipe(ackPipe), 0);
    std::string receivedPayload;
    std::thread loop([&] {
        runPrivacyWatchdogLoop(inPipe[0], ackPipe[1], [&](const Json& snapshot) {
            receivedPayload = snapshot.value("b64", std::string{});
            return true;
        });
        close(inPipe[0]);
        close(ackPipe[1]);
    });
    const std::string payload(2U * 1024 * 1024 + 12345, 'A');
    const std::string armLine = Json{{"op", "arm"}, {"snapshot", {{"count", 262145}, {"b64", payload}}}}.dump() + '\n';
    std::size_t written = 0;
    while (written < armLine.size()) {
        const auto n = write(inPipe[1], armLine.data() + written, armLine.size() - written);
        ASSERT_GT(n, 0);
        written += static_cast<std::size_t>(n);
    }
    char ack[3]{};
    ASSERT_EQ(read(ackPipe[0], ack, sizeof(ack)), 3);
    EXPECT_EQ(std::string_view(ack, sizeof(ack)), "OK\n");
    // Simulate parent crash by closing the command pipe without disarming.
    close(inPipe[1]);
    close(ackPipe[0]);
    loop.join();
    EXPECT_EQ(receivedPayload.size(), payload.size());
}

} // namespace
} // namespace lanremote
