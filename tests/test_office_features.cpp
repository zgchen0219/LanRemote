#include "clipboard_fixtures.hpp"
#include "core/clipboard_sync.hpp"
#include "core/file_transfer.hpp"
#include "core/office_channels.hpp"
#include "core/session_host.hpp"
#include "core/session_viewer.hpp"
#include "net/tls_context.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"

#include <algorithm>
#include <condition_variable>
#include <iterator>
#include <map>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <thread>

#include <gtest/gtest.h>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using test::largePng;
using test::pngImage;

class Clipboard final : public IClipboard {
public:
    std::optional<ClipboardContent> read() const override {
        std::lock_guard lock(mutex_);
        return content_;
    }

    void write(const ClipboardContent& content) override {
        std::unique_lock lock(mutex_);
        content_ = content;
        ++writes_;
        changed_.notify_all();
        if (pause_) {
            changed_.wait_for(lock, 4s, [this] { return !pause_; });
        }
    }

    void copy(ClipboardContent content) {
        std::lock_guard lock(mutex_);
        content_ = std::move(content);
    }

    bool waitForWrites(unsigned count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 4s, [&] { return writes_ >= count; });
    }

    void pauseWrites(bool pause) {
        {
            std::lock_guard lock(mutex_);
            pause_ = pause;
        }
        changed_.notify_all();
    }

    unsigned writes() const {
        std::lock_guard lock(mutex_);
        return writes_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<ClipboardContent> content_;
    unsigned writes_{};
    bool pause_{};
};

ClipboardContent utf8Text() {
    const std::string text = "跨平台剪贴板 — résumé";
    return {std::string(clipboardTextMime), {text.begin(), text.end()}};
}

TEST(OfficeClipboard, AllowsRecopyingPreviouslyReceivedContentAfterLocalChange) {
    Clipboard left, right;
    const ClipboardContent a{std::string(clipboardTextMime), {'A'}};
    const ClipboardContent b{std::string(clipboardTextMime), {'B'}};
    unsigned outbound{};
    ClipboardSync* rightSync{};
    ClipboardSync leftSync(left, [&](ChannelType, Packet packet) {
        ++outbound;
        EXPECT_TRUE(rightSync->receive(packet.payload));
        return true;
    });
    ClipboardSync peer(right, [&](ChannelType, Packet packet) {
        EXPECT_TRUE(leftSync.receive(packet.payload));
        return true;
    });
    rightSync = &peer;
    right.copy(a);
    ASSERT_TRUE(peer.publish());
    ASSERT_TRUE(leftSync.publish());
    EXPECT_EQ(outbound, 0u);
    left.copy(b);
    ASSERT_TRUE(leftSync.publish());
    EXPECT_EQ(right.read()->data, b.data);
    left.copy(a);
    ASSERT_TRUE(leftSync.publish());
    EXPECT_EQ(right.read()->data, a.data);
    ASSERT_TRUE(leftSync.publish());
    EXPECT_EQ(outbound, 2u);
    ASSERT_TRUE(peer.publish());
    EXPECT_EQ(left.writes(), 1u);
    EXPECT_EQ(right.writes(), 2u);
}

TEST(OfficeClipboard, ReenablingAllowsRepublishingCopiedContent) {
    Clipboard clipboard;
    unsigned sent{};
    ClipboardSync sync(clipboard, [&](ChannelType, Packet) { ++sent; return true; });
    clipboard.copy(utf8Text());
    ASSERT_TRUE(sync.publish());
    sync.setEnabled(false);
    clipboard.copy(pngImage());
    clipboard.copy(utf8Text());
    ASSERT_TRUE(sync.publish());
    EXPECT_EQ(sent, 1u);
    sync.setEnabled(true);
    ASSERT_TRUE(sync.publish());
    EXPECT_EQ(sent, 2u);
}

TEST(OfficeClipboard, RoundTripsTextAndImageWithoutEchoAndValidatesPayload) {
    Clipboard left;
    Clipboard right;
    std::vector<std::pair<ChannelType, Packet>> sentLeft;
    std::vector<std::pair<ChannelType, Packet>> sentRight;
    ClipboardSync a(left, [&](ChannelType lane, Packet packet) {
        sentLeft.emplace_back(lane, std::move(packet));
        return true;
    });
    ClipboardSync b(right, [&](ChannelType lane, Packet packet) {
        sentRight.emplace_back(lane, std::move(packet));
        return true;
    });

    const auto text = utf8Text();
    left.copy(text);
    EXPECT_TRUE(a.publish());
    ASSERT_EQ(sentLeft.size(), 1u);
    EXPECT_EQ(sentLeft.front().first, ChannelType::Control);
    EXPECT_TRUE(b.receive(sentLeft.front().second.payload));
    EXPECT_TRUE(b.publish());
    EXPECT_TRUE(sentRight.empty());
    EXPECT_FALSE(a.receive(sentLeft.front().second.payload));
    EXPECT_FALSE(b.receive(sentLeft.front().second.payload));
    ASSERT_TRUE(right.read());
    EXPECT_EQ(right.read()->data, text.data);
    EXPECT_EQ(right.writes(), 1u);

    const auto image = pngImage();
    right.copy(image);
    EXPECT_TRUE(b.publish());
    ASSERT_EQ(sentRight.size(), 1u);
    EXPECT_TRUE(a.receive(sentRight.front().second.payload));
    EXPECT_TRUE(a.publish());
    EXPECT_EQ(sentLeft.size(), 1u);
    EXPECT_EQ(left.writes(), 1u);
    ASSERT_TRUE(left.read());
    EXPECT_EQ(left.read()->mime_type, clipboardPngMime);
    EXPECT_EQ(left.read()->data, image.data);

    auto corrupt = sentLeft.front().second.payload;
    corrupt.back() ^= 1;
    EXPECT_FALSE(b.receive(corrupt));
    EXPECT_EQ(right.writes(), 1u);
    EXPECT_THROW(decodeClipboardSync(std::vector<std::uint8_t>(maxPayloadSize + 1)), std::invalid_argument);
    auto invalidLength = corrupt;
    invalidLength.front() = 127;
    EXPECT_THROW(decodeClipboardSync(invalidLength), std::invalid_argument);

    right.copy(largePng());
    EXPECT_TRUE(b.publish());
    ASSERT_EQ(sentRight.size(), 2u);
    EXPECT_EQ(sentRight.back().first, ChannelType::Bulk);
}

struct TempTree {
    TempTree() : path(std::filesystem::temp_directory_path() / ("lanremote-office-" + generateRandomHex(10))) {
        std::filesystem::create_directory(path);
    }
    ~TempTree() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

class Capture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{1, "Test display", 640, 360, 1, true}}; }
    void start(std::uint32_t, unsigned, FrameCallback) override {}
    void stop() override {}
};

class Input final : public IInputInjector {
public:
    void injectMouse(const MouseEvent& event) override {
        {
            std::lock_guard lock(mutex_);
            received_ = event;
        }
        changed_.notify_all();
    }
    void injectKey(const KeyEvent&) override {}
    bool waitFor(const MouseEvent& event) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 1s, [&] { return received_ == event; });
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<MouseEvent> received_;
};

class Transfers {
public:
    void observe(FileTransferProgress progress) {
        std::unique_lock lock(mutex_);
        if (pauseRequested_ && !midChunk_ && progress.state == FileTransferState::Transferring &&
            progress.bytes_transferred > 0 && progress.bytes_transferred < progress.total_bytes) {
            midChunk_ = true;
            changed_.notify_all();
            changed_.wait_for(lock, 4s, [&] { return !pauseRequested_; });
        }
        if (progress.state == FileTransferState::Completed || progress.state == FileTransferState::Cancelled ||
            progress.state == FileTransferState::Failed) {
            terminals_[progress.transfer_id] = std::move(progress);
            changed_.notify_all();
        }
    }

    void pauseFirstChunk() {
        std::lock_guard lock(mutex_);
        pauseRequested_ = true;
    }

    bool awaitChunk() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 3s, [&] { return midChunk_; });
    }

    void resume() {
        {
            std::lock_guard lock(mutex_);
            pauseRequested_ = false;
        }
        changed_.notify_all();
    }

    std::optional<FileTransferProgress> awaitFinal(const std::string& id) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 8s, [&] { return terminals_.contains(id); })) {
            return std::nullopt;
        }
        return terminals_.at(id);
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::string, FileTransferProgress> terminals_;
    bool pauseRequested_{};
    bool midChunk_{};
};

class OfficeSession : public ::testing::Test {
protected:
    OfficeSession() : viewer(viewerIdentity, viewerTrust, callbacks()) {}

    ViewerCallbacks callbacks() {
        ViewerCallbacks events;
        events.onConnected = [this](std::vector<DisplayInfo>) {
            {
                std::lock_guard lock(mutex);
                connected = true;
            }
            ready.notify_all();
        };
        events.onDisconnected = [this](std::string reason) {
            {
                std::lock_guard lock(mutex);
                disconnectReason = std::move(reason);
            }
            ready.notify_all();
        };
        events.onStats = [this](ViewerStats stats) {
            if (stats.rtt_ms > 0) {
                {
                    std::lock_guard lock(mutex);
                    pong = stats.rtt_ms;
                }
                ready.notify_all();
            }
        };
        events.onTransferProgress = [this](FileTransferProgress progress) {
            viewerTransfers.observe(std::move(progress));
        };
        return events;
    }

    void SetUp() override {
        host.setClipboard(&hostClipboard);
        host.setDownloadDirectory(tree.path / "host-downloads");
        host.setFileTransferProgress([this](FileTransferProgress progress) { hostTransfers.observe(std::move(progress)); });
        host.start("821935", "127.0.0.1", 0);
        viewer.setClipboard(&viewerClipboard);
        viewer.setDownloadDirectory(tree.path / "viewer-downloads");
    }

    bool connect() {
        ViewerOptions options;
        options.host = "127.0.0.1";
        options.port = host.port();
        options.pin = "821935";
        options.expected_fingerprint = hostIdentity.getCertFingerprintSha256();
        viewer.connect(std::move(options));
        std::unique_lock lock(mutex);
        ready.wait_for(lock, 5s, [&] { return connected || !disconnectReason.empty(); });
        return connected;
    }

    bool awaitPing() {
        std::unique_lock lock(mutex);
        return ready.wait_for(lock, 3s, [&] { return pong > 0; });
    }

    void TearDown() override {
        hostTransfers.resume();
        hostClipboard.pauseWrites(false);
        viewer.disconnect();
        host.stop();
    }

    TempTree tree;
    TlsContext hostIdentity{tree.path / "host-identity"};
    TlsContext viewerIdentity{tree.path / "viewer-identity"};
    TrustStore hostTrust{tree.path / "host-identity"};
    TrustStore viewerTrust{tree.path / "viewer-identity"};
    Capture capture;
    Input input;
    Clipboard hostClipboard;
    Clipboard viewerClipboard;
    Transfers hostTransfers;
    Transfers viewerTransfers;
    std::mutex mutex;
    std::condition_variable ready;
    std::string disconnectReason;
    bool connected{};
    double pong{};
    SessionHost host{capture, input, hostIdentity, hostTrust};
    SessionViewer viewer;
};

class ClipboardTestChannel final : public IChannel {
public:
    void sendPacket(const Packet& packet) override { trySendPacket(packet); }
    std::optional<Packet> recvPacket() override { return recvPacket(0ms); }
    std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) override {
        std::unique_lock lock(mutex_);
        if (!received_.wait_for(lock, timeout, [this] { return packet_.has_value(); })) return {};
        return std::exchange(packet_, {});
    }
    bool trySendPacket(Packet packet, std::size_t = 32) override {
        std::lock_guard lock(mutex_);
        packet_ = std::move(packet);
        received_.notify_one();
        return true;
    }
    void startAsync(PacketHandler, CloseHandler) override {}
    const std::string& getPeerFingerprintSha256() const noexcept override { return fingerprint_; }
    std::string protocolVersion() override { return "test"; }
    TransportKind transportKind() const noexcept override { return TransportKind::LanTls; }
    TransportMetrics metrics() const override { return {}; }
    std::string remoteEndpoint() const noexcept override { return {}; }
    void close() override {}
    void cancel() noexcept override {}

private:
    std::mutex mutex_;
    std::condition_variable received_;
    std::optional<Packet> packet_;
    std::string fingerprint_;
};

TEST_F(OfficeSession, LargeClipboardWaitsForBulkAttachInsteadOfDropping) {
    auto control = std::make_shared<ClipboardTestChannel>();
    auto bulk = std::make_shared<ClipboardTestChannel>();
    auto office = std::make_shared<OfficeChannels>(control,
        OfficeOptions{.clipboard = &hostClipboard, .download_directory = tree.path, .on_transfer = {}, .expect_bulk = true});
    const auto image = largePng();
    hostClipboard.copy(image);
    office->publishClipboard();
    EXPECT_FALSE(control->recvPacket(100ms));
    ASSERT_TRUE(office->attachBulk(bulk));
    const auto packet = bulk->recvPacket(2s);
    ASSERT_TRUE(packet);
    ASSERT_EQ(packet->header.type, MsgType::ClipboardSync);
    EXPECT_TRUE(decodeClipboardSync(packet->payload).data == image.data);
}

TEST_F(OfficeSession, BulkUnavailableStopsClipboardRetryCleanly) {
    auto control = std::make_shared<ClipboardTestChannel>();
    auto office = std::make_shared<OfficeChannels>(control,
        OfficeOptions{.clipboard = &hostClipboard, .download_directory = tree.path, .on_transfer = {}, .expect_bulk = true});
    const auto image = largePng();
    hostClipboard.copy(image);
    office->publishClipboard();
    EXPECT_FALSE(control->recvPacket(100ms));
    office->markBulkUnavailable();
    // Attaching later must not resurrect the abandoned selection.
    EXPECT_FALSE(control->recvPacket(100ms));
    auto bulk = std::make_shared<ClipboardTestChannel>();
    ASSERT_TRUE(office->attachBulk(bulk));
    EXPECT_FALSE(bulk->recvPacket(100ms));
    const auto start = std::chrono::steady_clock::now();
    office->close();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
}

TEST_F(OfficeSession, ClipboardUsesControlAndBulkAndCanBeDisabled) {
    ASSERT_TRUE(connect());
#if defined(__APPLE__)
    EXPECT_EQ(viewer.remoteOs(), OsType::MacOS);
#elif defined(__linux__)
    EXPECT_EQ(viewer.remoteOs(), OsType::Linux);
#endif
    const auto text = utf8Text();
    viewerClipboard.copy(text);
    viewer.clipboardChanged();
    ASSERT_TRUE(hostClipboard.waitForWrites(1));
    ASSERT_TRUE(hostClipboard.read());
    EXPECT_EQ(hostClipboard.read()->data, text.data);
    host.clipboardChanged(); // Simulate the OS echo of the write.
    const auto image = pngImage();
    hostClipboard.copy(image);
    host.clipboardChanged();
    ASSERT_TRUE(viewerClipboard.waitForWrites(1));
    ASSERT_TRUE(viewerClipboard.read());
    EXPECT_EQ(viewerClipboard.read()->data, image.data);
    viewer.clipboardChanged();

    const auto large = largePng();
    ASSERT_EQ(large.data.size(), 400u * 1024);
    viewerClipboard.copy(large);
    viewer.clipboardChanged();
    ASSERT_TRUE(hostClipboard.waitForWrites(2));
    ASSERT_TRUE(hostClipboard.read());
    EXPECT_EQ(hostClipboard.read()->data, large.data);
    ASSERT_TRUE(awaitPing());

    viewer.setClipboardEnabled(false);
    hostClipboard.copy(text);
    host.clipboardChanged();
    viewerClipboard.copy(image);
    viewer.clipboardChanged();
    std::this_thread::sleep_for(150ms);
    EXPECT_EQ(hostClipboard.writes(), 2u);
    EXPECT_EQ(viewerClipboard.writes(), 1u);
}

std::vector<std::uint8_t> readFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

TEST_F(OfficeSession, FileTransferChecksShaAndNameWhileInputRemainsResponsive) {
    ASSERT_TRUE(connect());
    const auto source = tree.path / "random-source.bin";
    std::vector<std::uint8_t> random(4 * 1024 * 1024);
    ASSERT_EQ(RAND_bytes(random.data(), static_cast<int>(random.size())), 1);
    {
        std::ofstream file(source, std::ios::binary);
        file.write(reinterpret_cast<const char*>(random.data()), static_cast<std::streamsize>(random.size()));
        ASSERT_TRUE(file.good());
    }

    hostTransfers.pauseFirstChunk();
    const auto firstId = viewer.sendFile(source, "../../escape/../../demo.txt");
    const bool bulkPaused = hostTransfers.awaitChunk();
    const MouseEvent move{1, MouseEventKind::Move, .25f, .75f, MouseButton::None, 0, 0, false};
    viewer.sendMouseEvent(move);
    const bool didReceiveInput = input.waitFor(move);
    hostTransfers.resume();
    EXPECT_TRUE(bulkPaused);
    EXPECT_TRUE(didReceiveInput);

    const auto first = hostTransfers.awaitFinal(firstId);
    ASSERT_TRUE(first);
    ASSERT_EQ(first->state, FileTransferState::Completed) << first->saved_path_or_error;
    const auto expectedPath = tree.path / "host-downloads/demo.txt";
    EXPECT_EQ(std::filesystem::path(first->saved_path_or_error), expectedPath);
    EXPECT_EQ(sha256Hex(readFile(expectedPath)), sha256Hex(random));
    EXPECT_FALSE(std::filesystem::exists(tree.path / "escape"));

    const auto secondId = viewer.sendFile(source, "demo.txt");
    const auto second = hostTransfers.awaitFinal(secondId);
    ASSERT_TRUE(second);
    ASSERT_EQ(second->state, FileTransferState::Completed) << second->saved_path_or_error;
    const auto duplicate = tree.path / "host-downloads/demo (1).txt";
    EXPECT_EQ(std::filesystem::path(second->saved_path_or_error), duplicate);
    EXPECT_EQ(sha256Hex(readFile(duplicate)), sha256Hex(random));
    EXPECT_EQ(sha256Hex(readFile(expectedPath)), sha256Hex(random));

    const auto reverseId = host.sendFile(expectedPath, "reply.bin");
    const auto reverse = viewerTransfers.awaitFinal(reverseId);
    ASSERT_TRUE(reverse);
    ASSERT_EQ(reverse->state, FileTransferState::Completed) << reverse->saved_path_or_error;
    EXPECT_EQ(sha256Hex(readFile(tree.path / "viewer-downloads/reply.bin")), sha256Hex(random));
}

TEST_F(OfficeSession, BulkRejectsWrongSessionIdAndDifferentClientCertificate) {
    const auto hostFp = hostIdentity.getCertFingerprintSha256();
    const auto clientFp = viewerIdentity.getCertFingerprintSha256();
    TlsClient client(viewerIdentity);
    auto control = client.connect("127.0.0.1", host.port(), hostFp);
    control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "control"}, {"device_name", "Office test"}}));
    auto packet = control->recvPacket(2s);
    ASSERT_TRUE(packet);
    ASSERT_EQ(packet->header.type, MsgType::AuthChallenge);
    const auto nonce = decodeJson(*packet).at("nonce_hex").get<std::string>();
    control->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"client_fingerprint", clientFp}, {"hmac_hex", computeAuthHmac("821935", nonce, hostFp, clientFp)}}));
    packet = control->recvPacket(2s);
    ASSERT_TRUE(packet);
    ASSERT_EQ(packet->header.type, MsgType::AuthResult);
    const auto auth = decodeJson(*packet);
    ASSERT_TRUE(auth.at("ok").get<bool>());
    const auto id = auth.at("session_id").get<std::string>();
    const auto rejected = [&](TlsClient& connector, const std::string& session) {
        auto bulk = connector.connect("127.0.0.1", host.port(), hostFp);
        bulk->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, {{"channel", "bulk"}, {"session_id", session}}));
        try {
            return !bulk->recvPacket(1s);
        } catch (const std::system_error& error) {
            return error.code() != std::errc::timed_out;
        }
    };
    EXPECT_TRUE(rejected(client, "invalid_id"));
    const TlsContext differentIdentity(tree.path / "different");
    TlsClient differentClient(differentIdentity);
    EXPECT_TRUE(rejected(differentClient, id));

    auto bulk = client.connect("127.0.0.1", host.port(), hostFp);
    bulk->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, {{"channel", "bulk"}, {"session_id", id}}));
    hostClipboard.pauseWrites(true);
    auto large = largePng();
    const auto digest = sha256Hex(large.data);
    bulk->sendPacket(makePacket(MsgType::ClipboardSync, 0,
        encodeClipboardSync({"test-origin", digest, std::move(large.mime_type), std::move(large.data)})));
    const auto writing = hostClipboard.waitForWrites(1);
    const auto timestamp = encodeHeartbeat(12345);
    control->sendPacket(makePacket(MsgType::Ping, 42, {timestamp.begin(), timestamp.end()}));
    const auto pong = control->recvPacket(1s);
    hostClipboard.pauseWrites(false);
    EXPECT_TRUE(writing);
    ASSERT_TRUE(pong);
    EXPECT_EQ(pong->header.type, MsgType::Pong);
    EXPECT_EQ(pong->header.seq_or_ts, 42u);
    EXPECT_EQ(decodeHeartbeat(pong->payload), 12345u);
}

} // namespace
} // namespace lanremote
