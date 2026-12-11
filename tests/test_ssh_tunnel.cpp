#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "core/session_viewer.hpp"
#include "core/ssh_config_writer.hpp"
#include "net/connection_arbiter.hpp"
#include "net/quic_transport.hpp"
#include "net/saved_devices.hpp"
#include "net/tls_context.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "net/wan_config.hpp"
#include "net/wan_runtime.hpp"
#include "net/wan_udp_mux.hpp"

#ifdef LANREMOTE_TEST_SIGNAL_SERVER
#include "signal_server.hpp"
#endif

#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using asio::ip::tcp;
using asio::ip::udp;
using session::Json;
constexpr std::string_view testPin = "654321";
const std::vector<std::uint8_t> tail{'e', 'o', 'f'};

class TempDir {
public:
    TempDir() : path(std::filesystem::temp_directory_path() / ("lanremote-ssh-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

class LoopThread {
public:
    explicit LoopThread(asio::io_context& io) : io_(io), thread_([&io] { io.run(); }) {}
    ~LoopThread() { io_.stop(); }
private:
    asio::io_context& io_;
    std::jthread thread_;
};

class EchoServer {
public:
    EchoServer() : thread_([this] {
        accept();
        io_.run();
    }) {}
    ~EchoServer() { io_.stop(); }
    std::uint16_t port() const { return port_; }

private:
    struct Peer : std::enable_shared_from_this<Peer> {
        explicit Peer(tcp::socket client) : socket(std::move(client)) {}
        void read() {
            socket.async_read_some(asio::buffer(buffer), [self = shared_from_this()](auto error, std::size_t count) {
                if (error == asio::error::eof) {
                    asio::async_write(self->socket, asio::buffer(tail), [self](auto, auto) {
                        asio::error_code ignored;
                        self->socket.shutdown(tcp::socket::shutdown_send, ignored);
                    });
                } else if (!error) {
                    asio::async_write(self->socket, asio::buffer(self->buffer.data(), count), [self](auto err, auto) {
                        if (!err) self->read();
                    });
                }
            });
        }
        tcp::socket socket;
        std::array<std::uint8_t, tunnelMaxChunkSize> buffer{};
    };
    void accept() {
        server_.async_accept([this](auto error, tcp::socket socket) {
            if (!error) {
                socket.set_option(tcp::no_delay(true));
                std::make_shared<Peer>(std::move(socket))->read();
                accept();
            }
        });
    }
    asio::io_context io_;
    tcp::acceptor server_{io_, {asio::ip::address_v4::loopback(), 0}};
    const std::uint16_t port_ = server_.local_endpoint().port();
    std::jthread thread_;
};

class DesktopCapture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{1, "Test display", 320, 192, 1, true}}; }
    void start(std::uint32_t, unsigned, FrameCallback) override {}
    void stop() override {}
};

struct HostFixture {
    HostFixture() : host(capture, input, server, trust) {}

    void start(std::uint16_t sshPort, bool sshOnly = true, bool enabled = true, std::size_t capacity = 16) {
        host.setSshTunnelConfig({enabled, sshPort, capacity});
        host.setSshOnlyMode(sshOnly);
        host.start(sshOnly ? std::string{} : std::string(testPin), "127.0.0.1", 0);
    }

    void trustClient() { trust.remember(client.getCertFingerprintSha256(), "test client"); }

    std::shared_ptr<IChannel> lan() {
        return TlsClient(client).connect("127.0.0.1", host.port(), server.getCertFingerprintSha256());
    }

    TempDir temp;
    TlsContext server{temp.path / "host"};
    TlsContext client{temp.path / "client"};
    TrustStore trust{temp.path / "host"};
    DesktopCapture capture;
    NullInputInjector input;
    SessionHost host;
};

class QuicLink {
public:
    explicit QuicLink(HostFixture& fixture)
        : fixture_(fixture), server_(io_, hostMux_, fixture.server, {
              [this](PreboundChannels channels) { fixture_.host.acceptPreboundSession(std::move(channels)); }, {}}),
          client_(io_, clientMux_, fixture.client), worker_(io_) {}

    PreboundChannels connect() {
        auto ready = std::make_shared<std::promise<PreboundChannels>>();
        auto result = ready->get_future();
        const udp::endpoint peer{asio::ip::address_v4::loopback(), hostMux_.localPortV4()};
        const auto cancel = client_.connect(peer, fixture_.server.getCertFingerprintSha256(),
            [ready](PreboundChannels channels, std::string) { ready->set_value(std::move(channels)); });
        if (result.wait_for(4s) != std::future_status::ready) {
            cancel();
            throw std::runtime_error("QUIC test dial timed out");
        }
        auto channels = result.get();
        if (!channels.control) throw std::runtime_error("QUIC test dial failed");
        return channels;
    }

private:
    HostFixture& fixture_;
    asio::io_context io_;
    WanUdpMux hostMux_{io_}, clientMux_{io_};
    QuicEndpoint server_, client_;
    LoopThread worker_;
};

void tunnelHello(IChannel& channel, const Json& extras = Json::object()) {
    Json hello{{"channel", "ssh_tunnel"}, {"protocol_version", 1}, {"device_name", "test client"}};
    hello.update(extras);
    channel.sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, hello));
}

Json authenticateTunnel(IChannel& channel, const TlsContext& client, std::string presentedFingerprint = {},
                        const Json& extras = Json::object()) {
    tunnelHello(channel, extras);
    session::expect(channel, MsgType::AuthChallenge, 4s);
    if (presentedFingerprint.empty()) presentedFingerprint = client.getCertFingerprintSha256();
    channel.sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"client_fingerprint", presentedFingerprint}, {"trusted_reconnect", true}}));
    return session::expect(channel, MsgType::AuthResult, 5s);
}

void sendData(IChannel& channel, ByteView bytes) {
    while (!bytes.empty()) {
        const auto chunk = bytes.first(std::min(bytes.size(), tunnelMaxChunkSize));
        channel.sendPacket(makePacket(MsgType::TunnelData, sshTunnelId, {chunk.begin(), chunk.end()}));
        bytes = bytes.subspan(chunk.size());
    }
}

Packet receive(IChannel& channel, MsgType expected) {
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto packet = channel.recvPacket(8s);
        if (!packet) throw std::runtime_error("SSH test channel closed before expected packet");
        if (packet->header.type == MsgType::Pong && packet->header.seq_or_ts == sshTunnelId) continue;
        if (packet->header.type == expected) return std::move(*packet);
        if (packet->header.type != MsgType::Ping) throw std::runtime_error("Unexpected SSH test packet");
        channel.sendPacket(makePacket(MsgType::Pong, 0, std::move(packet->payload)));
    }
    throw std::runtime_error("Timed out waiting for SSH test packet");
}

std::vector<std::uint8_t> readData(IChannel& channel, std::size_t bytes, std::uint64_t* delivered = nullptr) {
    std::vector<std::uint8_t> result;
    result.reserve(bytes);
    while (result.size() < bytes) {
        auto packet = receive(channel, MsgType::TunnelData);
        if (packet.payload.size() > bytes - result.size()) throw std::runtime_error("Received excess SSH bytes");
        result.insert(result.end(), packet.payload.begin(), packet.payload.end());
        if (delivered) {
            const auto count = encodeHeartbeat(++*delivered);
            channel.sendPacket(makePacket(MsgType::Pong, sshTunnelId, {count.begin(), count.end()}));
        }
    }
    return result;
}

std::array<unsigned char, 32> sha256(ByteView bytes) {
    std::array<unsigned char, 32> digest{};
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), nullptr, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("Test digest failed");
    }
    return digest;
}

bool waitFor(const auto& condition) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!condition() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
    return condition();
}

TEST(SshTunnel, UntrustedPeerRejectedEvenWithTrustedOrPinPolicy) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port(), false);
    fixture.host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    QuicLink wan(fixture);
    auto desktop = wan.connect();
    desktop.control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, {{"channel", "control"}}));
    const auto challenge = session::expect(*desktop.control, MsgType::AuthChallenge, 4s);
    const auto& fp = fixture.client.getCertFingerprintSha256();
    const auto hmac = computeAuthHmac(testPin, challenge.at("nonce_hex").get<std::string>(),
                                       fixture.server.getCertFingerprintSha256(), fp);
    desktop.cancel();
    auto ssh = wan.connect();
    tunnelHello(*ssh.control, {{"pin", testPin}, {"hmac_hex", hmac}});
    const auto result = session::expect(*ssh.control, MsgType::AuthResult, 4s);
    EXPECT_FALSE(result.at("ok").get<bool>());
    EXPECT_EQ(result.at("reason"), "SSH tunneling requires a trusted device");
    EXPECT_FALSE(fixture.trust.contains(fp));
    EXPECT_EQ(fixture.host.activeSshTunnelCount(), 0u);
}

TEST(SshTunnel, DisabledTunnelRejectsTrustedPeer) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port(), true, false);
    fixture.trustClient();
    auto channel = fixture.lan();
    tunnelHello(*channel);
    const auto result = session::expect(*channel, MsgType::AuthResult);
    EXPECT_FALSE(result.at("ok").get<bool>());
    EXPECT_EQ(result.at("reason"), "SSH tunneling is disabled");
}

TEST(SshTunnel, SshOnlyModeRejectsDesktopControlButAllowsTrustedSsh) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port());
    fixture.trustClient();
    auto desktop = fixture.lan();
    desktop->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, {{"channel", "control"}}));
    const auto rejected = session::expect(*desktop, MsgType::AuthResult);
    EXPECT_FALSE(rejected.at("ok").get<bool>());
    EXPECT_EQ(rejected.at("reason"), "Host is running in SSH-only mode");
    auto channel = fixture.lan();
    ASSERT_TRUE(authenticateTunnel(*channel, fixture.client).at("ok").get<bool>());
    const std::vector<std::uint8_t> message{0, 42};
    sendData(*channel, message);
    EXPECT_EQ(readData(*channel, message.size()), message);
}

TEST(SshTunnel, UnreachableLocalSshReturnsClearError) {
    HostFixture fixture;
    // Bound without listening, so another test cannot acquire this port.
    asio::io_context io;
    tcp::acceptor reserved(io);
    reserved.open(tcp::v4());
    reserved.bind({asio::ip::address_v4::loopback(), 0});
    const auto port = reserved.local_endpoint().port();
    fixture.start(port);
    fixture.trustClient();
    {
        auto channel = fixture.lan();
        const auto result = authenticateTunnel(*channel, fixture.client);
        EXPECT_FALSE(result.at("ok").get<bool>());
        EXPECT_EQ(result.at("reason"), "Host SSH service is not reachable on 127.0.0.1:" + std::to_string(port));
    }
    EchoServer echo;
    fixture.host.setSshTunnelConfig({true, echo.port(), 16});
    std::array<std::shared_ptr<IChannel>, 4> channels;
    for (auto& channel : channels) {
        channel = fixture.lan();
        tunnelHello(*channel);
        session::expect(*channel, MsgType::AuthChallenge);
    }
    for (auto& channel : channels) {
        channel->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
            {{"client_fingerprint", fixture.client.getCertFingerprintSha256()}, {"trusted_reconnect", true}}));
        EXPECT_TRUE(session::expect(*channel, MsgType::AuthResult).at("ok").get<bool>());
    }
}

TEST(SshTunnel, WanDisabledAndMismatchedTrustedResponseAreRejected) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port());
    fixture.trustClient();
    fixture.host.setWanAccessPolicy(WanAccessPolicy::Disabled);
    QuicLink wan(fixture);
    auto quic = wan.connect();
    tunnelHello(*quic.control);
    EXPECT_EQ(session::expect(*quic.control, MsgType::AuthResult).at("reason"), "WAN access is disabled");
    auto lan = fixture.lan();
    EXPECT_FALSE(authenticateTunnel(*lan, fixture.client, fixture.server.getCertFingerprintSha256()).at("ok").get<bool>());
}

TEST(SshTunnel, LanTlsTunnelTransfersSmallInteractiveAndLargeBinaryWithHalfClose) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port());
    fixture.trustClient();
    auto channel = fixture.lan();
    const auto auth = authenticateTunnel(*channel, fixture.client);
    ASSERT_TRUE(auth.at("ok").get<bool>());
    EXPECT_EQ(auth.at("ssh_port"), echo.port());
    for (const auto count : {1u, 64u}) {
        const std::vector<std::uint8_t> small(count, 0xA7);
        sendData(*channel, small);
        EXPECT_EQ(readData(*channel, small.size()), small);
    }
    std::mt19937 random(0x2626);
    std::vector<std::uint8_t> data(4 * 1024 * 1024);
    std::ranges::generate(data, [&] { return static_cast<std::uint8_t>(random()); });
    std::exception_ptr sendError;
    std::jthread sender([&](std::stop_token stop) {
        const std::stop_callback cancel(stop, [&] { channel->cancel(); });
        try {
            sendData(*channel, data);
            channel->sendPacket(makePacket(MsgType::TunnelEof, sshTunnelId, {}));
        } catch (...) {
            sendError = std::current_exception();
        }
    });
    const auto received = readData(*channel, data.size());
    EXPECT_EQ(sha256(received), sha256(data));
    EXPECT_EQ(readData(*channel, tail.size()), tail);
    EXPECT_TRUE(receive(*channel, MsgType::TunnelEof).payload.empty());
    sender.join();
    if (sendError) std::rethrow_exception(sendError);
    EXPECT_TRUE(waitFor([&] { return fixture.host.activeSshTunnelCount() == 0; }));
}

TEST(SshTunnel, WanQuicTunnelTransfersBinaryAndSurvivesKeepalive) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port());
    fixture.trustClient();
#ifdef LANREMOTE_TEST_SIGNAL_SERVER
    const signal::Key testKey{};
    signal::SignalServer rendezvous(testKey);
    ASSERT_TRUE(rendezvous.open({"127.0.0.1", "::1", 0, 0}));
    std::jthread signaling([&](std::stop_token stop) {
        while (!stop.stop_requested() && rendezvous.serveOnce(20)) {}
    });
    WanConfig config;
    config.enabled = true;
    config.signal_host = "127.0.0.1";
    config.signal_port = rendezvous.port();
    config.signal_aux_port = rendezvous.auxPort();
    config.psk_hex = std::string(64, '0');
    config.bypass_tun_proxy = false;
    WanHostRuntime hostWan(fixture.server, fixture.host);
    hostWan.start(config);
    ASSERT_TRUE(waitFor([&] {
        const auto status = hostWan.status();
        return status.signal.v4_online;
    }));
    WanDialContext dial(fixture.client, config);
    ConnectionTarget target;
    target.mode = ConnectionMode::WanOnly;
    target.expectedFingerprint = fixture.server.getCertFingerprintSha256();
    auto channels = ConnectionArbiter(fixture.client, dial.connector()).connect(target).channels;
    dial.stopSignaling();
    dial.stopSignaling();
#else
    QuicLink wan(fixture);
    auto channels = wan.connect();
#endif
    auto& channel = *channels.control;
    ASSERT_NE(channel.transportKind(), TransportKind::LanTls);
    const auto auth = authenticateTunnel(channel, fixture.client, {}, {{"ssh_delivery_ack", true}});
    ASSERT_TRUE(auth.at("ok").get<bool>());
    ASSERT_TRUE(auth.at("ssh_delivery_ack").get<bool>());
    std::uint64_t delivered{};
    const std::vector<std::uint8_t> binary(512 * 1024, 0xEE);
    sendData(channel, binary);
    EXPECT_EQ(readData(channel, binary.size(), &delivered), binary);
    for (int i = 0; i < 3; ++i) {
        const auto ping = receive(channel, MsgType::Ping);
        ASSERT_EQ(ping.payload.size(), 8u);
        channel.sendPacket(makePacket(MsgType::Pong, 0, ping.payload));
    }
    const auto stamp = encodeHeartbeat(26);
    channel.sendPacket(makePacket(MsgType::Ping, 0, {stamp.begin(), stamp.end()}));
    EXPECT_EQ(decodeHeartbeat(receive(channel, MsgType::Pong).payload), 26u);
    sendData(channel, binary);
    EXPECT_EQ(readData(channel, binary.size(), &delivered), binary);
    channel.sendPacket(makePacket(MsgType::TunnelEof, sshTunnelId, {}));
    EXPECT_EQ(readData(channel, tail.size(), &delivered), tail);
    EXPECT_TRUE(receive(channel, MsgType::TunnelEof).payload.empty());
}

#ifdef LANREMOTE_TEST_SIGNAL_SERVER
TEST(SshTunnel, EncryptedRelayStillCarriesSshAfterStoppingDialSignaling) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port());
    fixture.trustClient();
    const signal::Key key{};
    signal::SignalServer rendezvous(key);
    ASSERT_TRUE(rendezvous.open({"127.0.0.1", "::1", 0, 0, true, 8000, 4}));
    std::jthread signaling([&](std::stop_token stop) {
        while (!stop.stop_requested() && rendezvous.serveOnce(20)) {}
    });

    asio::io_context io;
    WanUdpMux mux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    signal::Fingerprint hostFp{};
    ASSERT_TRUE(signal::parseFingerprint(fixture.server.getCertFingerprintSha256(), hostFp));
    SignalClient hostSignal(io, mux, {"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), hostFp, key});
    hostSignal.setRelayHandler([&](const auto& source, const auto& grant) {
        if (grant.role == 2) mux.sendRelayBind(mux.registerRelayRoute(source, grant.sessionId, grant.token));
    });
    // With no host-side punch handler, the existing arbiter must use its encrypted relay.
    QuicEndpoint endpoint(io, mux, fixture.server, {
        [&](PreboundChannels channels) { fixture.host.acceptPreboundSession(std::move(channels)); }, {}});
    asio::post(io, [&] { hostSignal.start(); });
    LoopThread network(io);

    WanConfig config;
    config.signal_host = "127.0.0.1";
    config.signal_port = rendezvous.port();
    config.signal_aux_port = rendezvous.auxPort();
    config.bypass_tun_proxy = false;
    config.psk_hex = std::string(64, '0');
    WanDialContext dial(fixture.client, config);
    ConnectionTarget target;
    target.mode = ConnectionMode::WanOnly;
    target.expectedFingerprint = fixture.server.getCertFingerprintSha256();
    auto channels = ConnectionArbiter(fixture.client, dial.connector()).connect(target).channels;
    dial.stopSignaling();
    auto& channel = *channels.control;
    ASSERT_EQ(channel.transportKind(), TransportKind::WanQuicRelay);
    const auto auth = authenticateTunnel(channel, fixture.client);
    ASSERT_TRUE(auth.at("ok").get<bool>());
    EXPECT_EQ(auth.at("transport_mode"), "wan-quic-relay");
    const std::vector<std::uint8_t> message(64 * 1024, 0xE8);
    sendData(channel, message);
    EXPECT_EQ(readData(channel, message.size()), message);
    channel.sendPacket(makePacket(MsgType::TunnelEof, sshTunnelId, {}));
    EXPECT_EQ(readData(channel, tail.size()), tail);
    EXPECT_TRUE(receive(channel, MsgType::TunnelEof).payload.empty());
    channels.cancel();
    fixture.host.stop();
}
#endif

TEST(SshTunnel, ConcurrentSshTunnelsCoexistWithActiveDesktopSession) {
    HostFixture fixture;
    EchoServer echo;
    fixture.start(echo.port(), false, true, 3);
    fixture.trustClient();
    TrustStore viewerTrust(fixture.temp.path / "client");
    viewerTrust.remember(fixture.server.getCertFingerprintSha256(), "test server");
    SessionViewer viewer(fixture.client, viewerTrust, {});
    ViewerOptions options;
    options.host = "127.0.0.1";
    options.port = fixture.host.port();
    options.expected_fingerprint = fixture.server.getCertFingerprintSha256();
    viewer.connect(options);
    ASSERT_TRUE(waitFor([&] { return fixture.host.hasActiveSession(); }));

    std::array<std::shared_ptr<IChannel>, 3> channels;
    for (auto& channel : channels) {
        channel = fixture.lan();
        ASSERT_TRUE(authenticateTunnel(*channel, fixture.client).at("ok").get<bool>());
    }
    ASSERT_TRUE(waitFor([&] { return fixture.host.activeSshTunnelCount() == channels.size(); }));
    auto extra = fixture.lan();
    EXPECT_EQ(authenticateTunnel(*extra, fixture.client).at("reason"), "Host SSH tunnel capacity exceeded");
    for (const auto& channel : channels) sendData(*channel, std::array<std::uint8_t, 1>{1});
    for (const auto& channel : channels) EXPECT_EQ(readData(*channel, 1), (std::vector<std::uint8_t>{1}));
    EXPECT_TRUE(fixture.host.hasActiveSession());
    viewer.disconnect();
    for (const auto& channel : channels) sendData(*channel, std::array<std::uint8_t, 1>{2});
    for (const auto& channel : channels) EXPECT_EQ(readData(*channel, 1), (std::vector<std::uint8_t>{2}));
    fixture.host.stop();
    EXPECT_EQ(fixture.host.activeSshTunnelCount(), 0u);
}

TEST(SshTunnel, WireLimitsAndTunnelIdAreEnforced) {
    const std::vector<std::uint8_t> data(tunnelMaxChunkSize);
    const auto packet = makePacket(MsgType::TunnelData, sshTunnelId, data);
    EXPECT_EQ(decodePacket(encodePacket(packet)), packet);
    EXPECT_THROW(makePacket(MsgType::TunnelData, sshTunnelId, std::vector<std::uint8_t>(tunnelMaxChunkSize + 1)),
                 std::invalid_argument);
    EXPECT_THROW(makePacket(MsgType::TunnelData, 2, data), std::invalid_argument);
    EXPECT_THROW(makePacket(MsgType::TunnelEof, sshTunnelId, {0}), std::invalid_argument);
    EXPECT_THROW(makePacket(MsgType::TunnelClose, sshTunnelId, std::vector<std::uint8_t>(257)),
                 std::invalid_argument);
}

TEST(SshTunnel, WanConfigDefaultsEnableSshTunnelPort22) {
    TempDir temp;
    WanConfigStore store(temp.path);
    std::ofstream(store.path()) << R"({"enabled":true,"signal_host":"127.0.0.1"})";
    ASSERT_EQ(::chmod(store.path().c_str(), 0600), 0);
    auto config = store.load();
    EXPECT_TRUE(config.enabled);
    EXPECT_TRUE(config.ssh_tunnel_enabled);
    EXPECT_EQ(config.ssh_port, 22);
    config.ssh_tunnel_enabled = false;
    config.ssh_port = 2222;
    store.save(config);
    EXPECT_FALSE(store.load().ssh_tunnel_enabled);
    EXPECT_EQ(store.load().ssh_port, 2222);
    for (const auto invalid : {"0", "-1", "65536", "2.25", "\"22\"", "18446744073709551615"}) {
        std::ofstream(store.path()) << "{\"enabled\":true,\"ssh_tunnel_enabled\":false,\"ssh_port\":" << invalid << '}';
        EXPECT_TRUE(store.load().enabled);
        EXPECT_FALSE(store.load().ssh_tunnel_enabled);
        EXPECT_EQ(store.load().ssh_port, 22);
    }
}

std::string slurp(const std::filesystem::path& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

TEST(SshConfigWriter, SshConfigWriterUpsertUpdateRemoveAndInjectionGuard) {
    TempDir temp;
    const auto path = temp.path / ".ssh" / "config";
    SshConfigEntry entry{"device-a", "lr-test", "test", "ABC-234", "/Applications/Test App/bin/lanremote", "auto"};
    EXPECT_EQ(suggestSshAlias("Ubuntu", ""), "lr-ubuntu");
    EXPECT_EQ(suggestSshAlias("", "ABC-234"), "lr-abc-234");
    upsertSshConfig(path, entry);
    struct stat st{};
    ASSERT_EQ(::stat(path.c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600);
    ASSERT_EQ(::stat(path.parent_path().c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0700);
    const std::string original = "# existing user config\nHost *\n    User existing\n";
    std::ofstream(path) << original;
    upsertSshConfig(path, entry);
    auto saved = slurp(path);
    EXPECT_NE(saved.find("HostKeyAlias lr-abc-234"), saved.npos);
    EXPECT_NE(saved.find("ProxyCommand \"/Applications/Test App/bin/lanremote\""), saved.npos);
    upsertSshConfig(path, entry);
    EXPECT_EQ(slurp(path), saved);
    entry.alias = "lr-updated";
    entry.user = "";
    entry.mode = "wan";
    upsertSshConfig(path, entry);
    saved = slurp(path);
    auto second = entry;
    second.device_id = "device-b";
    EXPECT_THROW(upsertSshConfig(path, second), std::invalid_argument);
    second.alias = "lr-second";
    upsertSshConfig(path, second);
    upsertSshConfig(path, entry);
    EXPECT_NE(slurp(path).find("Host lr-second"), std::string::npos);
    removeSshConfig(path, second.device_id);
    EXPECT_EQ(slurp(path), saved);
    EXPECT_EQ(saved.find("lr-test"), saved.npos);
    EXPECT_NE(saved.find("--mode wan"), saved.npos);
    EXPECT_EQ(saved.find("User test"), saved.npos);
    for (const auto bad : {"a\nb", "a b", "a\"b", "a;b"}) {
        auto attempt = entry;
        attempt.alias = bad;
        EXPECT_THROW(upsertSshConfig(path, attempt), std::invalid_argument);
        attempt = entry;
        attempt.user = bad;
        EXPECT_THROW(upsertSshConfig(path, attempt), std::invalid_argument);
    }
    auto injected = entry;
    injected.device_id = "a\nHost";
    EXPECT_THROW(upsertSshConfig(path, injected), std::invalid_argument);
    injected.device_id = "a\";$(printf)`test%h";
    EXPECT_NE(formatSshConfigBlock(injected).find(R"("a\";\$(printf)\`test%%h")"), std::string::npos);
    EXPECT_EQ(slurp(path), saved);
    removeSshConfig(path, entry.device_id);
    removeSshConfig(path, entry.device_id);
    EXPECT_EQ(slurp(path), original);
    const auto link = path.parent_path() / "symlink";
    std::filesystem::create_symlink(path, link);
    EXPECT_THROW(upsertSshConfig(link, entry), std::runtime_error);
    EXPECT_THROW(removeSshConfig(link, entry.device_id), std::runtime_error);
    EXPECT_EQ(slurp(path), original);

    // Crockford mod-37 check characters (*, ~, $, =) in real short IDs must work
    // and map to OpenSSH-safe, collision-free HostKeyAlias values without wildcards.
    const std::array<std::pair<std::string_view, std::string_view>, 4> checkCases{{
        {"ABC-234-567~", "HostKeyAlias lr-abc-234-567-tilde"},
        {"ABC-234-567*", "HostKeyAlias lr-abc-234-567-star"},
        {"ABC-234-567$", "HostKeyAlias lr-abc-234-567-dollar"},
        {"ABC-234-567=", "HostKeyAlias lr-abc-234-567-eq"},
    }};
    for (const auto& [shortId, expectedAlias] : checkCases) {
        auto checkEntry = entry;
        checkEntry.short_id = std::string(shortId);
        const auto formatted = formatSshConfigBlock(checkEntry);
        EXPECT_NE(formatted.find(expectedAlias), std::string::npos);
        EXPECT_EQ(formatted.find("HostKeyAlias lr-abc-234-567*"), std::string::npos);
    }
    auto badShort = entry;
    badShort.short_id = "ABC-234\nHost";
    EXPECT_THROW(formatSshConfigBlock(badShort), std::invalid_argument);
}

TEST(SshTunnel, TrustStoreListAndSavedDeviceSshFieldsRoundTrip) {
    TempDir temp;
    const std::string a(64, 'a'), b(64, 'b');
    std::ofstream(temp.path / "trusted_peers.json") << Json{
        {a, {{"device_name", "old"}, {"first_seen", 1}, {"last_seen", 2}}},
        {b, {{"device_name", "new"}, {"first_seen", 1}, {"last_seen", 3}}}}.dump();
    TrustStore trust(temp.path);
    const auto peers = trust.list();
    ASSERT_EQ(peers.size(), 2u);
    EXPECT_EQ(peers.front().fingerprint, b);
    EXPECT_EQ(peers.back().peer.device_name, "old");
    EXPECT_EQ(peers.back().peer.first_seen, 1);
    EXPECT_EQ(peers.front().peer.last_seen, 3);
    EXPECT_TRUE(trust.refreshTrusted(a, "updated"));
    EXPECT_EQ(trust.list().front().fingerprint, a);
    ASSERT_TRUE(trust.forgetMatching("bb"));
    EXPECT_FALSE(trust.refreshTrusted(b, "discarded"));
    EXPECT_EQ(trust.list().size(), 1u);
    trust.remember(std::string(63, 'a') + 'b', "other");
    EXPECT_THROW(trust.forgetMatching("aa"), std::invalid_argument);
    EXPECT_EQ(trust.list().size(), 2u);

    SavedDeviceStore store(temp.path);
    SavedDevice device;
    device.fingerprint = a;
    device.name = "test device";
    device.ssh_alias = "lr-test";
    device.ssh_user = "ssh-user";
    std::vector<SavedDevice> devices;
    const auto id = SavedDeviceStore::upsertManual(devices, device);
    store.save(devices);
    devices = store.load();
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_EQ(devices.front().ssh_user, device.ssh_user);
    EXPECT_EQ(devices.front().ssh_alias, device.ssh_alias);
    ConnectedPeerRecord record;
    record.fingerprint = a;
    record.via_wan = true;
    EXPECT_EQ(SavedDeviceStore::upsertConnected(devices, record), id);
    device.ssh_alias.clear();
    device.ssh_user.clear();
    EXPECT_EQ(SavedDeviceStore::upsertManual(devices, device), id);
    EXPECT_EQ(devices.front().ssh_alias, "lr-test");
    EXPECT_EQ(devices.front().ssh_user, "ssh-user");
}

} // namespace
} // namespace lanremote
