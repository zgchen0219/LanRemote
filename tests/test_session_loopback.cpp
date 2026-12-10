#include "codec/decoder.hpp"
#include "core/cursor_shape.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "core/session_viewer.hpp"
#include "net/tls_context.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <nlohmann/json.hpp>
#include <thread>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
constexpr std::uint32_t screenId = 17;
constexpr int width = 640;
constexpr int height = 360;

class TempDirectory {
public:
    TempDirectory() : path(std::filesystem::temp_directory_path() / ("lanremote-session-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }

    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    const std::filesystem::path path;
};

class MockCapture final : public IScreenCapturer {
public:
    ~MockCapture() override { stop(); }
    std::vector<DisplayInfo> displays() const override {
        return {{screenId, "Loopback primary", width, height, 1, true},
                {screenId + 1, "Loopback secondary", width, height, 1, false}};
    }

    bool supportsCursorOffload() const override { return offload.load(); }
    void setCursorCallback(CursorCallback callback) override {
        if (callback) {
            callback(testCursorShape());
            callback(testCursorShape());
            CursorShape hidden;
            hidden.visible = false;
            callback(std::move(hidden));
        }
    }
    static CursorShape testCursorShape() {
        return {true, 0, 2, 1, 1, 0, 1.5f, {255, 0, 0, 255, 0, 128, 255, 127}};
    }

    void start(std::uint32_t display, unsigned fps, FrameCallback callback) override {
        ++starts;
        worker = std::jthread([display, fps, callback = std::move(callback)](std::stop_token stop) {
            const auto interval = std::chrono::microseconds(1000000 / fps);
            std::int64_t pts{};
            while (!stop.stop_requested()) {
                RawVideoFrame frame{pts, width, height, PixelFormat::BGRA,
                    std::vector<std::uint8_t>(width * height * 4)};
                for (int i = 0; i < width * height; ++i) {
                    frame.data[4 * i] = 32 + display;
                    frame.data[4 * i + 1] = (i / 80) % 2 == 0 ? 224 : 32;
                    frame.data[4 * i + 2] = static_cast<std::uint8_t>(i / height);
                    frame.data[4 * i + 3] = 255;
                }
                callback(std::move(frame));
                pts += interval.count();
                std::this_thread::sleep_for(interval);
            }
        });
    }

    void stop() override {
        if (worker.joinable()) {
            ++stops;
            worker.request_stop();
            worker.join();
        }
    }

    void endSession() noexcept override { ++endedSessions; }

    std::atomic<unsigned> starts{};
    std::atomic<unsigned> stops{};
    std::atomic<unsigned> endedSessions{};
    std::atomic<bool> offload{};

private:
    std::jthread worker;
};

class ManualCapture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override {
        return {{screenId, "Manual capture", width, height, 1, true}};
    }
    void start(std::uint32_t, unsigned, FrameCallback callback) override {
        std::lock_guard lock(mutex);
        deliver = std::move(callback);
        ready.notify_all();
    }
    void stop() override {
        std::lock_guard lock(mutex);
        deliver = {};
    }
    bool push(std::int64_t pts, std::uint8_t color) {
        return push({pts, width, height, PixelFormat::BGRA, std::vector<std::uint8_t>(width * height * 4, color)});
    }
    bool push(RawVideoFrame frame) {
        std::unique_lock lock(mutex);
        if (!ready.wait_for(lock, 5s, [&] { return static_cast<bool>(deliver); })) {
            return false;
        }
        deliver(std::move(frame));
        return true;
    }

private:
    std::mutex mutex;
    std::condition_variable ready;
    FrameCallback deliver;
};

class MockInput final : public IInputInjector {
public:
    std::string_view backendName() const override { return "test-input"; }

    void injectMouse(const MouseEvent& event) override {
        std::this_thread::sleep_for(mouseDelay);
        {
            std::lock_guard lock(mutex);
            mouse.push_back(event);
        }
        ready.notify_all();
    }

    void injectKey(const KeyEvent& event) override {
        {
            std::lock_guard lock(mutex);
            keys.push_back(event);
        }
        ready.notify_all();
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::vector<MouseEvent> mouse;
    std::chrono::milliseconds mouseDelay{};
    std::vector<KeyEvent> keys;
};

struct Observations {
    ViewerCallbacks callbacks() {
        ViewerCallbacks events;
        events.onVerifyPeerFingerprint = [this](const std::string& fingerprint, const std::string&) {
            std::lock_guard lock(mutex);
            ++confirmations;
            observedFingerprint = fingerprint;
            return true;
        };
        events.onConnected = [this](std::vector<DisplayInfo> received) {
            {
                std::lock_guard lock(mutex);
                displays = std::move(received);
            }
            ready.notify_all();
        };
        events.onFrame = [this](RawVideoFrame frame) {
            std::lock_guard lock(mutex);
            if (frames.size() < 3) {
                frames.push_back(std::move(frame));
            }
            ready.notify_all();
        };
        events.onStats = [this](ViewerStats received) {
            {
                std::lock_guard lock(mutex);
                stats = std::move(received);
            }
            ready.notify_all();
        };
        events.onDisconnected = [this](std::string reason) {
            {
                std::lock_guard lock(mutex);
                failure = std::move(reason);
            }
            ready.notify_all();
        };
        return events;
    }

    bool awaitFrames() {
        std::unique_lock lock(mutex);
        ready.wait_for(lock, 8s, [&] { return frames.size() == 3 || !failure.empty(); });
        return frames.size() == 3;
    }

    bool awaitFailure() {
        std::unique_lock lock(mutex);
        return ready.wait_for(lock, 6s, [&] { return !failure.empty(); });
    }

    std::mutex mutex;
    std::condition_variable ready;
    std::vector<DisplayInfo> displays;
    std::vector<RawVideoFrame> frames;
    std::optional<ViewerStats> stats;
    std::string failure;
    std::string observedFingerprint;
    unsigned confirmations{};
};

class SessionLoopback : public ::testing::Test {
protected:
    void SetUp() override { host.start("318529", "127.0.0.1", 0); }

    ViewerOptions options(std::string pin, bool remember = false) const {
        ViewerOptions value;
        value.host = "127.0.0.1";
        value.port = host.port();
        value.pin = std::move(pin);
        value.device_name = "Test Viewer";
        value.peer_name = "Test Host";
        value.remember_peer = remember;
        return value;
    }

    TempDirectory temp;
    TlsContext hostIdentity{temp.path / "host"};
    TlsContext viewerIdentity{temp.path / "viewer"};
    TrustStore hostTrust{temp.path / "host"};
    TrustStore viewerTrust{temp.path / "viewer"};
    MockCapture capture;
    MockInput input;
    SessionHost host{capture, input, hostIdentity, hostTrust};
};

TEST_F(SessionLoopback, ReportsSessionStartAndStop) {
    struct State {
        std::mutex mutex;
        std::condition_variable ready;
        std::vector<bool> transitions;
    };
    auto state = std::make_shared<State>();
    host.setSessionStateCallback([state](bool active) {
        std::lock_guard lock(state->mutex);
        state->transitions.push_back(active);
        state->ready.notify_all();
    });
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    viewer.connect(options("318529"));
    ASSERT_TRUE(result.awaitFrames());
    viewer.disconnect();
    host.stop();
    std::unique_lock lock(state->mutex);
    ASSERT_TRUE(state->ready.wait_for(lock, 2s, [&] { return state->transitions.size() >= 2; }));
    EXPECT_EQ(state->transitions, (std::vector<bool>{true, false}));
}

TEST_F(SessionLoopback, DeliversCursorShapeAndOffloadCapability) {
    capture.offload = true;
    Observations result;
    auto callbacks = result.callbacks();
    std::optional<std::pair<bool, bool>> mode;
    std::vector<CursorShape> shapes;
    callbacks.onCursorOffload = [&](bool offloaded, bool embedded) {
        std::lock_guard lock(result.mutex);
        mode.emplace(offloaded, embedded);
        result.ready.notify_all();
    };
    callbacks.onCursorShape = [&](CursorShape shape) {
        std::lock_guard lock(result.mutex);
        shapes.push_back(std::move(shape));
        result.ready.notify_all();
    };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    viewer.connect(options("318529"));
    std::unique_lock lock(result.mutex);
    ASSERT_TRUE(result.ready.wait_for(lock, 6s, [&] { return !shapes.empty() && !shapes.back().visible; }));
    ASSERT_TRUE(mode);
    EXPECT_TRUE(mode->first);
    EXPECT_FALSE(mode->second);
    ASSERT_EQ(shapes.size(), 2U);
    const auto expected = MockCapture::testCursorShape();
    EXPECT_EQ(shapes.front().shape_id, cursorShapeId(expected));
    EXPECT_EQ(shapes.front().rgba, expected.rgba);
    EXPECT_EQ(shapes.front().hotspot_x, expected.hotspot_x);
    EXPECT_EQ(shapes.front().scale_factor, expected.scale_factor);
    EXPECT_TRUE(shapes.back().rgba.empty());
}

TEST_F(SessionLoopback, DisconnectAndReconnectPreserveCaptureAuthorization) {
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        Observations result;
        SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
        viewer.connect(options("318529"));
        ASSERT_TRUE(result.awaitFrames()) << result.failure;
        EXPECT_EQ(capture.stops, attempt);
        viewer.disconnect();
        EXPECT_EQ(capture.endedSessions, 0U);
    }
    host.stop();
    EXPECT_EQ(capture.stops, 2U);
    EXPECT_EQ(capture.endedSessions, 1U);
}

TEST_F(SessionLoopback, MouseActivityDoesNotResendTheRetainedFrame) {
    ManualCapture manual;
    SessionHost manualHost(manual, input, hostIdentity, hostTrust, HostIdleConfig{8s, 0ms});
    manualHost.start("318529", "127.0.0.1", 0);
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    auto config = options("318529");
    config.port = manualHost.port();
    viewer.connect(config);
    ASSERT_TRUE(manual.push(1000, 40));
    {
        std::unique_lock lock(result.mutex);
        ASSERT_TRUE(result.ready.wait_for(lock, 3s, [&] { return !result.frames.empty(); }));
    }
    for (unsigned i = 0; i < 10; ++i) {
        viewer.sendMouseEvent({screenId, MouseEventKind::Move, i / 10.0f, 0.5f, MouseButton::None, 0, 0, false});
        std::this_thread::sleep_for(25ms);
    }
    {
        std::unique_lock lock(input.mutex);
        ASSERT_TRUE(input.ready.wait_for(lock, 2s, [&] { return input.mouse.size() == 10; }));
    }
    {
        std::unique_lock lock(result.mutex);
        EXPECT_FALSE(result.ready.wait_for(lock, 250ms, [&] { return result.frames.size() > 1; }));
    }
    ASSERT_TRUE(manual.push(2000, 180));
    {
        std::unique_lock lock(result.mutex);
        ASSERT_TRUE(result.ready.wait_for(lock, 2s, [&] { return result.frames.size() >= 2; }));
        ASSERT_EQ(result.frames.size(), 2U);
        EXPECT_EQ(result.frames[1].pts_us, 2000);
    }
}

TEST_F(SessionLoopback, ReportsHostInputAndViewerDecoderBackends) {
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    viewer.connect(options("318529"));
    std::unique_lock lock(result.mutex);
    ASSERT_TRUE(result.ready.wait_for(lock, 5s, [&] {
        return result.stats && !result.stats->decoder_backend.empty();
    }));
    EXPECT_EQ(result.stats->input_backend, "test-input");
    EXPECT_TRUE(result.stats->decoder_backend.starts_with("h264_"));
}

TEST_F(SessionLoopback, SlowInputCoalescesMovesWithoutReorderingButtonBoundaries) {
    input.mouseDelay = 30ms;
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    viewer.connect(options("318529"));
    ASSERT_TRUE(result.awaitFrames()) << result.failure;
    const auto move = [](int n) {
        return MouseEvent{screenId, MouseEventKind::Move, n / 30.f, .5f, MouseButton::None, 0, 0, false};
    };
    auto down = move(20);
    down.event_kind = MouseEventKind::ButtonDown;
    down.button = MouseButton::Left;
    auto up = move(30);
    up.event_kind = MouseEventKind::ButtonUp;
    up.button = MouseButton::Left;
    for (int n = 1; n <= 30; ++n) {
        viewer.sendMouseEvent(move(n));
        if (n == 20) viewer.sendMouseEvent(down);
        std::this_thread::sleep_for(2ms);
    }
    viewer.sendMouseEvent(up);
    std::unique_lock lock(input.mutex);
    ASSERT_TRUE(input.ready.wait_for(lock, 3s, [&] { return !input.mouse.empty() && input.mouse.back() == up; }));
    ASSERT_LT(input.mouse.size(), 16U);
    const auto button = std::ranges::find(input.mouse, down);
    ASSERT_NE(button, input.mouse.end());
    ASSERT_NE(button, input.mouse.begin());
    EXPECT_EQ(*std::prev(button), move(20));
    EXPECT_EQ(input.mouse[input.mouse.size()-2], move(30));
    EXPECT_EQ(std::ranges::count(input.mouse, down), 1);
    EXPECT_EQ(std::ranges::count(input.mouse, up), 1);
}

TEST_F(SessionLoopback, SlowMediaKeepsLatestUnencodedFrameAndOnePredictionChain) {
    ManualCapture manual;
    SessionHost manualHost(manual, input, hostIdentity, hostTrust, HostIdleConfig{10s, 0ms});
    manualHost.start("318529", "127.0.0.1", 0);
    TlsClient client(viewerIdentity);
    const auto fingerprint = hostIdentity.getCertFingerprintSha256();
    const auto clientFingerprint = viewerIdentity.getCertFingerprintSha256();
    auto control = client.connect("127.0.0.1", manualHost.port(), fingerprint);
    control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, {{"channel", "control"}}));
    const auto challenge = session::expect(*control, MsgType::AuthChallenge);
    control->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"hmac_hex", computeAuthHmac("318529", challenge.at("nonce_hex").get<std::string>(), fingerprint,
                                      clientFingerprint)},
         {"client_fingerprint", clientFingerprint}}));
    const auto auth = session::expect(*control, MsgType::AuthResult);
    ASSERT_TRUE(auth.at("ok").get<bool>());
    control->sendPacket(makeJsonPacket(MsgType::SelectDisplay, 0,
        {{"display_id", screenId}, {"bitrate_kbps", 100000}, {"max_fps", 60}}));
    const auto ping = encodeHeartbeat(1234);
    control->sendPacket(makePacket(MsgType::Ping, 0, {ping.begin(), ping.end()}));
    const auto pong = control->recvPacket(1s);
    ASSERT_TRUE(pong);
    ASSERT_EQ(pong->header.type, MsgType::Pong);
    auto media = client.connect("127.0.0.1", manualHost.port(), fingerprint);
    media->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "media"}, {"session_id", auth.at("session_id")}}));

    std::uint32_t random = 17;
    for (int index = 1; index <= 50; ++index) {
        RawVideoFrame frame{index * 16000, width, height, PixelFormat::BGRA,
                            std::vector<std::uint8_t>(width * height * 4)};
        for (auto& byte : frame.data) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            byte = static_cast<std::uint8_t>(random);
        }
        ASSERT_TRUE(manual.push(std::move(frame)));
    }
    constexpr std::int64_t finalPts = 1'000'000;
    ASSERT_TRUE(manual.push(finalPts, 215));

    Decoder decoder(std::nullopt);
    bool receivedFinal{};
    unsigned keyframes{};
    std::uint32_t sequence{};
    while (!receivedFinal && sequence <= 51) {
        const auto packet = media->recvPacket(2s);
        ASSERT_TRUE(packet);
        EXPECT_EQ(packet->header.seq_or_ts, sequence++);
        const auto video = decodeVideoFrame(packet->payload);
        keyframes += video.is_keyframe;
        for (auto& frame : decoder.decode(video)) {
            if (frame.pts_us == finalPts) {
                ASSERT_FALSE(frame.data.empty());
                EXPECT_GT(frame.data.front(), 160);
                receivedFinal = true;
            }
        }
    }
    EXPECT_TRUE(receivedFinal);
    EXPECT_EQ(keyframes, 1U);
    EXPECT_LT(sequence, 51U);
}

TEST_F(SessionLoopback, WrongPinRejectsBeforeMedia) {
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    viewer.connect(options("381529", true));
    ASSERT_TRUE(result.awaitFailure());
    viewer.disconnect();
    EXPECT_EQ(result.failure, "Incorrect PIN");
    EXPECT_TRUE(result.displays.empty());
    EXPECT_TRUE(result.frames.empty());
    EXPECT_EQ(capture.starts, 0U);
    EXPECT_FALSE(hostTrust.contains(viewerIdentity.getCertFingerprintSha256()));
    EXPECT_FALSE(viewerTrust.contains(hostIdentity.getCertFingerprintSha256()));
}

TEST_F(SessionLoopback, StreamsVideoAndInputAndStopsWithinTwoSeconds) {
    Observations result;
    SessionViewer viewer(viewerIdentity, viewerTrust, result.callbacks());
    viewer.connect(options("318529"));
    ASSERT_TRUE(result.awaitFrames()) << result.failure;
    {
        std::lock_guard lock(result.mutex);
        ASSERT_EQ(result.displays.size(), 2U);
        EXPECT_EQ(result.displays.front().id, screenId);
        for (const auto& frame : result.frames) {
            EXPECT_EQ(frame.width, width);
            EXPECT_EQ(frame.height, height);
            EXPECT_TRUE(frame.format == PixelFormat::NV12 || frame.format == PixelFormat::YUV420P);
            ASSERT_GE(frame.data.size(), static_cast<std::size_t>(width * height));
            const auto extrema = std::minmax_element(frame.data.begin(), frame.data.begin() + width * height);
            EXPECT_GT(*extrema.second - *extrema.first, 40);
        }
    }

    const std::vector<MouseEvent> mouse{
        {screenId, MouseEventKind::Move, 0.33f, 0.72f, MouseButton::None, 0, 0, false},
        {screenId, MouseEventKind::ButtonDown, 0.33f, 0.72f, MouseButton::Left, 0, 0, false},
        {screenId, MouseEventKind::ButtonUp, 0.33f, 0.72f, MouseButton::Left, 0, 0, false},
        {screenId, MouseEventKind::Scroll, 0.33f, 0.72f, MouseButton::None, 0.25f, -9.5f, true}
    };
    const std::vector<KeyEvent> keys{{0x06, true, 0x02}, {0x06, false, 0x02}};
    for (const auto& event : mouse) {
        viewer.sendMouseEvent(event);
    }
    for (const auto& event : keys) {
        viewer.sendKeyEvent(event);
    }
    viewer.requestIdr();
    {
        std::unique_lock lock(input.mutex);
        ASSERT_TRUE(input.ready.wait_for(lock, 3s, [&] {
            return input.mouse.size() == mouse.size() && input.keys.size() == keys.size();
        }));
        EXPECT_EQ(input.mouse, mouse);
        EXPECT_EQ(input.keys, keys);
    }
    viewer.selectDisplay(screenId + 1, 8000, 30);
    {
        std::unique_lock lock(result.mutex);
        ASSERT_TRUE(result.ready.wait_for(lock, 4s, [&] {
            return result.stats && result.stats->rtt_ms > 0 && result.stats->fps > 0 &&
                result.stats->bitrate_kbps > 0 && !result.stats->backend.empty();
        }));
    }
    EXPECT_GE(capture.starts, 2U);
    const auto start = std::chrono::steady_clock::now();
    viewer.disconnect();
    host.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
    EXPECT_EQ(host.port(), 0);
}

TEST_F(SessionLoopback, ToFuPersistsBothFingerprintsAndAllowsPasswordlessReconnect) {
    const auto hostFingerprint = hostIdentity.getCertFingerprintSha256();
    const auto viewerFingerprint = viewerIdentity.getCertFingerprintSha256();
    {
        Observations first;
        SessionViewer viewer(viewerIdentity, viewerTrust, first.callbacks());
        viewer.connect(options("318529", true));
        ASSERT_TRUE(first.awaitFrames()) << first.failure;
        viewer.disconnect();
        EXPECT_EQ(first.confirmations, 1U);
        EXPECT_EQ(first.observedFingerprint, hostFingerprint);
    }
    TrustStore storedHost(temp.path / "host");
    TrustStore storedViewer(temp.path / "viewer");
    EXPECT_TRUE(storedHost.contains(viewerFingerprint));
    EXPECT_TRUE(storedViewer.contains(hostFingerprint));

    {
        Observations retry;
        SessionViewer viewer(viewerIdentity, storedViewer, retry.callbacks());
        auto trusted = options("");
        trusted.expected_fingerprint = hostFingerprint;
        viewer.connect(std::move(trusted));
        ASSERT_TRUE(retry.awaitFrames()) << retry.failure;
        viewer.disconnect();
        EXPECT_EQ(retry.confirmations, 0U);
    }

    Observations changed;
    SessionViewer viewer(viewerIdentity, storedViewer, changed.callbacks());
    auto invalid = options("");
    invalid.expected_fingerprint = hostFingerprint;
    invalid.expected_fingerprint[0] = hostFingerprint[0] == 'a' ? 'b' : 'a';
    viewer.connect(std::move(invalid));
    ASSERT_TRUE(changed.awaitFailure());
    viewer.disconnect();
    EXPECT_NE(changed.failure.find("fingerprint"), std::string::npos);
    EXPECT_TRUE(changed.displays.empty());
    EXPECT_TRUE(changed.frames.empty());
    EXPECT_EQ(changed.confirmations, 0U);
}

TEST_F(SessionLoopback, SlowTofuConfirmationStillPinsTheControlConnection) {
    Observations result;
    auto callbacks = result.callbacks();
    const auto confirm = callbacks.onVerifyPeerFingerprint;
    callbacks.onVerifyPeerFingerprint = [confirm](const std::string& fingerprint, const std::string& name) {
        std::this_thread::sleep_for(5250ms);
        return confirm(fingerprint, name);
    };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    viewer.connect(options("318529"));
    ASSERT_TRUE(result.awaitFrames());
    viewer.disconnect();
    EXPECT_EQ(result.confirmations, 1U);
    EXPECT_EQ(result.observedFingerprint, hostIdentity.getCertFingerprintSha256());
}

TEST_F(SessionLoopback, MediaRequiresTheAuthenticatedControlCertificate) {
    using Json = nlohmann::json;
    const auto hostFingerprint = hostIdentity.getCertFingerprintSha256();
    const auto viewerFingerprint = viewerIdentity.getCertFingerprintSha256();
    TlsClient viewerClient(viewerIdentity);
    auto control = viewerClient.connect("127.0.0.1", host.port(), hostFingerprint);
    control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "control"}, {"device_name", "Test Viewer"}, {"os", "unknown"}}));
    const auto challenge = control->recvPacket(2s);
    ASSERT_TRUE(challenge);
    ASSERT_EQ(challenge->header.type, MsgType::AuthChallenge);
    const auto nonce = decodeJson(*challenge).at("nonce_hex").get<std::string>();
    control->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"hmac_hex", computeAuthHmac("318529", nonce, hostFingerprint, viewerFingerprint)},
         {"client_fingerprint", viewerFingerprint}}));
    const auto authenticated = control->recvPacket(2s);
    ASSERT_TRUE(authenticated);
    ASSERT_EQ(authenticated->header.type, MsgType::AuthResult);
    const Json result = decodeJson(*authenticated);
    ASSERT_TRUE(result.at("ok").get<bool>());
    const auto mediaHello = makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "media"}, {"session_id", result.at("session_id")}});
    const TlsContext otherIdentity(temp.path / "other");
    auto wrongMedia = TlsClient(otherIdentity).connect("127.0.0.1", host.port(), hostFingerprint);
    wrongMedia->sendPacket(mediaHello);
    try {
        EXPECT_FALSE(wrongMedia->recvPacket(1s));
    } catch (const std::system_error& error) {
        EXPECT_NE(error.code(), std::errc::timed_out);
    }
    EXPECT_EQ(capture.starts, 0U);

    auto media = viewerClient.connect("127.0.0.1", host.port(), hostFingerprint);
    media->sendPacket(mediaHello);
    const auto video = media->recvPacket(4s);
    ASSERT_TRUE(video);
    EXPECT_EQ(video->header.type, MsgType::VideoFrame);
    EXPECT_TRUE(decodeVideoFrame(video->payload).is_keyframe);
}

TEST(TlsListenerLifecycle, StopWakesPendingAccept) {
    const TempDirectory temp;
    const TlsContext identity(temp.path);
    TlsServer server(identity, "127.0.0.1", 0);
    std::promise<void> entered;
    auto ready = entered.get_future();
    auto accepted = std::async(std::launch::async, [&] {
        entered.set_value();
        return server.accept();
    });
    ready.wait();
    server.stop();
    ASSERT_EQ(accepted.wait_for(1s), std::future_status::ready);
    EXPECT_FALSE(accepted.get());
}

} // namespace
} // namespace lanremote
