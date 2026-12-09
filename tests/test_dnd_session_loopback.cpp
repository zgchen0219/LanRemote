#include "core/file_transfer.hpp"
#include "core/session_host.hpp"
#include "core/session_protocol.hpp"
#include "net/transport.hpp"
#include <sys/stat.h>
#include "core/session_viewer.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr DragPosition landing{7, 0.75, 0.125};
constexpr MouseEvent blockedMouse{landing.display_id, MouseEventKind::Move, 0.25f, 0.25f};

class TempHome {
public:
    TempHome()
        : path(fs::canonical(fs::temp_directory_path()) / ("lanremote-t017-" + generateRandomHex(12))) {
        if (const auto* home = std::getenv("HOME")) previous_ = home;
        fs::create_directories(path);
        ::setenv("HOME", path.c_str(), 1);
    }

    ~TempHome() {
        if (previous_) ::setenv("HOME", previous_->c_str(), 1);
        else ::unsetenv("HOME");
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }

    const fs::path path;

private:
    std::optional<std::string> previous_;
};

class MockCapture final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {{7, "Display", 800, 600, 1.0, true}}; }
    void start(std::uint32_t, unsigned, FrameCallback) override {}
    void stop() override {}
};

class MockInput final : public IInputInjector {
public:
    void injectMouse(const MouseEvent& event) override {
        std::lock_guard lock(mutex_);
        mouse_.push_back(event);
        ready_.notify_all();
    }
    void injectKey(const KeyEvent&) override {
        std::lock_guard lock(mutex_);
        ++keys_;
    }
    bool onlyPointerMoves() {
        std::lock_guard lock(mutex_);
        return keys_ == 0 && std::ranges::all_of(mouse_, [](const MouseEvent& event) {
            return event.event_kind == MouseEventKind::Move && event.button == MouseButton::None;
        });
    }
    void releaseAll() override {
        std::lock_guard lock(mutex_);
        ++releases_;
        ready_.notify_all();
    }
    bool waitForMouse(const MouseEvent& event) {
        std::unique_lock lock(mutex_);
        return ready_.wait_for(lock, 2s, [&] { return std::ranges::find(mouse_, event) != mouse_.end(); });
    }
    bool sawMouse(const MouseEvent& event) {
        std::lock_guard lock(mutex_);
        return std::ranges::find(mouse_, event) != mouse_.end();
    }
    unsigned releases() {
        std::lock_guard lock(mutex_);
        return releases_;
    }
private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::vector<MouseEvent> mouse_;
    unsigned releases_{};
    unsigned keys_{};
};

class MockDragDropBackend final : public IDragDropBackend {
public:
    std::string_view backendName() const noexcept override { return "macos"; }
    bool supportsOutboundDelivery() const noexcept override { return supported; }
    bool supportsReverseCapture() const noexcept override { return reverseSupported; }
    bool supportsTargetHint() const noexcept override { return true; }
    std::optional<DragTargetHint> probeDropTarget(std::uint32_t display, double, double) override {
        return DragTargetHint{{}, display, true, 0.1, 0.1, 0.75, 0.75, true, "Fixture window"};
    }

    void recordDragStart() override {
        std::lock_guard lock(mutex_);
        ++presses_;
    }

    std::vector<DraggedFileMeta> captureActiveDrag(std::uint32_t display, double x, double y) override {
        std::lock_guard lock(mutex_);
        reversePosition_ = {display, x, y};
        ++reverseCalls_;
        return reverseFiles;
    }

    std::tuple<unsigned, unsigned, DragPosition> reverseStats() {
        std::lock_guard lock(mutex_);
        return {presses_, reverseCalls_, reversePosition_};
    }

    DropDeliveryResult deliverDrop(std::uint32_t display, double x, double y,
                                   const std::vector<DraggedFileMeta>& files, std::stop_token stop) override {
        std::unique_lock lock(mutex_);
        position_ = {display, x, y};
        files_ = files;
        ++calls_;
        ready_.notify_all();
        const bool completed = ready_.wait(lock, stop, [&] { return released_; });
        stopped_ = !completed;
        ready_.notify_all();
        return {completed ? status_ : DropDeliveryStatus::Failed, {}};
    }

    bool waitForDelivery() {
        std::unique_lock lock(mutex_);
        return ready_.wait_for(lock, 4s, [&] { return calls_ != 0; });
    }

    bool waitForStop() {
        std::unique_lock lock(mutex_);
        return ready_.wait_for(lock, 2s, [&] { return stopped_; });
    }

    DragPosition position() {
        std::lock_guard lock(mutex_);
        return position_;
    }

    std::vector<DraggedFileMeta> files() {
        std::lock_guard lock(mutex_);
        return files_;
    }

    unsigned calls() {
        std::lock_guard lock(mutex_);
        return calls_;
    }

    void finish(DropDeliveryStatus status) {
        std::lock_guard lock(mutex_);
        status_ = status;
        released_ = true;
        ready_.notify_all();
    }

    bool supported{true};
    bool reverseSupported{};
    std::vector<DraggedFileMeta> reverseFiles;
private:
    std::mutex mutex_;
    std::condition_variable_any ready_;
    DragPosition position_{};
    std::vector<DraggedFileMeta> files_;
    unsigned calls_{};
    DropDeliveryStatus status_{};
    bool released_{};
    bool stopped_{};
    unsigned presses_{};
    unsigned reverseCalls_{};
    DragPosition reversePosition_{};
};

class DndSessionLoopback : public testing::Test {
protected:
    ViewerCallbacks callbacks() {
        ViewerCallbacks result;
        result.onConnected = [this](auto) {
            std::lock_guard lock(mutex);
            connected = true;
            ready.notify_all();
        };
        result.onTransferProgress = [this](FileTransferProgress progress) {
            if (progress.purpose != TransferPurpose::Default || progress.state != FileTransferState::Completed) return;
            std::lock_guard lock(mutex);
            completedDefault = progress.transfer_id;
            if (progress.incoming) receivedFiles.push_back(std::move(progress));
            ready.notify_all();
        };
        result.onRemoteFileList = [this](FileListResponse response) {
            std::lock_guard lock(mutex);
            remoteReplies.push_back(std::move(response));
            ready.notify_all();
        };
        result.onReverseOffer = [this](DragReverseOffer offer) {
            std::lock_guard lock(mutex);
            reverseOffer = std::move(offer);
            ready.notify_all();
        };
        result.onDragTargetHint = [this](DragTargetHint hint) {
            std::lock_guard lock(mutex);
            targetHints.push_back(std::move(hint));
            ready.notify_all();
        };
        result.onDragFeedback = [this](DragFeedback feedback) {
            std::lock_guard lock(mutex);
            ++feedbackEvents;
            if (feedback.result == DragResult::Pending) return;
            replies.push_back(std::move(feedback));
            ready.notify_all();
        };
        return result;
    }

    bool connect() {
        host.setDownloadDirectory(downloads);
        host.setDragDropBackend(&backend, [this](bool paused) {
            std::lock_guard lock(mutex);
            pauses.push_back(paused);
            ready.notify_all();
        });
        host.setOpenDropDirectory([this](fs::path path) {
            std::lock_guard lock(mutex);
            opened = std::move(path);
            ready.notify_all();
        });
        const auto pin = generatePin6();
        host.start(pin, "127.0.0.1", 0);
        ViewerOptions options;
        options.host = "127.0.0.1";
        options.port = host.port();
        options.pin = pin;
        options.expected_fingerprint = hostId.getCertFingerprintSha256();
        viewer.connect(std::move(options));
        std::unique_lock lock(mutex);
        return ready.wait_for(lock, 4s, [&] { return connected; });
    }

    std::string startDrop() {
        const auto drag = generateRandomHex(16);
        const auto item = generateRandomHex(16);
        const auto transfer = generateRandomHex(16);
        std::ofstream(home.path / "source.bin") << "data";
        EXPECT_TRUE(viewer.sendDragEnter({drag, {landing.display_id, 0.1, 0.1}, {{item, "原件.txt", 4}}}));
        EXPECT_TRUE(viewer.sendDragMove({drag, {landing.display_id, 0.25, 0.5}}));
        EXPECT_EQ(viewer.sendFile({home.path / "source.bin", "原件.txt", TransferPurpose::DndStaging,
                                  drag, item, transfer}), transfer);
        EXPECT_TRUE(viewer.sendDragDrop({drag, landing, {transfer}}));
        return drag;
    }

    std::optional<DragFeedback> waitForFeedback(std::chrono::seconds delay = 4s) {
        std::unique_lock lock(mutex);
        if (!ready.wait_for(lock, delay, [&] { return !replies.empty(); })) return {};
        return replies.front();
    }

    std::vector<bool> pauseHistory() {
        std::lock_guard lock(mutex);
        return pauses;
    }

    void TearDown() override {
        viewer.disconnect();
        host.stop();
    }

    TempHome home;
    const fs::path downloads = home.path / "downloads";
    TlsContext hostId{home.path / "host"};
    TlsContext viewerId{home.path / "viewer"};
    TrustStore hostTrust{home.path / "host"};
    TrustStore viewerTrust{home.path / "viewer"};
    MockCapture capture;
    MockInput input;
    MockDragDropBackend backend;
    std::mutex mutex;
    std::condition_variable ready;
    unsigned feedbackEvents{};
    std::vector<DragFeedback> replies;
    std::vector<DragTargetHint> targetHints;
    std::optional<DragReverseOffer> reverseOffer;
    std::optional<ReversePullResult> reverseResult;
    std::vector<bool> pauses;
    fs::path opened;
    std::string completedDefault;
    std::vector<FileTransferProgress> receivedFiles;
    std::vector<FileListResponse> remoteReplies;
    bool connected{};
    SessionHost host{capture, input, hostId, hostTrust};
    SessionViewer viewer{viewerId, viewerTrust, callbacks()};
};

TEST_F(DndSessionLoopback, ListsRemoteFilesAndDownloadsBatchWithoutAffectingHostPush) {
    namespace fs = std::filesystem;
    const auto source = home.path / "Desktop";
    const auto custom = home.path / "custom";
    const auto viewerDownloads = home.path / "viewer-downloads";
    fs::create_directories(source / "z-dir");
    fs::create_directories(source / "a-dir");
    std::vector<std::string> requested;
    // More than the ordinary 8-transfer window, exercising queued batch downloads.
    for (int i = 10; i < 22; ++i) {
        const auto path = source / ("sample-" + std::to_string(i));
        std::ofstream(path) << "fixture-" << i;
        requested.push_back(path.string());
    }
    fs::create_symlink(requested.front(), source / "link");
    ASSERT_EQ(::mkfifo((source / "named-pipe").c_str(), 0600), 0);
    viewer.setDownloadDirectory(viewerDownloads);
    ASSERT_TRUE(connect());
    ASSERT_TRUE(viewer.peerSupportsRemoteFilePull());
    const auto replyId = viewer.requestRemoteFileList("~/Desktop");
    ASSERT_FALSE(replyId.empty());
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 3s, [&] { return !remoteReplies.empty(); }));
        const auto& reply = remoteReplies.front();
        ASSERT_TRUE(host.hasActiveSession());
        ASSERT_TRUE(reply.ok);
        EXPECT_EQ(reply.req_id, replyId);
        EXPECT_EQ(reply.current_path, source.string());
        EXPECT_EQ(reply.parent_path, home.path.string());
        ASSERT_EQ(reply.entries.size(), 14u);
        EXPECT_TRUE(reply.entries[0].is_dir);
        EXPECT_EQ(reply.entries[0].name, "a-dir");
        EXPECT_EQ(reply.entries[1].name, "z-dir");
        EXPECT_EQ(reply.entries[2].path, requested.front());
        EXPECT_EQ(reply.entries.back().path, requested.back());
    }
    requested.push_back((source / "a-dir").string());
    requested.push_back((source / "missing").string());
    requested.push_back((source / "named-pipe").string());
    ASSERT_TRUE(viewer.requestRemoteDownload(requested, custom));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 12s, [&] { return receivedFiles.size() == 12 && remoteReplies.size() == 4; }));
    }
    std::vector<std::string> pushed;
    for (int i = 10; i < 22; ++i) {
        const auto name = "sample-" + std::to_string(i);
        pushed.push_back(host.sendFile(source / name, name));
    }
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 5s, [&] { return receivedFiles.size() == 24; }));
        for (const auto& progress : receivedFiles) {
            EXPECT_TRUE(progress.incoming);
            const auto saved = fs::path(progress.saved_path_or_error);
            const bool direct = std::ranges::find(pushed, progress.transfer_id) != pushed.end();
            EXPECT_EQ(saved.parent_path(), direct ? viewerDownloads : custom);
            EXPECT_TRUE(fs::is_regular_file(saved));
        }
        for (std::size_t i = 1; i < remoteReplies.size(); ++i) {
            EXPECT_FALSE(remoteReplies[i].ok);
            EXPECT_FALSE(remoteReplies[i].error.empty());
        }
    }
    const auto digest = [](const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
        return sha256Hex(bytes);
    };
    for (int i = 10; i < 22; ++i) {
        const auto name = "sample-" + std::to_string(i);
        const auto expected = digest(source / name);
        EXPECT_EQ(digest(custom / name), expected);
        EXPECT_EQ(digest(viewerDownloads / name), expected);
    }
    EXPECT_EQ(std::distance(fs::directory_iterator(custom), fs::directory_iterator{}), 12);
}

TEST_F(DndSessionLoopback, ViewerConnectsToLegacyPeerAndLeavesRemotePullDisabled) {
    TlsServer legacy(hostId, "127.0.0.1", 0);
    std::atomic<bool> sawInput{};
    std::jthread peer([&](std::stop_token stop) {
        try {
            const auto control = legacy.accept();
            if (!control->recvPacket(2s)) return;
            control->sendPacket(makeJsonPacket(MsgType::AuthChallenge, 0,
                {{"nonce_hex", generateRandomHex(16)}, {"salt_hex", generateRandomHex(16)}}));
            if (!control->recvPacket(2s)) return;
            auto auth = session::Json{{"ok", true}, {"session_id", generateRandomHex(16)}, {"bulk", true},
                {"app_version", "0.4.2"}, {"displays", session::Json::array({session::displayJson(capture.displays().front())})}};
            writeOfficeCapabilities(auth, {true, false, false, DndBackend::MacOS, true});
            control->sendPacket(makeJsonPacket(MsgType::AuthResult, 0, auth));
            auto media = legacy.accept();
            if (!media->recvPacket(2s)) return;
            auto bulk = legacy.accept();
            if (!bulk->recvPacket(2s)) return;
            while (!stop.stop_requested()) {
                const auto packet = control->recvPacket(200ms);
                if (!packet) continue;
                if (packet->header.type == MsgType::MouseEvent) {
                    sawInput = true;
                    ready.notify_all();
                }
            }
        } catch (const std::exception&) {
            // Closing the fixture releases any accept or receive in progress.
        }
    });
    const struct StopLegacy { TlsServer& server; ~StopLegacy() { server.stop(); } } stopLegacy{legacy};
    ViewerOptions options;
    options.host = "127.0.0.1";
    options.port = legacy.port();
    options.pin = generatePin6();
    options.expected_fingerprint = hostId.getCertFingerprintSha256();
    viewer.connect(std::move(options));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 4s, [&] { return connected; }));
    }
    EXPECT_FALSE(viewer.peerSupportsRemoteFilePull());
    EXPECT_TRUE(viewer.requestRemoteFileList().empty());
    EXPECT_FALSE(viewer.requestRemoteDownload({"/fixture/file.txt"}));
    viewer.sendMouseEvent(blockedMouse);
    {
        std::unique_lock lock(mutex);
        EXPECT_TRUE(ready.wait_for(lock, 2s, [&] { return sawInput.load(); }));
    }
    viewer.disconnect();
}

TEST_F(DndSessionLoopback, HoverMovesPointerAndDeliversHintSeparatelyFromFeedback) {
    ASSERT_TRUE(connect());
    const auto drag = generateRandomHex(16);
    const auto item = generateRandomHex(16);
    const auto display = landing.display_id;
    ASSERT_TRUE(viewer.sendDragEnter({drag, {display, 0.125, 0.25}, {{item, "fixture.bin", 4}}}));
    ASSERT_TRUE(input.waitForMouse({display, MouseEventKind::Move, 0.125f, 0.25f, MouseButton::None}));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return !targetHints.empty(); }));
        EXPECT_EQ(targetHints.front(), (DragTargetHint{drag, display, true, 0.1, 0.1, 0.75, 0.75, true, "Fixture window"}));
        EXPECT_EQ(feedbackEvents, 0u);
    }
    ASSERT_TRUE(viewer.sendDragMove({drag, {display, 0.25, 0.5}}));
    ASSERT_TRUE(input.waitForMouse({display, MouseEventKind::Move, 0.25f, 0.5f, MouseButton::None}));
    EXPECT_TRUE(input.onlyPointerMoves());
    EXPECT_EQ(backend.calls(), 0u);
    EXPECT_TRUE(viewer.sendDragLeave({drag, "left"}));
}

TEST_F(DndSessionLoopback, DeliversAtExactDropAndSuspendsInputWhileNativeBackendRuns) {
    ASSERT_TRUE(connect());
    EXPECT_TRUE(viewer.peerSupportsDragDrop());
    EXPECT_EQ(viewer.peerDragBackend(), DndBackend::MacOS);
    const auto drag = startDrop();
    ASSERT_TRUE(backend.waitForDelivery());
    EXPECT_EQ(backend.position(), landing);
    const auto files = backend.files();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].filename, "原件.txt");
    EXPECT_EQ(files[0].path.filename(), "原件.txt");
    EXPECT_EQ(files[0].size, 4u);
    EXPECT_EQ(pauseHistory(), (std::vector{true}));

    for (int i = 0; i < 8; ++i) {
        viewer.sendMouseEvent(blockedMouse);
        EXPECT_TRUE(viewer.sendDragMove({drag, {landing.display_id, 0.875, 0.75}}));
        std::this_thread::sleep_for(10ms);
    }
    backend.finish(DropDeliveryStatus::Delivered);
    const auto feedback = waitForFeedback();
    ASSERT_TRUE(feedback);
    EXPECT_EQ(feedback->drag_id, drag);
    EXPECT_EQ(feedback->result, DragResult::Delivered);
    EXPECT_TRUE(fs::exists(files[0].path));
    const MouseEvent after{landing.display_id, MouseEventKind::Move, 0.5f, 0.5f};
    viewer.sendMouseEvent(after);
    EXPECT_TRUE(input.waitForMouse(after));
    EXPECT_FALSE(input.sawMouse(blockedMouse));
    EXPECT_FALSE(input.sawMouse({landing.display_id, MouseEventKind::Move, 0.875f, 0.75f, MouseButton::None}));
    EXPECT_EQ(pauseHistory(), (std::vector{true, false}));
    EXPECT_GE(input.releases(), 2u);
    EXPECT_EQ(backend.calls(), 1u);
}

TEST_F(DndSessionLoopback, UnsupportedDropFallsBackAndCanOpenTheHostDirectory) {
    ASSERT_TRUE(connect());
    const auto drag = startDrop();
    ASSERT_TRUE(backend.waitForDelivery());
    backend.finish(DropDeliveryStatus::Unsupported);
    const auto feedback = waitForFeedback();
    ASSERT_TRUE(feedback);
    EXPECT_EQ(feedback->result, DragResult::FallbackDefault);
    ASSERT_EQ(feedback->saved_paths.size(), 1u);
    EXPECT_EQ(fs::path(feedback->saved_paths[0]), downloads / "原件.txt");
    EXPECT_EQ(fs::file_size(downloads / "原件.txt"), 4u);
    EXPECT_TRUE(viewer.openDropDirectory(generateRandomHex(16)));
    std::unique_lock lock(mutex);
    EXPECT_FALSE(ready.wait_for(lock, 100ms, [&] { return !opened.empty(); }));
    lock.unlock();
    EXPECT_TRUE(viewer.openDropDirectory(drag));
    lock.lock();
    ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return !opened.empty(); }));
    EXPECT_EQ(opened, downloads);
}

TEST_F(DndSessionLoopback, FailedDropFallsBackAndReleasesInput) {
    ASSERT_TRUE(connect());
    startDrop();
    ASSERT_TRUE(backend.waitForDelivery());
    backend.finish(DropDeliveryStatus::Failed);
    const auto feedback = waitForFeedback();
    ASSERT_TRUE(feedback);
    EXPECT_EQ(feedback->result, DragResult::FallbackDefault);
    EXPECT_TRUE(fs::exists(downloads / "原件.txt"));
    EXPECT_EQ(pauseHistory(), (std::vector{true, false}));
    EXPECT_GE(input.releases(), 2u);
}

TEST_F(DndSessionLoopback, FiveSecondWatchdogCancelsAndPromotesTheFile) {
    ASSERT_TRUE(connect());
    const auto started = std::chrono::steady_clock::now();
    startDrop();
    ASSERT_TRUE(backend.waitForDelivery());
    const auto feedback = waitForFeedback(7s);
    ASSERT_TRUE(feedback);
    EXPECT_EQ(feedback->result, DragResult::FallbackDefault);
    EXPECT_LT(std::chrono::steady_clock::now() - started, 6500ms);
    EXPECT_TRUE(backend.waitForStop());
    EXPECT_TRUE(fs::exists(downloads / "原件.txt"));
    EXPECT_EQ(pauseHistory(), (std::vector{true, false}));
}

TEST_F(DndSessionLoopback, DisconnectCancelsDeliveryAndPreservesVerifiedFile) {
    ASSERT_TRUE(connect());
    startDrop();
    ASSERT_TRUE(backend.waitForDelivery());
    viewer.disconnect();
    ASSERT_TRUE(backend.waitForStop());
    host.stop();
    EXPECT_EQ(pauseHistory(), (std::vector{true, false}));
    EXPECT_TRUE(fs::exists(downloads / "原件.txt"));
}

TEST_F(DndSessionLoopback, OrdinarySendStillSavesDirectlyToDownloads) {
    ASSERT_TRUE(connect());
    ASSERT_TRUE(viewer.peerSupportsDragDrop());
    const auto file = home.path / "ordinary.txt";
    std::ofstream(file) << "ordinary send";
    const auto transfer = viewer.sendFile(file);
    std::unique_lock lock(mutex);
    ASSERT_TRUE(ready.wait_for(lock, 4s, [&] { return completedDefault == transfer; }));
    lock.unlock();
    EXPECT_EQ(fs::file_size(downloads / file.filename()), 13u);
    EXPECT_EQ(backend.calls(), 0u);
    EXPECT_TRUE(pauseHistory().empty());
}

TEST_F(DndSessionLoopback, UnsupportedHostBackendDoesNotAdvertiseTargetedDrop) {
    backend.supported = false;
    ASSERT_TRUE(connect());
    EXPECT_FALSE(viewer.peerSupportsDragDrop());
    EXPECT_FALSE(viewer.sendDragEnter({generateRandomHex(16), landing, {{generateRandomHex(16), "file", 0}}}));
}

TEST_F(DndSessionLoopback, ReverseProbePullsVerifiedFileAndCanSaveToViewerDownloads) {
    const auto path = home.path / "本机文件.txt";
    std::ofstream(path) << "reverse payload";
    backend.reverseSupported = true;
    backend.reverseFiles = {{path, "本机文件.txt", 15}};
    const auto viewerDownloads = home.path / "viewer-downloads";
    viewer.setDownloadDirectory(viewerDownloads);
    ASSERT_TRUE(connect());
    ASSERT_TRUE(viewer.peerSupportsReverseDrag());

    viewer.sendMouseEvent({landing.display_id, MouseEventKind::ButtonDown, 0.5f, 0.5f, MouseButton::Left});
    const auto id = generateRandomHex(16);
    ASSERT_TRUE(viewer.probeReverseDrag({id, landing}));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return reverseOffer.has_value(); }));
        ASSERT_TRUE(reverseOffer->ok);
        ASSERT_EQ(reverseOffer->drag_id, id);
        ASSERT_EQ(reverseOffer->files.size(), 1u);
        EXPECT_EQ(reverseOffer->files.front().filename, "本机文件.txt");
    }
    const auto [presses, captures, position] = backend.reverseStats();
    EXPECT_EQ(presses, 1u);
    EXPECT_EQ(captures, 1u);
    EXPECT_EQ(position, landing);
    EXPECT_GE(input.releases(), 1u);
    EXPECT_FALSE(viewer.pullReverseDrag(generateRandomHex(16), [](auto) {}));

    ASSERT_TRUE(viewer.pullReverseDrag(id, [this](ReversePullResult result) {
        std::lock_guard lock(mutex);
        reverseResult = std::move(result);
        ready.notify_all();
    }));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 4s, [&] { return reverseResult.has_value(); }));
        ASSERT_TRUE(reverseResult->error.empty()) << reverseResult->error;
        ASSERT_EQ(reverseResult->paths.size(), 1u);
        const auto saved = reverseResult->paths.front();
        EXPECT_EQ(saved.parent_path().filename(), id);
        EXPECT_EQ(saved.filename(), path.filename());
        std::ifstream received(saved);
        const std::string bytes(std::istreambuf_iterator<char>(received), {});
        EXPECT_EQ(bytes, "reverse payload");
    }
    const auto saved = viewer.finishReverseDrag(id, true);
    ASSERT_TRUE(saved.saved_to_downloads) << saved.error;
    EXPECT_EQ(saved.paths, std::vector{viewerDownloads / path.filename()});
    EXPECT_TRUE(fs::exists(path));
    EXPECT_FALSE(viewer.pullReverseDrag(id, [](auto) {}));
}

TEST_F(DndSessionLoopback, EmptyReverseProbeNeverReleasesOrdinaryRemoteDrag) {
    backend.reverseSupported = true;
    ASSERT_TRUE(connect());
    const MouseEvent down{landing.display_id, MouseEventKind::ButtonDown, 0.5f, 0.5f, MouseButton::Left};
    viewer.sendMouseEvent(down);
    const auto id = generateRandomHex(16);
    ASSERT_TRUE(viewer.probeReverseDrag({id, landing}));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(ready.wait_for(lock, 2s, [&] { return reverseOffer.has_value(); }));
        EXPECT_EQ(reverseOffer->drag_id, id);
        EXPECT_FALSE(reverseOffer->ok);
        EXPECT_TRUE(reverseOffer->files.empty());
    }
    EXPECT_EQ(input.releases(), 0u);
    EXPECT_FALSE(viewer.pullReverseDrag(id, [](auto) {}));
    auto up = down;
    up.event_kind = MouseEventKind::ButtonUp;
    viewer.sendMouseEvent(up);
    EXPECT_TRUE(input.waitForMouse(up));
}

TEST_F(DndSessionLoopback, ReverseCapabilityRequiresSupportFromTheHostBackend) {
    ASSERT_TRUE(connect());
    EXPECT_FALSE(viewer.peerSupportsReverseDrag());
    EXPECT_FALSE(viewer.probeReverseDrag({generateRandomHex(16), landing}));
}

} // namespace
} // namespace lanremote
