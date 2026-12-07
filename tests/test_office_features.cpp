#include "core/clipboard_sync.hpp"
#include "core/file_transfer.hpp"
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

ClipboardContent pngImage() {
    // 1 x 1 RGBA PNG.
    return {std::string(clipboardPngMime),
        {137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,8,6,0,0,0,31,21,196,137,
         0,0,0,13,73,68,65,84,120,156,99,248,207,192,240,31,0,5,0,1,255,137,153,61,29,0,0,0,0,73,69,78,68,174,66,96,130}};
}

ClipboardContent largePng() {
    // Add a valid ancillary tEXt chunk before IEND, keeping this fixture dependency-free.
    auto png = pngImage();
    std::vector<std::uint8_t> text(400 * 1024 - png.data.size() - 12, 'x');
    const std::array<std::uint8_t, 5> keyword{'N', 'o', 't', 'e', 0};
    std::ranges::copy(keyword, text.begin());
    std::vector<std::uint8_t> chunk;
    const auto appendWord = [&](std::uint32_t value) {
        for (const unsigned shift : {24u, 16u, 8u, 0u}) {
            chunk.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    };
    appendWord(static_cast<std::uint32_t>(text.size()));
    chunk.insert(chunk.end(), {'t', 'E', 'X', 't'});
    chunk.insert(chunk.end(), text.begin(), text.end());
    std::uint32_t crc = 0xffffffffu;
    for (std::size_t i = 4; i < chunk.size(); ++i) {
        crc ^= chunk[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xedb88320u : 0u);
        }
    }
    appendWord(~crc);
    png.data.insert(png.data.end() - 12, chunk.begin(), chunk.end());
    return png;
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
