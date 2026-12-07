#include "core/pin_rate_limiter.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "core/session_viewer.hpp"
#include "net/network_utils.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"

#include <asio/ip/tcp.hpp>
#include <gtest/gtest.h>
#include <net/if.h>

#include <atomic>
#include <filesystem>
#include <future>
#include <fstream>
#include <thread>

namespace lanremote {
namespace {

using namespace session;

TEST(PinRateLimiter, AppliesExponentialCooldownRotatesPinAtFiveAndBoundsLru) {
    auto now = PinRateLimiter::Clock::now();
    PinRateLimiter limiter([&] { return now; });
    constexpr std::string_view device = "device";
    constexpr std::string_view ip = "192.0.2.10";
    for (int i = 0; i < 2; ++i) {
        EXPECT_TRUE(limiter.allows(device, ip));
        EXPECT_FALSE(limiter.recordFailure(device, ip).rotate_pin);
    }

    EXPECT_FALSE(limiter.recordFailure(device, ip).rotate_pin);
    EXPECT_FALSE(limiter.allows("new-certificate", ip));
    EXPECT_FALSE(limiter.allows(device, "192.0.2.11"));
    now += 4999ms;
    EXPECT_FALSE(limiter.allows(device, ip));
    EXPECT_FALSE(limiter.recordFailure(device, ip).rotate_pin);
    now += 1ms;
    EXPECT_TRUE(limiter.allows(device, ip));

    EXPECT_FALSE(limiter.recordFailure(device, ip).rotate_pin);
    now += 14999ms;
    EXPECT_FALSE(limiter.allows(device, ip));
    now += 1ms;
    EXPECT_TRUE(limiter.allows(device, ip));

    EXPECT_TRUE(limiter.recordFailure(device, ip).rotate_pin);
    limiter.recordSuccess(device);
    EXPECT_TRUE(limiter.allows(device, "192.0.2.11"));
    now += 299999ms;
    EXPECT_FALSE(limiter.allows("new-certificate", ip));
    now += 1ms;
    EXPECT_TRUE(limiter.allows(device, ip));
    EXPECT_FALSE(limiter.recordFailure(device, ip).rotate_pin);
    EXPECT_TRUE(limiter.allows(device, ip));

    PinRateLimiter lru([&] { return now; });
    EXPECT_FALSE(lru.recordFailure(device, {}).rotate_pin);
    for (std::size_t i = 0; i < PinRateLimiter::capacity; ++i) {
        EXPECT_FALSE(lru.recordFailure("fresh-" + std::to_string(i), {}).rotate_pin);
        EXPECT_TRUE(lru.allows(device, {})); // Keep the device, evict the oldest fresh entry.
    }
    EXPECT_EQ(lru.size(), PinRateLimiter::capacity);
    EXPECT_FALSE(lru.recordFailure("fresh-0", {}).rotate_pin);
    EXPECT_FALSE(lru.recordFailure("fresh-0", {}).rotate_pin);
    EXPECT_TRUE(lru.allows("fresh-0", {}));
    EXPECT_FALSE(lru.recordFailure(device, {}).rotate_pin);
    EXPECT_FALSE(lru.recordFailure(device, {}).rotate_pin);
    EXPECT_FALSE(lru.allows(device, {}));
}

class TemporaryDirectory {
public:
    TemporaryDirectory() : path(std::filesystem::temp_directory_path() / ("lanremote-wan-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    const std::filesystem::path path;
};

class TestCapture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{1, "Test display", 64, 64, 1, true}}; }

    void start(std::uint32_t, unsigned, FrameCallback deliver) override {
        deliver({0, 64, 64, PixelFormat::BGRA, std::vector<std::uint8_t>(64 * 64 * 4, 0x80)});
    }
    void stop() override {}
};

class TestInput final : public IInputInjector {
public:
    void injectMouse(const MouseEvent&) override {}
    void injectKey(const KeyEvent&) override {}
};

// Exercise production framing, certificates, IO and cancellation behind a channel
// reporting WAN metadata. Production code has no QUIC implementation in this task.
class WanTestChannel final : public IChannel {
public:
    explicit WanTestChannel(std::unique_ptr<TlsConnection> tls) : tls_(std::move(tls)) {}

    void sendPacket(const Packet& packet) override {
        if (packet.header.type == MsgType::ChannelHello) ++hellos;
        tls_->sendPacket(packet);
    }
    std::optional<Packet> recvPacket() override { return tls_->recvPacket(); }
    std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) override { return tls_->recvPacket(timeout); }
    bool trySendPacket(Packet packet, std::size_t max_pending) override {
        return tls_->trySendPacket(std::move(packet), max_pending);
    }
    void startAsync(PacketHandler packet, CloseHandler close = {}) override {
        tls_->startAsync(std::move(packet), std::move(close));
        ++readers;
    }
    const std::string& getPeerFingerprintSha256() const noexcept override { return tls_->getPeerFingerprintSha256(); }
    std::string protocolVersion() override { return tls_->protocolVersion(); }
    TransportKind transportKind() const noexcept override { return TransportKind::WanQuicIpv6; }
    TransportMetrics metrics() const override {
        auto result = tls_->metrics();
        result.kind = transportKind();
        result.smoothed_rtt_ms = 14.0;
        result.loss_rate = 0.01;
        return result;
    }
    std::string remoteEndpoint() const noexcept override { return tls_->remoteEndpoint(); }
    void close() override { tls_->close(); }
    void cancel() noexcept override { tls_->cancel(); }

    std::atomic<unsigned> hellos{};
    std::atomic<unsigned> readers{};

private:
    std::unique_ptr<TlsConnection> tls_;
};

class SessionHostSecurity : public testing::Test {
protected:
    void SetUp() override { startHost(); }

    void startHost() { host.start(pin, "127.0.0.1", 0); }

    struct Stream {
        std::shared_ptr<WanTestChannel> host;
        std::shared_ptr<WanTestChannel> viewer;
    };

    Stream wanStream() {
        auto incoming = std::async(std::launch::async, [&] { return bridge.accept(); });
        std::unique_ptr<TlsConnection> outgoing;
        try {
            outgoing = client.connect("127.0.0.1", bridge.port(), hostIdentity.getCertFingerprintSha256());
        } catch (...) {
            bridge.stop();
            throw;
        }
        return {std::make_shared<WanTestChannel>(incoming.get()),
                std::make_shared<WanTestChannel>(std::move(outgoing))};
    }

    static void sayHello(IChannel& control, bool pending = false) {
        control.sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
            {{"channel", "control"}, {"pending_trust", pending}}));
    }

    Json authenticate(IChannel& connection, std::string_view suppliedPin, bool reconnect = false,
                      bool expectEarlyRejection = false) {
        sayHello(connection);
        const auto first = connection.recvPacket(2s);
        if (!first) throw std::runtime_error("Expected an authentication packet");
        if (expectEarlyRejection) {
            EXPECT_EQ(first->header.type, MsgType::AuthResult);
        }
        if (first->header.type == MsgType::AuthResult) return decodeJson(*first);
        if (first->header.type != MsgType::AuthChallenge) throw std::runtime_error("Expected an auth challenge");
        const auto nonce = decodeJson(*first).at("nonce_hex").get<std::string>();
        const auto& fingerprint = viewerIdentity.getCertFingerprintSha256();
        const auto hmac = reconnect ? std::string{} :
            computeAuthHmac(suppliedPin, nonce, hostIdentity.getCertFingerprintSha256(), fingerprint);
        connection.sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
            {{"hmac_hex", hmac}, {"client_fingerprint", fingerprint}, {"trusted_reconnect", reconnect}}));
        return expect(connection, MsgType::AuthResult, 2s);
    }

    Json authenticateWan(std::string_view suppliedPin, bool reconnect = false, bool expectEarlyRejection = false) {
        const auto control = wanStream();
        const auto media = wanStream();
        if (!host.acceptPreboundSession({control.host, media.host, {}})) {
            throw std::runtime_error("WAN test slot unavailable");
        }
        auto result = authenticate(*control.viewer, suppliedPin, reconnect, expectEarlyRejection);
        control.viewer->close();
        return result;
    }

    TemporaryDirectory temp;
    TlsContext hostIdentity{temp.path / "host"};
    TlsContext viewerIdentity{temp.path / "viewer"};
    TrustStore peers{temp.path / "host"};
    TrustStore viewerPeers{temp.path / "viewer"};
    TestCapture capture;
    TestInput input;
    const std::string pin = generatePin6();
    std::atomic<int> seconds{};
    SessionHost host{capture, input, hostIdentity, peers, {}, [this] {
        return PinRateLimiter::Clock::time_point{} + std::chrono::seconds(seconds.load());
    }};
    TlsClient client{viewerIdentity};
    TlsServer bridge{hostIdentity, "127.0.0.1", 0};
};

TEST_F(SessionHostSecurity, WanTrustedOnlyRejectsUnknownEvenWithValidPin) {
    EXPECT_EQ(authenticateWan(pin, false, true).at("reason"), "WAN access requires a trusted device");
    const auto fingerprint = viewerIdentity.getCertFingerprintSha256();
    peers.remember(fingerprint, "Test Viewer");
    EXPECT_EQ(authenticateWan(pin).at("reason"), "WAN access requires a trusted device");
    host.setWanAccessPolicy(WanAccessPolicy::Disabled);
    EXPECT_EQ(authenticateWan({}, true, true).at("reason"), "WAN access is disabled");
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOnly);
    const auto auth = authenticateWan({}, true);
    EXPECT_EQ(auth.at("ok"), true);
    EXPECT_EQ(auth.at("transport_mode"), "wan-quic-ipv6");

    host.stop();
    peers.forget(fingerprint);
    startHost();
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    EXPECT_EQ(authenticateWan(pin).at("ok"), true);
    host.stop();
    startHost();

    std::string wrong = pin;
    wrong.front() = wrong.front() == '0' ? '1' : '0';
    std::promise<std::string> rotated;
    auto nextPin = rotated.get_future();
    host.setPinRotatedCallback([&](std::string replacement) { rotated.set_value(std::move(replacement)); });
    EXPECT_EQ(authenticateWan(wrong).at("reason"), "Incorrect PIN");
    EXPECT_EQ(authenticateWan(wrong).at("reason"), "Incorrect PIN");
    EXPECT_EQ(authenticateWan(wrong).at("reason"), "Incorrect PIN");
    EXPECT_EQ(authenticateWan(pin).at("reason"), "PIN temporarily locked. Try again later");
    auto lan = client.connect("127.0.0.1", host.port());
    EXPECT_EQ(authenticate(*lan, pin).at("reason"), "PIN temporarily locked. Try again later");
    seconds += 5;
    EXPECT_EQ(authenticateWan(wrong).at("reason"), "Incorrect PIN");
    EXPECT_EQ(authenticateWan(pin).at("reason"), "PIN temporarily locked. Try again later");
    seconds += 15;
    EXPECT_EQ(authenticateWan(wrong).at("reason"), "Incorrect PIN");
    ASSERT_EQ(nextPin.wait_for(1s), std::future_status::ready);
    const auto replacement = nextPin.get();
    EXPECT_TRUE(isPin(replacement));
    EXPECT_TRUE(replacement != pin);
    EXPECT_EQ(authenticateWan(replacement).at("reason"), "PIN temporarily locked. Try again later");
    seconds += 300;
    EXPECT_EQ(authenticateWan(pin).at("reason"), "Incorrect PIN");
    EXPECT_EQ(authenticateWan(replacement).at("ok"), true);
    host.stop();
}

TEST_F(SessionHostSecurity, SlowPreAuthDoesNotBlockOtherConnections) {
    asio::io_context io;
    asio::ip::tcp::socket silent(io);
    silent.connect({asio::ip::address_v4::loopback(), host.port()});
    const auto begin = std::chrono::steady_clock::now();
    auto control = client.connect("127.0.0.1", host.port());
    EXPECT_EQ(control->remoteEndpoint(), "127.0.0.1");
    EXPECT_EQ(control->metrics().kind, TransportKind::LanTls);
    EXPECT_EQ(authenticate(*control, pin).at("ok"), true);
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 2s);

    host.stop();
    startHost();
    std::vector<std::unique_ptr<TlsConnection>> stalled;
    for (int i = 0; i < 4; ++i) {
        auto lane = client.connect("127.0.0.1", host.port());
        sayHello(*lane);
        EXPECT_TRUE(expect(*lane, MsgType::AuthChallenge, 1s).contains("nonce_hex"));
        stalled.push_back(std::move(lane));
    }
    const auto full = std::chrono::steady_clock::now();
    EXPECT_THROW(client.connect("127.0.0.1", host.port()), std::exception);
    EXPECT_LT(std::chrono::steady_clock::now() - full, 1s);
    host.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - full, 2s);
    for (const auto& lane : stalled) {
        try {
            EXPECT_FALSE(lane->recvPacket(1s));
        } catch (const asio::system_error& error) {
            EXPECT_NE(error.code(), asio::error::timed_out);
        }
    }
}

TEST_F(SessionHostSecurity, PreboundChannelsAndPendingTrustGraceWindow) {
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    const auto downloads = temp.path / "received";
    host.setDownloadDirectory(downloads);
    const auto control = wanStream();
    const auto media = wanStream();
    const auto bulk = wanStream();
    ASSERT_TRUE(host.acceptPreboundSession({control.host, media.host, bulk.host}));

    std::promise<bool> connected;
    std::promise<ViewerStats> stats;
    std::promise<bool> frame;
    auto connectedResult = connected.get_future();
    auto statsResult = stats.get_future();
    auto frameResult = frame.get_future();
    bool gotStats{};
    bool gotFrame{};
    ViewerCallbacks callbacks;
    callbacks.onVerifyPeerFingerprint = [&](const std::string& fingerprint, const std::string&) {
        std::this_thread::sleep_for(3500ms);
        return fingerprint == hostIdentity.getCertFingerprintSha256();
    };
    callbacks.onConnected = [&](auto displays) { connected.set_value(displays.size() == 1); };
    callbacks.onStats = [&](ViewerStats sample) {
        if (!std::exchange(gotStats, true)) stats.set_value(std::move(sample));
    };
    callbacks.onFrame = [&](RawVideoFrame decoded) {
        if (!std::exchange(gotFrame, true)) frame.set_value(decoded.width == 64 && decoded.height == 64);
    };
    SessionViewer viewer(viewerIdentity, viewerPeers, std::move(callbacks));
    ViewerOptions options;
    options.pin = pin;
    options.peer_name = "Test Host";
    viewer.connect(std::move(options), {control.viewer, media.viewer, bulk.viewer});

    ASSERT_EQ(connectedResult.wait_for(8s), std::future_status::ready);
    EXPECT_TRUE(connectedResult.get());
    ASSERT_EQ(frameResult.wait_for(4s), std::future_status::ready);
    EXPECT_TRUE(frameResult.get());
    ASSERT_EQ(statsResult.wait_for(4s), std::future_status::ready);
    const auto sample = statsResult.get();
    EXPECT_EQ(sample.transport_kind, TransportKind::WanQuicIpv6);
    EXPECT_DOUBLE_EQ(sample.loss_rate, 0.01);
    EXPECT_DOUBLE_EQ(sample.rtt_ms, 14.0);
    EXPECT_FALSE(sample.remote_app_version.empty());

    EXPECT_EQ(control.viewer->hellos, 2u);
    for (const auto& lane : {media, bulk}) {
        EXPECT_EQ(lane.viewer->hellos, 0u);
        EXPECT_EQ(lane.host->readers, 1u);
        EXPECT_EQ(lane.viewer->readers, 1u);
    }
    const auto file = temp.path / "bulk-probe.txt";
    std::ofstream(file) << "Bulk stream probe";
    EXPECT_FALSE(viewer.sendFile(file).empty());
    const auto received = downloads / file.filename();
    const auto transferDeadline = std::chrono::steady_clock::now() + 4s;
    while (!std::filesystem::exists(received) && std::chrono::steady_clock::now() < transferDeadline) {
        std::this_thread::sleep_for(20ms);
    }
    std::ifstream contents(received);
    std::string line;
    std::getline(contents, line);
    EXPECT_EQ(line, "Bulk stream probe");
    viewer.disconnect();
}

TEST(NetworkUtilsWan, FiltersGlobalIpv6SubnetsAndDetectsProxyRisk) {
    const auto up = static_cast<unsigned>(IFF_UP);
    const std::vector<NetworkInterface> interfaces{
        {"eth0", "2600::1", up, {}, Ipv6AddressState::Temporary},
        {"eth0", "2600::2", up},
        {"en1", "2600::3", up},
        {"eth0", "2600::4", up, {}, Ipv6AddressState::Unusable},
        {"eth1", "2600::5", 0},
        {"eth2", "2600::6", up | IFF_LOOPBACK},
        {"eth3", "2600::7", up | IFF_POINTOPOINT},
        {"eth0", "::", up}, {"eth0", "::1", up}, {"eth0", "fe80::1", up},
        {"eth0", "fd00::1", up}, {"eth0", "::ffff:192.0.2.1", up}, {"eth0", "ff02::1", up},
        {"docker0", "2600::8", up}, {"veth0", "2600::8", up}, {"br-0", "2600::8", up},
        {"virbr0", "2600::8", up}, {"awdl0", "2600::8", up}, {"llw0", "2600::8", up},
        {"anpi0", "2600::8", up}, {"utun0", "2600::8", up},
        {"utun0", "10.0.0.1", up}, {"utun1", "fe80::1", up}, {"utun2", "", up},
        {"utun3", "10.0.0.1", 0}, {"tun0", "198.18.254.254", up}, {"tun1", "198.19.0.1", up},
        {"eth0", "198.20.0.1", up}, {"eth0", "198.17.255.254", up}
    };
    const auto selected = selectGlobalIpv6Interfaces(interfaces);
    ASSERT_EQ(selected.size(), 3u);
    EXPECT_EQ(selected[0].address, "2600::2");
    EXPECT_EQ(selected[1].address, "2600::3");
    EXPECT_EQ(selected[2].address, "2600::1");

    EXPECT_TRUE(isSamePrivateSubnet("192.168.1.2", "255.255.255.0", "192.168.1.32"));
    EXPECT_TRUE(isSamePrivateSubnet("172.16.1.2", "255.255.0.0", "172.16.2.3"));
    EXPECT_TRUE(isSamePrivateSubnet("10.0.0.10", "255.255.255.248", "10.0.0.14"));
    EXPECT_FALSE(isSamePrivateSubnet("192.168.1.2", "255.255.255.0", "192.168.2.32"));
    EXPECT_FALSE(isSamePrivateSubnet("8.8.8.8", "255.255.255.0", "8.8.8.4"));
    EXPECT_FALSE(isSamePrivateSubnet("192.168.1.2", "255.0.255.0", "192.168.1.32"));
    EXPECT_FALSE(isSamePrivateSubnet("192.168.1.2", "255.255.255.0", "::ffff:192.168.1.32"));

    const auto risk = detectTunnelProxyRisk(interfaces);
    EXPECT_TRUE(risk.suspected_tun_proxy);
    EXPECT_EQ(risk.suspicious_interfaces, (std::vector<std::string>{"tun0", "tun1", "utun0"}));
    EXPECT_FALSE(detectTunnelProxyRisk({interfaces.front()}).suspected_tun_proxy);
    static_cast<void>(detectTunnelProxyRisk());
    static_cast<void>(localGlobalIpv6Interfaces());
    EXPECT_FALSE(isLocalLanPeer("8.8.8.8"));
}

} // namespace
} // namespace lanremote
