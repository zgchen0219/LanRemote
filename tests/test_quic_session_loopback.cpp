#include "core/file_transfer.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "core/session_viewer.hpp"
#include "net/connection_arbiter.hpp"
#include "net/quic_transport.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"

#ifdef LANREMOTE_TEST_SIGNAL_SERVER
#include "net/nat_puncher.hpp"
#include "net/signal_client.hpp"
#include "signal_server.hpp"
#include <asio/post.hpp>
#endif

#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <atomic>
#include <condition_variable>
#include <fstream>
#include <future>
#include <random>
#include <thread>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using asio::ip::udp;
constexpr auto screen = 17u;

class TestDirectory {
public:
    TestDirectory()
        : path(std::filesystem::temp_directory_path() / ("lanremote-quic-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }
    ~TestDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

class LoopThread {
public:
    explicit LoopThread(asio::io_context& io) : io_(io), thread_([&] { io.run(); }) {}
    ~LoopThread() { io_.stop(); }
private:
    asio::io_context& io_;
    std::jthread thread_;
};

udp::endpoint loopback(const WanUdpMux& mux, bool ipv6 = false) {
    if (ipv6) return {asio::ip::address_v6::loopback(), mux.localPortV6()};
    return {asio::ip::address_v4::loopback(), mux.localPortV4()};
}

struct QuicResult {
    PreboundChannels channels;
    std::string error;
};

struct StopHost {
    SessionHost& host;
    ~StopHost() { host.stop(); }
};

QuicResult connectQuic(QuicEndpoint& client, udp::endpoint peer, std::string pin, std::stop_token stop = {}) {
    auto done = std::make_shared<std::promise<QuicResult>>();
    auto result = done->get_future();
    const auto cancel = client.connect(peer, std::move(pin), [done](auto channels, auto error) {
        done->set_value({std::move(channels), std::move(error)});
    });
    const std::stop_callback interrupt(stop, cancel);
    if (result.wait_for(6s) != std::future_status::ready) {
        cancel();
        return {{}, "Timed out waiting for QUIC result"};
    }
    return result.get();
}

TEST(QuicSecurity, RejectsWrongFingerprintAndForgedCertificateSignature) {
    TestDirectory tmp;
    TlsContext serverIdentity(tmp.path / "server"), clientIdentity(tmp.path / "client"), other(tmp.path / "other");
    const auto serverFp = serverIdentity.getCertFingerprintSha256();
    const auto clientFp = clientIdentity.getCertFingerprintSha256();
    const auto attempt = [&](QuicEndpoint::Identity serverKey, QuicEndpoint::Identity clientKey,
                             const std::string& serverPin, const std::string& clientPin, bool pass) {
        asio::io_context io;
        WanUdpMux hostMux(io), viewerMux(io);
        std::atomic<unsigned> accepted{};
        QuicEndpoint host(io, hostMux, std::move(serverKey), {
            [&](PreboundChannels channels) {
                EXPECT_EQ(channels.control->getPeerFingerprintSha256(), clientFp);
                ++accepted;
            },
            [&](const auto&) { return std::optional{clientPin}; }
        });
        QuicEndpoint viewer(io, viewerMux, std::move(clientKey));
        LoopThread loop(io);
        auto result = connectQuic(viewer, loopback(hostMux), serverPin);
        EXPECT_EQ(static_cast<bool>(result.channels.control), pass) << result.error;
        if (pass && result.channels.control) {
            EXPECT_EQ(result.channels.control->getPeerFingerprintSha256(), serverFp);
            EXPECT_EQ(accepted.load(), 1u);
            result.channels.cancel();
        } else {
            EXPECT_EQ(accepted.load(), 0u);
        }
    };

    const QuicEndpoint::Identity server{serverIdentity.certificatePath(), serverIdentity.privateKeyPath()};
    const QuicEndpoint::Identity client{clientIdentity.certificatePath(), clientIdentity.privateKeyPath()};
    attempt(server, client, serverFp, clientFp, true);
    attempt(server, client, other.getCertFingerprintSha256(), clientFp, false);
    attempt(server, client, serverFp, other.getCertFingerprintSha256(), false);
    attempt(server, {}, serverFp, clientFp, false);
    // The pinned DER is unchanged. The signer actually uses the other key.
    attempt({server.certificate, other.privateKeyPath()}, client, serverFp, clientFp, false);
    attempt(server, {client.certificate, other.privateKeyPath()}, serverFp, clientFp, false);
}

class LossyLink {
public:
    LossyLink(asio::io_context& io, udp::endpoint a, udp::endpoint b, bool weak)
        : socket_(io, {a.protocol(), 0}), io_(io), left_(a), right_(b), weak_(weak) {
        read();
    }
    udp::endpoint endpoint() const {
        return {left_.address(), socket_.local_endpoint().port()};
    }
    unsigned losses() const { return lost_; }
    unsigned oversize() const { return oversize_; }
    unsigned forwarded(unsigned direction) const { return forwarded_[direction]; }
    unsigned unmatched() const { return unmatched_; }

private:
    void read() {
        socket_.async_receive_from(asio::buffer(wire_), source_, [this](auto error, std::size_t bytes) {
            if (error) return;
            if (source_ == left_ || source_ == right_) {
                const unsigned direction = source_ == left_ ? 0 : 1;
                if (weak_ && bytes > 1200) ++oversize_;
                else if (weak_ && drop_(random_)) ++lost_;
                else if (!weak_) send(std::span(wire_).first(bytes), direction);
                else {
                    auto timer = std::make_shared<asio::steady_timer>(io_);
                    auto packet = std::vector<std::uint8_t>(wire_.begin(), wire_.begin() + bytes);
                    due_[direction] = std::max(Clock::now() + 20ms, due_[direction] + 400us);
                    timer->expires_at(due_[direction]);
                    timer->async_wait([this, timer, packet = std::move(packet), direction](auto err) {
                        if (!err) send(packet, direction);
                    });
                }
            } else {
                ++unmatched_;
            }
            read();
        });
    }

    void send(std::span<const std::uint8_t> packet, unsigned direction) {
        asio::error_code error;
        socket_.send_to(asio::buffer(packet.data(), packet.size()), direction ? left_ : right_, 0, error);
        if (!error) ++forwarded_[direction];
    }

    udp::socket socket_;
    asio::io_context& io_;
    udp::endpoint left_, right_;
    bool weak_{};
    udp::endpoint source_;
    std::array<std::uint8_t, 2048> wire_{};
    std::array<Clock::time_point, 2> due_{};
    std::mt19937 random_{0x714};
    std::bernoulli_distribution drop_{0.02};
    std::atomic<unsigned> lost_{}, oversize_{}, unmatched_{};
    std::array<std::atomic<unsigned>, 2> forwarded_{};
};

class Capture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{screen, "QUIC test", 320, 192, 1, true}}; }
    bool supportsCursorOffload() const override { return true; }
    void setCursorCallback(CursorCallback callback) override {
        if (callback) callback({true, 0, 2, 1, 1, 0, 1.0f, {255, 1, 2, 255, 3, 4, 5, 255}});
    }
    void start(std::uint32_t, unsigned fps, FrameCallback deliver) override {
        stop();
        worker_ = std::jthread([fps, deliver = std::move(deliver)](std::stop_token stopToken) {
            const auto interval = std::chrono::microseconds(1000000 / fps);
            std::int64_t pts = 0;
            unsigned frame = 0;
            while (!stopToken.stop_requested()) {
                RawVideoFrame image{pts, 320, 192, PixelFormat::BGRA, std::vector<std::uint8_t>(320 * 192 * 4)};
                for (std::size_t i = 0; i < image.data.size(); i += 4) {
                    image.data[i] = static_cast<std::uint8_t>(frame * 11 + i / 320);
                    image.data[i + 1] = static_cast<std::uint8_t>(frame * 7 + i / 4);
                    image.data[i + 2] = static_cast<std::uint8_t>((i / 32) ^ (frame * 19));
                    image.data[i + 3] = 255;
                }
                deliver(std::move(image));
                ++frame;
                pts += interval.count();
                std::this_thread::sleep_for(interval);
            }
        });
    }
    void stop() override {
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }
private:
    std::jthread worker_;
};

class Input final : public IInputInjector {
public:
    void injectMouse(const MouseEvent&) override { ++mouse; }
    void injectKey(const KeyEvent&) override {}
    std::atomic<unsigned> mouse{};
};

class Clipboard final : public IClipboard {
public:
    std::optional<ClipboardContent> read() const override {
        std::lock_guard lock(mutex);
        return data;
    }
    void write(const ClipboardContent& value) override {
        std::lock_guard lock(mutex);
        data = value;
    }
private:
    mutable std::mutex mutex;
    std::optional<ClipboardContent> data;
};

class ObserveControl final : public IChannel {
public:
    ObserveControl(std::shared_ptr<IChannel> wrapped, std::function<void(const Packet&)> observe)
        : channel_(std::move(wrapped)), observe_(std::move(observe)) {}
    void sendPacket(const Packet& packet) override {
        if (packet.header.type == MsgType::ChannelHello) ++hellos;
        channel_->sendPacket(packet);
    }
    std::optional<Packet> recvPacket() override { return channel_->recvPacket(); }
    std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) override { return channel_->recvPacket(timeout); }
    bool trySendPacket(Packet packet, std::size_t maxPending) override {
        return channel_->trySendPacket(std::move(packet), maxPending);
    }
    void startAsync(PacketHandler receive, CloseHandler close) override {
        channel_->startAsync([observe = observe_, receive = std::move(receive)](Packet packet) {
            observe(packet);
            receive(std::move(packet));
        }, std::move(close));
    }
    const std::string& getPeerFingerprintSha256() const noexcept override { return channel_->getPeerFingerprintSha256(); }
    std::string protocolVersion() override { return channel_->protocolVersion(); }
    TransportKind transportKind() const noexcept override { return channel_->transportKind(); }
    TransportMetrics metrics() const override { return channel_->metrics(); }
    std::string remoteEndpoint() const noexcept override { return channel_->remoteEndpoint(); }
    void close() override { channel_->close(); }
    void cancel() noexcept override { channel_->cancel(); }
    std::atomic<unsigned> hellos{};

private:
    std::shared_ptr<IChannel> channel_;
    std::function<void(const Packet&)> observe_;
};

bool waitFor(const std::function<bool()>& predicate, std::chrono::milliseconds maximum) {
    const auto deadline = Clock::now() + maximum;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(10ms);
    } while (Clock::now() < deadline);
    return predicate();
}

std::array<std::uint8_t, 32> hashFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Could not open completed test file");
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) throw std::runtime_error("Cannot hash test file");
    std::array<char, 8192> bytes{};
    while (file) {
        file.read(bytes.data(), bytes.size());
        if (EVP_DigestUpdate(ctx.get(), bytes.data(), static_cast<std::size_t>(file.gcount())) != 1) {
            throw std::runtime_error("Cannot hash test file");
        }
    }
    std::array<std::uint8_t, 32> digest{};
    if (!file.eof() || EVP_DigestFinal_ex(ctx.get(), digest.data(), nullptr) != 1) {
        throw std::runtime_error("Cannot finalize test hash");
    }
    return digest;
}

class QuicSessionLoopback : public testing::Test {
protected:
    TestDirectory tmp;
    TlsContext hostIdentity{tmp.path / "host"}, viewerIdentity{tmp.path / "viewer"};
    TrustStore hostTrust{tmp.path / "host"}, viewerTrust{tmp.path / "viewer"};
    Capture capture;
    Input input;
    std::string pin{generatePin6()};
    SessionHost host{capture, input, hostIdentity, hostTrust};
    std::atomic<unsigned> accepted{};

    QuicEndpoint::Listener inbound() {
        return {[&](PreboundChannels channels) {
            if (host.acceptPreboundSession(std::move(channels))) ++accepted;
        }, [&](const auto&) { return std::optional{viewerIdentity.getCertFingerprintSha256()}; }};
    }

    ViewerOptions opts(bool expected) const {
        ViewerOptions options;
        options.host = "127.0.0.1";
        options.pin = pin;
        if (expected) options.expected_fingerprint = hostIdentity.getCertFingerprintSha256();
        return options;
    }
};

TEST_F(QuicSessionLoopback, ThreeStreamsUnderLossyLinkNoControlBlocking) {
    asio::io_context io;
    WanUdpMux hostMux(io), viewerMux(io);
    ASSERT_NE(hostMux.localPortV6(), 0u);
    LossyLink proxy(io, loopback(viewerMux, true), loopback(hostMux, true), true);
    Clipboard clipboardHost, clipboardViewer;
    host.setClipboard(&clipboardHost);
    host.setDownloadDirectory(tmp.path / "downloads");
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);

    std::atomic<bool> transferActive{}, finished{};
    std::string savedName;
    host.setFileTransferProgress([&](FileTransferProgress progress) {
        if (progress.state == FileTransferState::Transferring) transferActive = true;
        if (progress.state == FileTransferState::Completed) {
            savedName = progress.saved_path_or_error;
            finished = true;
            transferActive = false;
        }
    });
    host.start(pin, "127.0.0.1", 0);
    const StopHost stopHost{host};
    QuicEndpoint server(io, hostMux, hostIdentity, inbound());
    QuicEndpoint client(io, viewerMux, viewerIdentity);
    LoopThread thread(io);

    auto connection = connectQuic(client, proxy.endpoint(), hostIdentity.getCertFingerprintSha256());
    ASSERT_TRUE(connection.channels.control) << connection.error << " forwarded=" << proxy.forwarded(0) << "/"
        << proxy.forwarded(1) << " losses=" << proxy.losses() << " oversize=" << proxy.oversize()
        << " unmatched=" << proxy.unmatched();
    ASSERT_EQ(connection.channels.control->transportKind(), TransportKind::WanQuicIpv6);
    std::atomic<unsigned> frames{}, cursor{}, pongs{};
    std::atomic<double> maxControlRtt{};
    std::atomic<bool> connected{};
    auto observed = std::make_shared<ObserveControl>(connection.channels.control, [&](const Packet& packet) {
        if (packet.header.type != MsgType::Pong || !transferActive) return;
        const auto rtt = (session::monotonicUs() - decodeHeartbeat(packet.payload)) / 1000.0;
        maxControlRtt = std::max(maxControlRtt.load(), rtt);
        ++pongs;
    });
    connection.channels.control = observed;

    ViewerCallbacks callbacks;
    callbacks.onConnected = [&](const auto&) { connected = true; };
    callbacks.onFrame = [&](const RawVideoFrame& frame) {
        if (frame.width == 320 && frame.height == 192) ++frames;
    };
    callbacks.onCursorShape = [&](const CursorShape& shape) {
        if (shape.visible && shape.width == 2) ++cursor;
    };
    std::mutex disconnectMutex;
    std::string disconnectReason;
    callbacks.onDisconnected = [&](const auto& reason) {
        std::lock_guard lock(disconnectMutex);
        disconnectReason = reason;
    };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    viewer.setClipboard(&clipboardViewer);
    viewer.connect(opts(true), std::move(connection.channels));
    ASSERT_TRUE(waitFor([&] { return connected.load(); }, 4s));
    ASSERT_TRUE(waitFor([&] { return frames > 1 && cursor > 0; }, 4s));

    clipboardHost.write({std::string(clipboardTextMime), {'Q', 'U', 'I', 'C'}});
    host.clipboardChanged();
    ASSERT_TRUE(waitFor([&] { return clipboardViewer.read().has_value(); }, 3s));
    EXPECT_EQ(clipboardViewer.read()->data, (std::vector<std::uint8_t>{'Q','U','I','C'}));

    const auto source = tmp.path / "weak-link.bin";
    {
        std::ofstream file(source, std::ios::binary);
        std::mt19937 random(123);
        std::array<char, 4096> block{};
        for (unsigned i = 0; i < 1024; ++i) {
            for (auto& byte : block) byte = static_cast<char>(random());
            file.write(block.data(), block.size());
        }
    }
    const auto framesAtStart = frames.load();
    ASSERT_FALSE(viewer.sendFile(source).empty());
    ASSERT_TRUE(waitFor([&] { return transferActive.load(); }, 4s));
    const auto sent = Clock::now();
    MouseEvent event{};
    event.display_id = screen;
    event.norm_x = 0.5f;
    event.norm_y = 0.5f;
    viewer.sendMouseEvent(event);
    ASSERT_TRUE(waitFor([&] { return input.mouse > 0; }, 1s));
    EXPECT_LT(Clock::now() - sent, 500ms);
    EXPECT_TRUE(transferActive.load());
    if (!waitFor([&] { return finished.load(); }, 9s)) {
        std::lock_guard lock(disconnectMutex);
        FAIL() << "Bulk did not finish: " << disconnectReason;
    }
    EXPECT_EQ(hashFile(source), hashFile(savedName));
    EXPECT_GT(pongs.load(), 0u);
    EXPECT_LT(maxControlRtt.load(), 500.0);
    EXPECT_GT(frames.load(), framesAtStart);
    EXPECT_GT(proxy.losses(), 0u);
    EXPECT_EQ(observed->hellos.load(), 1u);
    std::cout << "QUIC weak link: lost=" << proxy.losses() << " MTU discards=" << proxy.oversize()
              << " media frames=" << frames.load() << " concurrent Control pongs=" << pongs.load()
              << " max Control RTT=" << maxControlRtt.load() << " ms\n";
    viewer.disconnect();
    host.stop();
}

TEST_F(QuicSessionLoopback, TofuSixSecondDelaySucceedsWithoutReconnecting) {
    asio::io_context io;
    WanUdpMux hostMux(io), viewerMux(io);
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    host.start(pin, "127.0.0.1", 0);
    QuicEndpoint server(io, hostMux, hostIdentity, inbound());
    QuicEndpoint client(io, viewerMux, viewerIdentity);
    LoopThread thread(io);
    auto connection = connectQuic(client, loopback(hostMux), {});
    ASSERT_TRUE(connection.channels.control) << connection.error;

    std::atomic<bool> verified{}, connected{};
    ViewerCallbacks callbacks;
    callbacks.onVerifyPeerFingerprint = [&](const std::string& fingerprint, const std::string&) {
        std::this_thread::sleep_for(6s);
        verified = fingerprint == hostIdentity.getCertFingerprintSha256();
        return verified.load();
    };
    callbacks.onConnected = [&](const auto&) { connected = true; };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    auto observed = std::make_shared<ObserveControl>(connection.channels.control, [](const auto&) {});
    connection.channels.control = observed;
    viewer.connect(opts(false), std::move(connection.channels));
    ASSERT_TRUE(waitFor([&] { return connected.load(); }, 9s));
    EXPECT_TRUE(verified.load());
    EXPECT_EQ(accepted.load(), 1u);
    EXPECT_EQ(observed->hellos.load(), 2u);
    viewer.disconnect();
    host.stop();
}

TEST(ConnectionArbiter, PrefersLanOnSameSubnetAndNeverDoubleConnectsHost) {
    TestDirectory dir;
    TlsContext hostIdentity(dir.path / "host"), viewerIdentity(dir.path / "viewer");
    TrustStore hostTrust(dir.path / "host"), viewerTrust(dir.path / "viewer");
    Capture capture;
    Input input;
    SessionHost host(capture, input, hostIdentity, hostTrust);
    const auto pin = generatePin6();
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    host.start(pin, "127.0.0.1", 0);

    asio::io_context io;
    WanUdpMux hostMux(io), viewerMux(io);
    std::atomic<unsigned> wanAttempts{}, wanAccepted{};
    QuicEndpoint server(io, hostMux, hostIdentity, {[&](PreboundChannels channels) {
        if (host.acceptPreboundSession(std::move(channels))) ++wanAccepted;
    }, {}});
    QuicEndpoint client(io, viewerMux, viewerIdentity);
    ConnectionArbiter::WanConnect dial;
#ifdef LANREMOTE_TEST_SIGNAL_SERVER
    const signal::Key signalKey{};
    signal::SignalServer rendezvous(signalKey);
    ASSERT_TRUE(rendezvous.open({"127.0.0.1", "::1", 0, 0}));
    std::jthread signaling([&](std::stop_token stop) {
        while (!stop.stop_requested() && rendezvous.serveOnce(20)) {}
    });
    signal::Fingerprint hostFp{}, viewerFp{};
    ASSERT_TRUE(signal::parseFingerprint(hostIdentity.getCertFingerprintSha256(), hostFp));
    ASSERT_TRUE(signal::parseFingerprint(viewerIdentity.getCertFingerprintSha256(), viewerFp));
    SignalOptions settings{"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), hostFp, signalKey};
    SignalClient hostSignal(io, hostMux, settings);
    settings.fingerprint = viewerFp;
    SignalClient viewerSignal(io, viewerMux, settings);
    NatPuncher hostPuncher(io, hostMux, hostFp), viewerPuncher(io, viewerMux, viewerFp);
    hostSignal.setCommandHandler([&](const auto& command) {
        hostPuncher.start(command, hostSignal.snapshot().nat_type, [](const auto&) {});
    });
    asio::post(io, [&] { hostSignal.start(); });
    dial = ConnectionArbiter::signaledQuic(io, viewerSignal, viewerPuncher, client);
#else
    dial = [&](const auto& target, std::stop_token stop) {
        return connectQuic(client, loopback(hostMux), target.expectedFingerprint, stop).channels;
    };
#endif
    LoopThread network(io);
    ConnectionArbiter arbiter(viewerIdentity, [&](const auto& target, std::stop_token stop) {
        ++wanAttempts;
        return dial(target, stop);
    });

    std::atomic<unsigned> connected{};
    ViewerCallbacks callbacks;
    callbacks.onVerifyPeerFingerprint = [&](const std::string& peer, const std::string&) {
        std::this_thread::sleep_for(2400ms);
        return peer == hostIdentity.getCertFingerprintSha256();
    };
    callbacks.onConnected = [&](const auto&) { ++connected; };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    ViewerOptions options;
    options.pin = pin;
    options.host = "127.0.0.1";

    ConnectionTarget target;
    target.lan = {{"127.0.0.1", host.port(), true}};
    arbiter.connectViewer(viewer, options, target);
    ASSERT_TRUE(waitFor([&] { return connected == 1; }, 5s));
    EXPECT_EQ(wanAttempts.load(), 0u);
    EXPECT_EQ(wanAccepted.load(), 0u);
    viewer.disconnect();
    host.stop();
    host.start(pin, "127.0.0.1", 0);

    // A TCP acceptor with no TLS responder keeps LAN in the race until WAN wins.
    asio::ip::tcp::acceptor stalled(io, {asio::ip::address_v4::loopback(), 0});
    target.lan[0].port = stalled.local_endpoint().port();
    target.expectedFingerprint = hostIdentity.getCertFingerprintSha256();
    const auto began = Clock::now();
    auto selected = arbiter.connect(target);
    EXPECT_GE(Clock::now() - began, 190ms);
    EXPECT_LT(Clock::now() - began, 3s);
    ASSERT_TRUE(selected.channels.control);
    EXPECT_NE(selected.channels.control->transportKind(), TransportKind::LanTls);
    auto observed = std::make_shared<ObserveControl>(selected.channels.control, [](const auto&) {});
    selected.channels.control = observed;
    options.expected_fingerprint = target.expectedFingerprint;
    viewer.connect(std::move(options), std::move(selected.channels));
    ASSERT_TRUE(waitFor([&] { return connected == 2; }, 4s));
    EXPECT_EQ(wanAttempts.load(), 1u);
    EXPECT_EQ(wanAccepted.load(), 1u);
    EXPECT_EQ(observed->hellos.load(), 1u);
    viewer.disconnect();
    host.stop();
}

} // namespace
} // namespace lanremote
