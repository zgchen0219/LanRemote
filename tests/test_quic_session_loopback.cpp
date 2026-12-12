#include "clipboard_fixtures.hpp"
#include "core/file_transfer.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "core/session_viewer.hpp"
#include "net/connection_arbiter.hpp"
#include "net/quic_transport.hpp"
#include "net/wan_udp_mux.hpp"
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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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
    struct Config {
        std::chrono::microseconds delay{20ms};
        std::chrono::microseconds spacing{400us};
        double loss{0.02};
        std::size_t mtu{1200};
    };
    LossyLink(asio::io_context& io, udp::endpoint a, udp::endpoint b, Config config)
        : socket_(io, {a.protocol(), 0}), io_(io), left_(a), right_(b), config_(config), drop_(config.loss) {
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
                if (bytes > config_.mtu) ++oversize_;
                else if (drop_(random_)) ++lost_;
                else if (config_.delay == 0us && config_.spacing == 0us) send(std::span(wire_).first(bytes), direction);
                else {
                    auto timer = std::make_shared<asio::steady_timer>(io_);
                    auto packet = std::vector<std::uint8_t>(wire_.begin(), wire_.begin() + bytes);
                    due_[direction] = std::max(Clock::now() + config_.delay, due_[direction] + config_.spacing);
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
    Config config_;
    udp::endpoint source_;
    std::array<std::uint8_t, 2048> wire_{};
    std::array<Clock::time_point, 2> due_{};
    std::mt19937 random_{0x714};
    std::bernoulli_distribution drop_;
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

    template<class Run>
    void withLink(LossyLink::Config config, Run run) {
        asio::io_context io;
        WanUdpMux hostMux(io), viewerMux(io);
        LossyLink proxy(io, loopback(viewerMux), loopback(hostMux), config);
        std::promise<PreboundChannels> connected;
        auto future = connected.get_future();
        QuicEndpoint server(io, hostMux, hostIdentity, {
            [&](PreboundChannels channels) { connected.set_value(std::move(channels)); },
            [&](const auto&) { return std::optional{viewerIdentity.getCertFingerprintSha256()}; }
        });
        QuicEndpoint client(io, viewerMux, viewerIdentity);
        LoopThread loop(io);
        auto viewer = connectQuic(client, proxy.endpoint(), hostIdentity.getCertFingerprintSha256());
        ASSERT_TRUE(viewer.channels.media) << viewer.error;
        ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
        auto sender = future.get();
        run(sender, viewer.channels);
        sender.cancel();
        viewer.channels.cancel();
    }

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

TEST(WanFoundation, ReadyQuicDatagramsAreDrainedInBoundedBatches) {
    asio::io_context io;
    WanUdpMux receiver(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    udp::socket sender(io, udp::v4());
    unsigned count{};
    std::vector<unsigned> boundaries;
    receiver.setQuicHandler([&](const auto&, auto bytes) {
        ASSERT_EQ(bytes.size(), 2U);
        EXPECT_EQ(bytes[1], count++);
    }, [&] { boundaries.push_back(count); });
    for (unsigned i = 0; i < 70; ++i) {
        const std::array<std::uint8_t, 2> packet{0x40, static_cast<std::uint8_t>(i)};
        sender.send_to(asio::buffer(packet), loopback(receiver));
    }
    // Let kernel loopback netisr enqueue all 70 datagrams before starting the drain loop.
    std::this_thread::sleep_for(5ms);
    io.run_for(100ms);
    EXPECT_EQ(count, 70U);
    ASSERT_GE(boundaries.size(), 2U);
    EXPECT_LT(boundaries.size(), 10U);
    EXPECT_EQ(boundaries.back(), 70U);
    unsigned previous{};
    for (const auto boundary : boundaries) {
        const auto batch = boundary - previous;
        EXPECT_GT(batch, 0U);
        EXPECT_LE(batch, 64U);
        previous = boundary;
    }
}

TEST_F(QuicSessionLoopback, HighRttSustains60Fps) {
    withLink({50ms, 50us, 0, 1500}, [](auto& sender, auto& viewer) {
        constexpr unsigned count = 120;
        constexpr std::size_t bytes = 16 * 1024;
        const auto start = Clock::now();
        auto producer = std::async(std::launch::async, [&] {
            std::size_t peak{};
            for (unsigned i = 0; i < count; ++i) {
                std::this_thread::sleep_until(start + std::chrono::microseconds(i * 1000000 / 60));
                sender.media->sendPacket(makePacket(MsgType::VideoFrame, i, std::vector<std::uint8_t>(bytes)));
                peak = std::max(peak, sender.media->metrics().local_unsent_packets);
            }
            return peak;
        });
        unsigned received{};
        while (received < count && Clock::now() < start + 4s) {
            auto packet = viewer.media->recvPacket(1s);
            if (!packet) break;
            EXPECT_EQ(packet->header.seq_or_ts, received);
            EXPECT_EQ(packet->payload.size(), bytes);
            ++received;
        }
        const auto seconds = std::chrono::duration<double>(Clock::now() - start).count();
        if (received != count) sender.cancel();
        ASSERT_EQ(received, count);
        const auto peak = producer.get();
        const auto fps = received / seconds;
        std::cout << "100 ms RTT: " << received << " frames in " << seconds << " s, " << fps
                  << " FPS, peak local unsent " << peak << std::endl;
        EXPECT_GE(fps, 50.0);
        EXPECT_LE(peak, 2u);
    });
}

TEST_F(QuicSessionLoopback, EmptyLaneAllowsFrameLargerThanWatermark) {
    withLink({10ms, 50us, 0, 1500}, [](auto& sender, auto& viewer) {
        const auto bytes = sender.media->metrics().max_queued_bytes + 1024;
        ASSERT_TRUE(sender.media->trySendPacket(makePacket(MsgType::VideoFrame, 0,
            std::vector<std::uint8_t>(bytes, 42))));
        const auto packet = viewer.media->recvPacket(4s);
        ASSERT_TRUE(packet);
        EXPECT_EQ(packet->payload.size(), bytes);
    });
}

TEST_F(QuicSessionLoopback, LocalBackpressureKeepsControlResponsive) {
    withLink({20ms, 5ms, .02, 1200}, [](auto& sender, auto& viewer) {
        // Small frames exercise the local packet limit below the byte watermark.
        ASSERT_TRUE(sender.media->trySendPacket(makePacket(MsgType::VideoFrame, 0,
            std::vector<std::uint8_t>(16 * 1024))));
        unsigned blocked{};
        std::size_t peak{};
        for (unsigned i = 1; i <= 100; ++i) {
            if (!sender.media->trySendPacket(makePacket(MsgType::VideoFrame, i,
                    std::vector<std::uint8_t>(16 * 1024)))) ++blocked;
            peak = std::max(peak, sender.media->metrics().local_unsent_packets);
            std::this_thread::sleep_for(2ms);
        }
        EXPECT_GT(blocked, 0u);
        EXPECT_EQ(peak, 2u);
        EXPECT_GT(sender.media->metrics().local_unsent_bytes, 0u);
        const auto start = Clock::now();
        ASSERT_TRUE(sender.control->trySendPacket(makePacket(MsgType::Pong, 42, {})));
        auto pong = viewer.control->recvPacket(800ms);
        ASSERT_TRUE(pong);
        EXPECT_EQ(pong->header.type, MsgType::Pong);
        EXPECT_EQ(pong->header.seq_or_ts, 42u);
        EXPECT_LT(Clock::now() - start, 800ms);
    });
}

TEST_F(QuicSessionLoopback, SendsTenLargeMediaFramesInOrder) {
    constexpr std::uint32_t frameCount = 10;
    constexpr std::size_t frameBytes = 150 * 1024;
    asio::io_context io;
    WanUdpMux hostMux(io), viewerMux(io);
    std::promise<PreboundChannels> acceptedChannels;
    auto acceptedFuture = acceptedChannels.get_future();
    QuicEndpoint server(io, hostMux, hostIdentity, {
        [&](PreboundChannels channels) { acceptedChannels.set_value(std::move(channels)); },
        [&](const auto&) { return std::optional{viewerIdentity.getCertFingerprintSha256()}; }
    });
    QuicEndpoint client(io, viewerMux, viewerIdentity);
    LoopThread loop(io);
    auto connection = connectQuic(client, loopback(hostMux), hostIdentity.getCertFingerprintSha256());
    ASSERT_TRUE(connection.channels.media) << connection.error;
    ASSERT_EQ(acceptedFuture.wait_for(2s), std::future_status::ready);
    auto sender = acceptedFuture.get();
    ASSERT_TRUE(sender.media);
    EXPECT_GE(sender.media->metrics().max_queued_bytes, 256U * 1024);
    EXPECT_LE(sender.media->metrics().max_queued_bytes, 2U * 1024 * 1024);

    const auto deadline = Clock::now() + 5s;
    auto sent = std::async(std::launch::async, [&] {
        for (std::uint32_t i = 0; i < frameCount; ++i) {
            const EncodedVideoPacket frame{i * 16'667LL, i == 0, 2560, 1440, "h264",
                                           std::vector<std::uint8_t>(frameBytes, static_cast<std::uint8_t>(i))};
            sender.media->sendPacket(makePacket(MsgType::VideoFrame, i, encodeVideoFrame(frame)));
        }
    });
    std::vector<Packet> packets;
    packets.reserve(frameCount);
    while (packets.size() < frameCount && Clock::now() < deadline) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        auto packet = connection.channels.media->recvPacket(remaining);
        if (!packet) break;
        packets.push_back(std::move(*packet));
    }
    const auto status = sent.wait_until(deadline);
    sender.cancel(); // Unblock the producer before asserting if stream flow control stalls.
    connection.channels.cancel();
    ASSERT_EQ(status, std::future_status::ready);
    ASSERT_NO_THROW(sent.get());
    ASSERT_EQ(packets.size(), frameCount);
    for (std::uint32_t i = 0; i < frameCount; ++i) {
        EXPECT_EQ(packets[i].header.type, MsgType::VideoFrame);
        EXPECT_EQ(packets[i].header.seq_or_ts, i);
        const auto frame = decodeVideoFrame(packets[i].payload);
        EXPECT_EQ(frame.pts_us, i * 16'667LL);
        EXPECT_EQ(frame.is_keyframe, i == 0);
        EXPECT_EQ(frame.data.size(), frameBytes);
        EXPECT_TRUE(std::ranges::all_of(frame.data, [i](std::uint8_t byte) { return byte == i; }));
    }
}

TEST_F(QuicSessionLoopback, ThreeStreamsUnderLossyLinkNoControlBlocking) {
    asio::io_context io;
    WanUdpMux hostMux(io), viewerMux(io);
    ASSERT_NE(hostMux.localPortV6(), 0u);
    LossyLink proxy(io, loopback(viewerMux, true), loopback(hostMux, true), {});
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

    const auto syncs = [&](Clipboard& from, Clipboard& to, const ClipboardContent& content, auto& session) {
        from.write(content);
        session.clipboardChanged();
        return waitFor([&] {
            const auto received = to.read();
            return received && received->mime_type == content.mime_type && received->data == content.data;
        }, 8s);
    };
    const ClipboardContent first{std::string(clipboardTextMime), {'A'}};
    const ClipboardContent second{std::string(clipboardTextMime), {'B'}};
    ASSERT_TRUE(syncs(clipboardHost, clipboardViewer, first, host));
    ASSERT_TRUE(syncs(clipboardViewer, clipboardHost, second, viewer));
    ASSERT_TRUE(syncs(clipboardViewer, clipboardHost, first, viewer));

    ASSERT_TRUE(syncs(clipboardViewer, clipboardHost, test::largePng('v'), viewer));
    ASSERT_TRUE(syncs(clipboardHost, clipboardViewer, test::largePng('h'), host));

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

TEST(ConnectionArbiter, ReportsWanErrorAfterLanTlsTimeout) {
    TestDirectory dir;
    TlsContext viewer(dir.path / "viewer");
    asio::io_context io;
    asio::ip::tcp::acceptor stalled(io, {asio::ip::address_v4::loopback(), 0});
    ConnectionArbiter arbiter(viewer, [](const auto&, std::stop_token) -> PreboundChannels {
        throw std::runtime_error("TargetOffline");
    });
    ConnectionTarget target;
    target.lan = {{"127.0.0.1", stalled.local_endpoint().port(), true}};
    const auto began = Clock::now();
    try {
        static_cast<void>(arbiter.connect(target));
        FAIL() << "Expected both paths to fail";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "TargetOffline");
        EXPECT_GE(Clock::now() - began, 4s);
    }
}

#ifdef LANREMOTE_TEST_SIGNAL_SERVER
// Drive the real rendezvous state machine while controlling viewer packet delivery.
class ControlledSignal {
public:
    ControlledSignal(asio::io_context& io, signal::Fingerprint viewer, bool dropAux, bool dropDial)
        : io_(io), viewer_(viewer), dropAux_(dropAux), dropDial_(dropDial),
          main_(io, {asio::ip::address_v4::loopback(), 0}),
          aux_(io, {asio::ip::address_v4::loopback(), 0}) {}

    bool start() {
        if (!server_.open({"127.0.0.1", "::1", 0, 0, true})) return false;
        receive(main_);
        receive(aux_);
        return true;
    }

    SignalOptions options(signal::Fingerprint fingerprint) const {
        return {"127.0.0.1", {}, main_.local_endpoint().port(), aux_.local_endpoint().port(), fingerprint, key_};
    }

    SignalClient* viewerClient{};
    std::atomic<bool> sawKeepalive{};
    bool classifiedButUnacknowledged{};
    bool natRegisteredAtPunch{};
    unsigned viewerRegisters{};
    std::vector<Clock::time_point> dials;
    std::vector<unsigned> registrationsAtDial;

private:
    void receive(udp::socket& socket) {
        auto& lane = &socket == &main_ ? mainLane_ : auxLane_;
        socket.async_receive_from(asio::buffer(lane.bytes), lane.sender,
            [this, &socket, &lane](const asio::error_code& error, std::size_t size) {
                if (error) return;
                process(socket, lane.sender, std::span(lane.bytes).first(size));
                receive(socket);
            });
    }

    void process(udp::socket& socket, const udp::endpoint& source, std::span<const std::uint8_t> data) {
        using namespace signal;
        const auto now = static_cast<std::uint64_t>(std::time(nullptr));
        Message message;
        if (!decode(key_, data, now, message)) return;
        const bool viewer = message.sender == viewer_;
        const bool auxiliary = &socket == &aux_;
        if (viewer && message.op == Op::Dial) {
            dials.push_back(Clock::now());
            registrationsAtDial.push_back(viewerRegisters);
            if (dropDial_ && dials.size() == 1) return;
        }
        auto endpoint = toSignalEndpoint(source);
        if (viewer && auxiliary && message.op == Op::NatProbe) {
            if (dropAux_) return;
            endpoint.port = static_cast<std::uint16_t>(endpoint.port + (endpoint.port > 65526 ? -9 : 9));
        }
        const auto mono = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now().time_since_epoch()).count();
        auto replies = server_.process(endpoint, auxiliary, data, now, static_cast<std::uint64_t>(mono));
        auto delay = 0ms;
        if (viewer && auxiliary && message.op == Op::NatProbe) delay = 150ms;
        if (viewer && message.op == Op::Register) {
            ++viewerRegisters;
            if (!dropAux_ && viewerRegisters == 2) {
                const auto status = viewerClient->snapshot();
                classifiedButUnacknowledged = status.v4_online && !status.nat_registered &&
                    status.nat_type == NatType::Symmetric;
                delay = 250ms;
            }
            if (!dropAux_ && viewerRegisters == 3) {
                if (dropDial_) {
                    EXPECT_FALSE(viewerClient->snapshot().v4_online);
                    delay = 150ms;
                } else {
                    EXPECT_TRUE(viewerClient->snapshot().nat_registered);
                    sawKeepalive = true;
                }
            }
        }
        for (const auto& reply : replies) {
            if (!reply.destination) continue;
            const auto destination = auxiliary ? source : toUdpEndpoint(reply.destination);
            auto& sender = reply.auxiliary ? aux_ : main_;
            if (delay == 0ms) {
                sender.send_to(asio::buffer(reply.data.bytes.data(), reply.data.size), destination);
            } else {
                auto timer = std::make_shared<asio::steady_timer>(io_, delay);
                timer->async_wait([timer, &sender, destination, data = reply.data](const asio::error_code& error) {
                    if (!error) sender.send_to(asio::buffer(data.bytes.data(), data.size), destination);
                });
            }
        }
    }

    struct Lane {
        std::array<std::uint8_t, signal::maxDatagram> bytes{};
        udp::endpoint sender;
    };
    asio::io_context& io_;
    signal::Fingerprint viewer_;
    bool dropAux_;
    bool dropDial_;
    signal::Key key_{};
    signal::SignalServer server_{key_};
    udp::socket main_, aux_;
    Lane mainLane_, auxLane_;
};

void verifySignaledDial(bool dropAux, bool dropFirstDial) {
    TestDirectory dir;
    TlsContext hostIdentity(dir.path / "host"), viewerIdentity(dir.path / "viewer");
    signal::Fingerprint hostFp{}, viewerFp{};
    ASSERT_TRUE(signal::parseFingerprint(hostIdentity.getCertFingerprintSha256(), hostFp));
    ASSERT_TRUE(signal::parseFingerprint(viewerIdentity.getCertFingerprintSha256(), viewerFp));

    asio::io_context io;
    ControlledSignal rendezvous(io, viewerFp, dropAux, dropFirstDial);
    ASSERT_TRUE(rendezvous.start());
    WanUdpMux hostMux(io), viewerMux(io);
    SignalClient hostSignal(io, hostMux, rendezvous.options(hostFp));
    SignalClient viewerSignal(io, viewerMux, rendezvous.options(viewerFp));
    rendezvous.viewerClient = &viewerSignal;
    NatPuncher hostPuncher(io, hostMux, hostFp), viewerPuncher(io, viewerMux, viewerFp);
    std::optional<signal::PunchCommand> received;
    hostSignal.setCommandHandler([&](const auto& command) {
        received = command;
        rendezvous.natRegisteredAtPunch = viewerSignal.snapshot().nat_registered;
        EXPECT_EQ(hostSignal.snapshot().nat_type, signal::NatType::Cone);
        hostPuncher.start(command, hostSignal.snapshot().nat_type, [](const auto&) {});
    });
    PreboundChannels accepted;
    QuicEndpoint host(io, hostMux, hostIdentity,
        {[&](PreboundChannels channels) { accepted = std::move(channels); }, {}});
    QuicEndpoint viewer(io, viewerMux, viewerIdentity);
    asio::post(io, [&] { hostSignal.start(); });
    ConnectionArbiter arbiter(viewerIdentity, ConnectionArbiter::signaledQuic(io, viewerSignal, viewerPuncher, viewer));
    ConnectionTarget target;
    target.expectedFingerprint = hostIdentity.getCertFingerprintSha256();
    target.mode = ConnectionMode::WanOnly;
    const auto began = Clock::now();
    {
        LoopThread loop(io);
        auto selected = arbiter.connect(target);
        ASSERT_TRUE(selected.channels.control);
        EXPECT_EQ(selected.channels.control->transportKind(), TransportKind::WanQuicIpv4);
        selected.channels.cancel();
        if (!dropAux && !dropFirstDial) {
            EXPECT_TRUE(waitFor([&] { return rendezvous.sawKeepalive.load(); }, 17s));
        }
    }
    ASSERT_TRUE(received);
    ASSERT_EQ(rendezvous.dials.size(), dropFirstDial ? 2u : 1u);
    if (dropAux) {
        EXPECT_GE(rendezvous.dials.front() - began, 790ms);
        EXPECT_LT(rendezvous.dials.front() - began, 1500ms);
        EXPECT_EQ(received->nat, signal::NatType::Unknown);
        EXPECT_FALSE(rendezvous.natRegisteredAtPunch);
    } else {
        EXPECT_TRUE(rendezvous.classifiedButUnacknowledged);
        EXPECT_TRUE(rendezvous.natRegisteredAtPunch);
        EXPECT_GE(rendezvous.dials.front() - began, 380ms);
        EXPECT_EQ(received->nat, signal::NatType::Symmetric);
        const int port = viewerMux.localPortV4();
        EXPECT_EQ(received->stride, port > 65526 ? -9 : 9);
    }
    if (dropFirstDial) {
        EXPECT_GE(rendezvous.dials[1] - rendezvous.dials[0], 2100ms);
        EXPECT_GT(rendezvous.registrationsAtDial[1], rendezvous.registrationsAtDial[0]);
    }
}

TEST(ConnectionArbiter, WaitsForClassifiedNatAckAndRetainsItThroughKeepalive) {
    verifySignaledDial(false, false);
}

TEST(ConnectionArbiter, DialsWhenAuxiliaryNatProbeIsLost) {
    verifySignaledDial(true, false);
}

TEST(ConnectionArbiter, RegistersAgainAndRetriesLostDial) {
    verifySignaledDial(false, true);
}

TEST(ConnectionArbiter, FallsBackToEncryptedRelayWhenPunchBlocked) {
    TestDirectory dir;
    TlsContext hostIdentity(dir.path / "host"), viewerIdentity(dir.path / "viewer");
    TrustStore hostTrust(dir.path / "host"), viewerTrust(dir.path / "viewer");
    Capture capture;
    Input input;
    SessionHost host(capture, input, hostIdentity, hostTrust);
    const auto pin = generatePin6();
    host.setWanAccessPolicy(WanAccessPolicy::TrustedOrPin);
    host.start(pin, "127.0.0.1", 0);

    const signal::Key signalKey{};
    signal::SignalServer rendezvous(signalKey);
    ASSERT_TRUE(rendezvous.open({"127.0.0.1", "::1", 0, 0, true, 8000, 4}));
    std::jthread signaling([&](std::stop_token stop) {
        while (!stop.stop_requested() && rendezvous.serveOnce(10)) {}
    });

    signal::Fingerprint hostFp{}, viewerFp{};
    ASSERT_TRUE(signal::parseFingerprint(hostIdentity.getCertFingerprintSha256(), hostFp));
    ASSERT_TRUE(signal::parseFingerprint(viewerIdentity.getCertFingerprintSha256(), viewerFp));

    asio::io_context io;
    WanUdpMux hostMux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    WanUdpMux viewerMux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    SignalOptions hostOpts{"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), hostFp, signalKey};
    SignalOptions viewerOpts{"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), viewerFp, signalKey};
    SignalClient hostSignal(io, hostMux, hostOpts);
    SignalClient viewerSignal(io, viewerMux, viewerOpts);
    NatPuncher viewerPuncher(io, viewerMux, viewerFp);

    // Deliberately drop P2P punch commands on Host to simulate双端对称 NAT / blocked P2P,
    // while wiring the encrypted relay handler exactly like WanHostRuntime.
    hostSignal.setCommandHandler([](const auto&) {});
    hostSignal.setRelayHandler([&](const WanUdpMux::Endpoint& server, const signal::RelayGrant& grant) {
        if (grant.role != 2) return;
        const auto virtualPeer = hostMux.registerRelayRoute(server, grant.sessionId, grant.token, grant.maxKbps);
        hostMux.sendRelayBind(virtualPeer);
    });

    QuicEndpoint hostQuic(io, hostMux, hostIdentity, {
        [&](PreboundChannels channels) { host.acceptPreboundSession(std::move(channels)); },
        [](const QuicEndpoint::Endpoint&) { return std::optional<std::string>{""}; }
    });
    QuicEndpoint viewerQuic(io, viewerMux, viewerIdentity);
    asio::post(io, [&] { hostSignal.start(); });

    LoopThread loop(io);
    ASSERT_TRUE(waitFor([&] { return hostSignal.snapshot().v4_online; }, 3s));

    ConnectionArbiter arbiter(viewerIdentity,
        ConnectionArbiter::signaledQuic(io, viewerSignal, viewerPuncher, viewerQuic));
    ConnectionTarget target;
    target.expectedFingerprint = hostIdentity.getCertFingerprintSha256();
    target.mode = ConnectionMode::WanOnly;

    auto selected = arbiter.connect(target);
    ASSERT_TRUE(selected.channels.control);
    EXPECT_EQ(selected.channels.control->transportKind(), TransportKind::WanQuicRelay);
    EXPECT_EQ(selected.channels.control->remoteEndpoint(), "wan-relay");
    EXPECT_EQ(selected.channels.media->metrics().relay_max_kbps, 8000u);

    std::atomic<unsigned> connected{};
    std::atomic<unsigned> frames{};
    ViewerCallbacks callbacks;
    callbacks.onConnected = [&](const auto&) { ++connected; };
    callbacks.onFrame = [&](RawVideoFrame) { ++frames; };
    SessionViewer viewer(viewerIdentity, viewerTrust, std::move(callbacks));
    ViewerOptions options;
    options.pin = pin;
    options.host = selected.channels.control->remoteEndpoint();
    options.expected_fingerprint = target.expectedFingerprint;
    viewer.connect(std::move(options), std::move(selected.channels));
    ASSERT_TRUE(waitFor([&] { return connected == 1 && frames >= 1; }, 6s));

    viewer.disconnect();
    host.stop();
}

TEST(ConnectionArbiter, ReportsRelayDisabledWhenP2PBlockedAndRelayOff) {
    TestDirectory dir;
    TlsContext hostIdentity(dir.path / "host"), viewerIdentity(dir.path / "viewer");
    const signal::Key signalKey{};
    signal::SignalServer rendezvous(signalKey);
    ASSERT_TRUE(rendezvous.open({"127.0.0.1", "::1", 0, 0, true, 0, 0}));
    std::jthread signaling([&](std::stop_token stop) {
        while (!stop.stop_requested() && rendezvous.serveOnce(10)) {}
    });

    signal::Fingerprint hostFp{}, viewerFp{};
    ASSERT_TRUE(signal::parseFingerprint(hostIdentity.getCertFingerprintSha256(), hostFp));
    ASSERT_TRUE(signal::parseFingerprint(viewerIdentity.getCertFingerprintSha256(), viewerFp));

    asio::io_context io;
    WanUdpMux hostMux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    WanUdpMux viewerMux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    SignalClient hostSignal(io, hostMux, {"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), hostFp, signalKey});
    SignalClient viewerSignal(io, viewerMux, {"127.0.0.1", {}, rendezvous.port(), rendezvous.auxPort(), viewerFp, signalKey});
    NatPuncher viewerPuncher(io, viewerMux, viewerFp);
    QuicEndpoint viewerQuic(io, viewerMux, viewerIdentity);
    hostSignal.setCommandHandler([](const auto&) {});
    asio::post(io, [&] { hostSignal.start(); });

    LoopThread loop(io);
    ASSERT_TRUE(waitFor([&] { return hostSignal.snapshot().v4_online; }, 3s));

    ConnectionArbiter arbiter(viewerIdentity,
        ConnectionArbiter::signaledQuic(io, viewerSignal, viewerPuncher, viewerQuic));
    ConnectionTarget target;
    target.expectedFingerprint = hostIdentity.getCertFingerprintSha256();
    target.mode = ConnectionMode::WanOnly;
    try {
        static_cast<void>(arbiter.connect(target));
        FAIL() << "Expected RelayDisabled failure";
    } catch (const std::runtime_error& error) {
        EXPECT_STREQ(error.what(), "RelayDisabled");
    }
}
#endif

} // namespace
} // namespace lanremote
