#include "core/office_channels.hpp"
#include "core/staging_store.hpp"
#include "core/wayland_support.hpp"
#include "core/keycode_map.hpp"
#include "net/channel.hpp"
#include "platform/interfaces.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace lanremote {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
const std::string drag(32, 'd');
const std::string firstItem(32, 'a');
const std::string secondItem(32, 'b');
const std::string firstTransfer(32, '1');
const std::string secondTransfer(32, '2');
constexpr OfficeCapabilities allCaps{true, true, true, DndBackend::None};

class TempFiles {
public:
    TempFiles() { fs::create_directories(root / "source"); }
    ~TempFiles() {
        std::error_code ignored;
        fs::remove_all(root, ignored);
    }
    const fs::path root = fs::canonical(fs::temp_directory_path()) / ("lanremote-dnd-" + generateRandomHex(12));
    const fs::path source = root / "source";
    const fs::path downloads = root / "downloads";
};

template<class Poll>
bool eventually(Poll poll, std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        if (poll()) return true;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

std::string readFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

class PasteClipboard final : public IClipboard {
public:
    std::optional<ClipboardContent> read() const override { return {}; }
    void write(const ClipboardContent&) override {}
    bool canConfirmFilePaste() const override { return confirmable; }
    std::uint64_t filePasteConsumptionCounter() const override { return transfers; }
    bool writeFilesForDrop(const ClipboardFiles& files, std::stop_token) override {
        paths = files.paths;
        return !paths.empty();
    }
    bool waitForFilePasteConsumed(std::uint64_t after, std::chrono::milliseconds timeout, std::stop_token stop) override {
        EXPECT_EQ(after, 7u);
        EXPECT_EQ(timeout, 800ms);
        EXPECT_FALSE(stop.stop_requested());
        ++waits;
        return transfers > after;
    }
    bool confirmable{true};
    std::uint64_t transfers{7};
    unsigned waits{};
    std::vector<fs::path> paths;
};

class PasteInput final : public IInputInjector {
public:
    explicit PasteInput(PasteClipboard& clipboard) : clipboard_(clipboard) {}
    void injectMouse(const MouseEvent& event) override { mouse.push_back(event); }
    void injectKey(const KeyEvent& event) override {
        keys.push_back(event);
        if (consume && event.hid_usage == hid::V && event.down) ++clipboard_.transfers;
    }
    bool consume{};
    std::vector<MouseEvent> mouse;
    std::vector<KeyEvent> keys;
private:
    PasteClipboard& clipboard_;
};

class DndControllerTest : public testing::Test {
protected:
    void SetUp() override {
        receiver = std::make_unique<DragDropController>(
            staging, "session", temp.downloads, allCaps, allCaps,
            DragDropController::Callbacks{
                .send_control = [this](const Packet& packet) {
                    if (packet.header.type == MsgType::DragFeedback) {
                        feedback.push_back(std::get<DragFeedback>(decodeDragMessage(packet)));
                    }
                    return true;
                },
                .files = [this] { return incoming; },
                .deliver = [this](const DragDrop&, const DragDropController::Paths& paths) {
                    ++deliveries;
                    delivered = paths;
                    if (simulateWayland) {
                        std::vector<DraggedFileMeta> files;
                        for (const auto& path : paths) files.push_back({path, path.filename().string(), fs::file_size(path)});
                        pasteResult = deliverWaylandFilePaste(pasteInput, pasteClipboard, {7, 0.25, 0.5}, files, pasteEnabled, {});
                        return pasteResult.status == DropDeliveryStatus::FallbackPasteUsed
                            ? DeliveryResult::FallbackPaste : DeliveryResult::Unsupported;
                    }
                    return result;
                },
                .cancel_delivery = [this](std::string_view) { ++cancellations; },
                .on_message = {},
                .write_clipboard = {}},
            [this] { return DragDropController::Clock::time_point{} + std::chrono::seconds(seconds.load()); });

        incoming = std::make_shared<FileTransferManager>(temp.downloads,
            [this](const Packet& packet) { return outgoing->receive(packet); },
            [this](const FileTransferProgress& progress) { receiver->progress(progress); },
            [this](TransferPurpose purpose, std::string_view id) { return receiver->destination(purpose, id); },
            [this](const FileOffer& offer) { return receiver->acceptOffer(offer); });
        outgoing = std::make_shared<FileTransferManager>(temp.downloads,
            [this](const Packet& packet) {
                if (packet.header.type == MsgType::FileOffer) ++offers;
                return incoming->receive(packet);
            });
    }

    void TearDown() override {
        if (outgoing) outgoing->close();
        if (incoming) incoming->close();
    }

    void sendBatch() {
        fs::create_directory(temp.source / "other");
        std::ofstream(temp.source / "test.txt") << "first";
        std::ofstream(temp.source / "other" / "test.txt") << "second";
        receiver->receive(DragEnter{drag, {}, {{firstItem, "test.txt", 5}, {secondItem, "test.txt", 6}}});
        outgoing->sendFile({temp.source / "test.txt", "test.txt", TransferPurpose::DndStaging,
                            drag, firstItem, firstTransfer});
        outgoing->sendFile({temp.source / "other" / "test.txt", "test.txt", TransferPurpose::DndStaging,
                            drag, secondItem, secondTransfer});
        receiver->receive(DragDrop{drag, {}, {firstTransfer, secondTransfer}});
    }

    bool waitForFeedback() {
        return eventually([&] { receiver->tick(); return !feedback.empty(); });
    }

    TempFiles temp;
    StagingStore staging{temp.root / "staging"};
    std::unique_ptr<DragDropController> receiver;
    std::shared_ptr<FileTransferManager> incoming;
    std::shared_ptr<FileTransferManager> outgoing;
    std::atomic<unsigned> offers{};
    std::atomic<long> seconds{};
    std::vector<DragFeedback> feedback;
    DragDropController::Paths delivered;
    DeliveryResult result{DeliveryResult::Delivered};
    unsigned deliveries{};
    unsigned cancellations{};
    bool simulateWayland{};
    PasteClipboard pasteClipboard;
    PasteInput pasteInput{pasteClipboard};
    std::atomic<bool> pasteEnabled{true};
    DropDeliveryResult pasteResult;
};

TEST_F(DndControllerTest, DeliversOneVerifiedBatchWithDistinctNames) {
    sendBatch();
    ASSERT_TRUE(waitForFeedback());
    ASSERT_EQ(delivered.size(), 2u);
    EXPECT_EQ(readFile(delivered[0]), "first");
    EXPECT_EQ(readFile(delivered[1]), "second");
    EXPECT_NE(delivered[0].filename(), delivered[1].filename());
    EXPECT_TRUE(fs::exists(delivered[0].parent_path() / "test (1).txt"));
    EXPECT_EQ(feedback.front().result, DragResult::Delivered);
    receiver->receive(DragDrop{drag, {}, {firstTransfer, secondTransfer}});
    receiver->tick();
    EXPECT_EQ(deliveries, 1u);
}

TEST_F(DndControllerTest, ConfirmedWaylandPasteReportsTargetAcceptance) {
    simulateWayland = true;
    pasteInput.consume = true;
    sendBatch();
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(pasteResult.status, DropDeliveryStatus::FallbackPasteUsed);
    EXPECT_EQ(pasteClipboard.waits, 1u);
    EXPECT_EQ(pasteClipboard.paths, delivered);
    ASSERT_EQ(pasteInput.mouse.size(), 2u);
    EXPECT_EQ(pasteInput.mouse[0].event_kind, MouseEventKind::ButtonDown);
    EXPECT_EQ(pasteInput.mouse[1].event_kind, MouseEventKind::ButtonUp);
    ASSERT_EQ(pasteInput.keys.size(), 4u);
    EXPECT_EQ(pasteInput.keys[1].hid_usage, hid::V);
    EXPECT_EQ(feedback.front().result, DragResult::FallbackPaste);
}

TEST_F(DndControllerTest, UnconsumedWaylandPastePromotesVerifiedFilesToDownloads) {
    simulateWayland = true;
    sendBatch();
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(pasteClipboard.waits, 1u);
    EXPECT_EQ(pasteResult.status, DropDeliveryStatus::Unsupported);
    EXPECT_EQ(feedback.front().result, DragResult::FallbackDefault);
    ASSERT_EQ(feedback.front().saved_paths.size(), 2u);
    for (const auto& path : feedback.front().saved_paths) {
        EXPECT_EQ(fs::path(path).parent_path(), temp.downloads);
        EXPECT_TRUE(fs::is_regular_file(path));
    }
    for (const auto& path : delivered) EXPECT_FALSE(fs::exists(path));
}

TEST_F(DndControllerTest, UnconfirmableWaylandPasteNeverInjectsInput) {
    simulateWayland = true;
    pasteClipboard.confirmable = false;
    sendBatch();
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(pasteResult.status, DropDeliveryStatus::Unsupported);
    EXPECT_TRUE(pasteInput.mouse.empty());
    EXPECT_TRUE(pasteInput.keys.empty());
    EXPECT_EQ(feedback.front().result, DragResult::FallbackDefault);
    EXPECT_EQ(feedback.front().saved_paths.size(), 2u);
}

TEST_F(DndControllerTest, LegacyPeerGetsHoverWithoutTargetHint) {
    std::vector<DragPosition> hovered;
    unsigned hints{};
    auto capable = allCaps;
    capable.target_hint = true;
    DragDropController controller(staging, "legacy", temp.downloads, capable, allCaps, {
        .send_control = [&](const Packet&) { ++hints; return true; },
        .files = {}, .deliver = {}, .cancel_delivery = {}, .on_message = {}, .write_clipboard = {},
        .on_hover = [&](const DragPosition& position) { hovered.push_back(position); },
        .probe_target = [](const DragPosition&) -> std::optional<DragTargetHint> { return DragTargetHint{}; }
    });
    const DragPosition enter{7, 0.25, 0.5};
    const DragPosition move{7, 0.5, 0.5};
    controller.receive(DragMove{drag, move});
    controller.receive(DragEnter{drag, enter, {{firstItem, "fixture.bin", 1}}});
    controller.receive(DragMove{drag, move});
    controller.receive(DragLeave{drag, "left"});
    controller.receive(DragMove{drag, move});
    EXPECT_EQ(hovered, (std::vector{enter, move}));
    EXPECT_EQ(hints, 0u);
    EXPECT_FALSE(controller.send(DragTargetHint{drag, 7, false, 0, 0, 0, 0, true, {}}));
}

TEST_F(DndControllerTest, TargetHintProbesAreThrottledAndUnchangedHintsAreSuppressed) {
    auto capable = allCaps;
    capable.target_hint = true;
    auto now = DragDropController::Clock::time_point{};
    unsigned probes{};
    unsigned moves{};
    std::vector<DragTargetHint> hints;
    DragDropController controller(staging, "hover", temp.downloads, capable, capable, {
        .send_control = [&](const Packet& packet) {
            hints.push_back(std::get<DragTargetHint>(decodeDragMessage(packet)));
            return true;
        },
        .files = {}, .deliver = {}, .cancel_delivery = {}, .on_message = {}, .write_clipboard = {},
        .on_hover = [&](const DragPosition&) { ++moves; },
        .probe_target = [&](const DragPosition& position) -> std::optional<DragTargetHint> {
            ++probes;
            return DragTargetHint{{}, position.display_id, true, position.norm_x < 0.5 ? 0.0 : 0.5,
                                  0, 0.5, 1, true, "Fixture"};
        }
    }, [&] { return now; });
    controller.receive(DragEnter{drag, {7, 0.2, 0.5}, {{firstItem, "fixture.bin", 1}}});
    now += 49ms;
    controller.receive(DragMove{drag, {7, 0.3, 0.5}});
    EXPECT_EQ(probes, 1u);
    now += 1ms;
    controller.receive(DragMove{drag, {7, 0.4, 0.5}});
    EXPECT_EQ(probes, 2u);
    EXPECT_EQ(hints.size(), 1u);
    now += 50ms;
    controller.receive(DragMove{drag, {7, 0.7, 0.5}});
    EXPECT_EQ(probes, 3u);
    EXPECT_EQ(moves, 4u);
    ASSERT_EQ(hints.size(), 2u);
    EXPECT_EQ(hints.back().norm_x, 0.5);
}

TEST_F(DndControllerTest, ReverseProbeAcceptsAt500msAndExpiresAt1200ms) {
    auto clock = DragDropController::Clock::time_point{};
    unsigned accepted{};
    DragDropController controller(staging, "probe", temp.downloads, allCaps, allCaps, {
        .send_control = [](const Packet&) { return true; },
        .files = {}, .deliver = {}, .cancel_delivery = {},
        .on_message = [&](const DragMessage& message) {
            if (std::holds_alternative<DragReverseOffer>(message)) ++accepted;
        },
        .write_clipboard = {}
    }, [&] { return clock; });
    ASSERT_TRUE(controller.probeReverse({drag, {7, 0.25, 0.5}}));
    clock += 500ms;
    controller.receive(DragReverseOffer{drag, false, {}, "fixture"});
    EXPECT_EQ(accepted, 1u);
    ASSERT_TRUE(controller.probeReverse({firstItem, {7, 0.25, 0.5}}));
    clock += 1201ms;
    controller.receive(DragReverseOffer{firstItem, false, {}, "fixture"});
    EXPECT_EQ(accepted, 1u);
}

TEST_F(DndControllerTest, Clipboard200MiBBoundaryAndOverflowNotification) {
    constexpr std::uint64_t limit = 200ULL * 1024 * 1024;
    unsigned warnings{};
    unsigned pulls{};
    DragDropController controller(staging, "clipboard", temp.downloads, allCaps, allCaps, {
        .send_control = [&](const Packet& packet) {
            if (packet.header.type == MsgType::DragPullRequest) ++pulls;
            return true;
        },
        .files = [&] { return incoming; }, .deliver = {}, .cancel_delivery = {}, .on_message = {}, .write_clipboard = {},
        .on_clipboard_too_large = [&] { ++warnings; }
    });
    controller.pullClipboard({drag, {{firstItem, "fixture.bin", limit}}}, 3);
    controller.tick();
    EXPECT_EQ(pulls, 1u);
    EXPECT_EQ(warnings, 0u);
    controller.pullClipboard({firstTransfer, {{firstItem, "fixture.bin", limit}, {secondItem, "extra.bin", 1}}}, 4);
    EXPECT_EQ(warnings, 1u);
    controller.tick();
    EXPECT_EQ(pulls, 1u);
}

TEST_F(DndControllerTest, UnsupportedDeliveryPromotesCompletedFiles) {
    result = DeliveryResult::Unsupported;
    sendBatch();
    ASSERT_TRUE(waitForFeedback());
    ASSERT_EQ(feedback.size(), 1u);
    EXPECT_EQ(feedback[0].result, DragResult::FallbackDefault);
    ASSERT_EQ(feedback[0].saved_paths.size(), 2u);
    EXPECT_EQ(readFile(feedback[0].saved_paths[0]), "first");
    EXPECT_EQ(readFile(feedback[0].saved_paths[1]), "second");
    EXPECT_EQ(fs::path(feedback[0].saved_paths[0]).parent_path(), temp.downloads);
    EXPECT_FALSE(fs::exists(delivered[0]));
    EXPECT_EQ(deliveries, 1u);
}

TEST_F(DndControllerTest, TimedOutDeliveryFallsBackAndCancelsPendingTarget) {
    result = DeliveryResult::Pending;
    sendBatch();
    ASSERT_TRUE(eventually([&] { receiver->tick(); return deliveries == 1; }));
    seconds = 10;
    receiver->completeDelivery(drag, DeliveryResult::Delivered);
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(feedback[0].result, DragResult::FallbackDefault);
    EXPECT_EQ(cancellations, 1u);
}

TEST_F(DndControllerTest, AsyncDeliveryFailureFallsBack) {
    result = DeliveryResult::Pending;
    sendBatch();
    ASSERT_TRUE(eventually([&] { receiver->tick(); return deliveries == 1; }));
    receiver->completeDelivery(drag, DeliveryResult::Failed);
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(feedback[0].result, DragResult::FallbackDefault);
    EXPECT_EQ(feedback[0].saved_paths.size(), 2u);
}

TEST_F(DndControllerTest, FailedTransferFallsBackWithPreviouslyVerifiedFiles) {
    std::ofstream(temp.source / "test.txt") << "first";
    receiver->receive(DragDrop{drag, {}, {firstTransfer, secondTransfer}});
    const FileOffer first{firstTransfer, "test.txt", 5, TransferPurpose::DndStaging, drag, firstItem};
    const FileOffer second{secondTransfer, "broken.txt", 1, TransferPurpose::DndStaging, drag, secondItem};
    ASSERT_TRUE(receiver->acceptOffer(first));
    ASSERT_TRUE(receiver->acceptOffer(second));
    const auto saved = receiver->destination(first.purpose, drag) / first.filename;
    fs::copy_file(temp.source / "test.txt", saved);
    receiver->progress({firstTransfer, first.filename, 5, 5, 0, FileTransferState::Completed, saved.string(),
                        first.purpose, drag});
    receiver->progress({secondTransfer, second.filename, 0, 1, 0, FileTransferState::Cancelled, {},
                        second.purpose, drag});
    ASSERT_TRUE(waitForFeedback());
    EXPECT_EQ(feedback[0].result, DragResult::FallbackDefault);
    ASSERT_EQ(feedback[0].saved_paths.size(), 1u);
    EXPECT_EQ(readFile(feedback[0].saved_paths[0]), "first");
    EXPECT_EQ(deliveries, 0u);
}

TEST_F(DndControllerTest, PullRejectsPathUnknownExpiredAndReplacedFile) {
    const auto file = temp.source / "allowed.txt";
    std::ofstream(file) << "allowed";
    const auto alias = temp.source / "alias.txt";
    fs::create_symlink(file, alias);
    DragDropController sender(staging, "sender", temp.downloads, allCaps, allCaps,
        {.send_control = {}, .files = [this] { return outgoing; }, .deliver = {}, .cancel_delivery = {},
         .on_message = {}, .write_clipboard = {}},
        [this] { return DragDropController::Clock::time_point{} + std::chrono::seconds(seconds.load()); });
    auto list = sender.registerFiles({file, alias, temp.source}, TransferPurpose::DndStaging, drag);
    ASSERT_EQ(list.files.size(), 1u);
    const auto pathAttack = makeJsonPacket(MsgType::DragPullRequest, 0,
        {{"drag_id", drag}, {"items", {{{"item_id", list.files[0].item_id}, {"transfer_id", firstTransfer},
                                      {"path", file.string()}}}}});
    EXPECT_THROW(decodeDragMessage(pathAttack), std::invalid_argument);
    sender.receive(DragPullRequest{drag, {{firstItem, firstTransfer}}});
    seconds = 60;
    sender.receive(DragPullRequest{drag, {{list.files[0].item_id, firstTransfer}}});
    list = sender.registerFiles({file}, TransferPurpose::DndStaging, drag);
    fs::rename(file, temp.source / "moved.txt");
    fs::create_symlink(temp.source / "moved.txt", file);
    sender.receive(DragPullRequest{drag, {{list.files[0].item_id, firstTransfer}}});
    fs::remove(file);
    std::ofstream(file) << "replace";
    sender.receive(DragPullRequest{drag, {{list.files[0].item_id, firstTransfer}}});

    const auto good = sender.registerFiles({file}, TransferPurpose::DndStaging, drag);
    sender.receive(DragPullRequest{drag, {{good.files[0].item_id, firstTransfer}}});
    ASSERT_TRUE(eventually([&] { return offers.load() != 0; }));
    EXPECT_EQ(offers.load(), 1u);
    EXPECT_TRUE(eventually([&] {
        const auto path = temp.root / "staging" / "session" / drag / "allowed.txt";
        return fs::exists(path) && readFile(path) == "replace";
    }));
}

TEST_F(DndControllerTest, ReverseOfferWhitelistRejectsARequestContainingUnknownItems) {
    const auto file = temp.source / "reverse.txt";
    std::ofstream(file) << "reverse";
    std::optional<DragReverseOffer> offer;
    DragDropController host(staging, "host", temp.downloads, allCaps, allCaps,
        {.send_control = [&](const Packet& packet) {
             if (packet.header.type == MsgType::DragReverseOffer) offer = std::get<DragReverseOffer>(decodeDragMessage(packet));
             return true;
         },
         .files = [this] { return outgoing; }, .deliver = {}, .cancel_delivery = {}, .on_message = {},
         .write_clipboard = {}, .capture_reverse = [file](const DragReverseProbe&) { return std::vector{file}; }});
    host.receive(DragReverseProbe{drag, {}});
    host.tick();
    ASSERT_TRUE(offer && offer->ok);
    ASSERT_EQ(offer->files.size(), 1u);
    const auto item = offer->files.front().item_id;
    host.receive(DragPullRequest{drag, {{item, firstTransfer}, {secondItem, secondTransfer}}});
    EXPECT_FALSE(eventually([&] { return offers.load() != 0; }, 120ms));
    host.receive(DragPullRequest{drag, {{item, firstTransfer}}});
    ASSERT_TRUE(eventually([&] { return offers.load() == 1; }));
    host.receive(DragPullRequest{drag, {{item, secondTransfer}}});
    EXPECT_FALSE(eventually([&] { return offers.load() > 1; }, 120ms));
}

TEST_F(DndControllerTest, ResetClearsPendingDeliveryAndInvalidatesSourceBatch) {
    result = DeliveryResult::Pending;
    sendBatch();
    ASSERT_TRUE(eventually([&] { receiver->tick(); return deliveries == 1; }));
    const auto list = receiver->registerFiles({temp.source / "test.txt"}, TransferPurpose::DndStaging, std::string(32, '3'));
    ASSERT_EQ(list.files.size(), 1u);
    receiver->reset();
    receiver->completeDelivery(drag, DeliveryResult::Delivered);
    receiver->receive(DragPullRequest{list.drag_id, {{list.files.front().item_id, std::string(32, '4')}}});
    receiver->tick();
    EXPECT_EQ(cancellations, 1u);
    EXPECT_TRUE(feedback.empty());
    EXPECT_FALSE(receiver->acceptOffer({firstTransfer, "test.txt", 5, TransferPurpose::DndStaging, drag, firstItem}));

    DragDropController legacy(staging, "legacy", temp.downloads, allCaps, {}, {});
    EXPECT_FALSE(legacy.send(DragDrop{drag, {}, {firstTransfer}}));
    EXPECT_FALSE(legacy.acceptOffer({firstTransfer, "test.txt", 5, TransferPurpose::DndStaging, drag, firstItem}));
    EXPECT_TRUE(legacy.registerFiles({temp.source / "test.txt"}, TransferPurpose::ClipboardStaging).files.empty());
}

class MemoryChannel final : public IChannel {
public:
    std::weak_ptr<MemoryChannel> peer;
    std::vector<Packet> sent;

    void sendPacket(const Packet& packet) override { trySendPacket(packet); }
    std::optional<Packet> recvPacket() override { return {}; }
    std::optional<Packet> recvPacket(std::chrono::milliseconds) override { return {}; }
    bool trySendPacket(Packet packet, std::size_t = 32) override {
        if (const auto target = peer.lock()) {
            std::lock_guard lock(target->mutex_);
            target->queued_.push_back(std::move(packet));
            return true;
        }
        return false;
    }
    void startAsync(PacketHandler handler, CloseHandler = {}) override { handler_ = std::move(handler); }
    const std::string& getPeerFingerprintSha256() const noexcept override { return fingerprint_; }
    std::string protocolVersion() override { return "memory"; }
    TransportKind transportKind() const noexcept override { return TransportKind::LanTls; }
    TransportMetrics metrics() const override { return {}; }
    std::string remoteEndpoint() const noexcept override { return {}; }
    void close() override {}
    void cancel() noexcept override {}

    void drain() {
        std::deque<Packet> queued;
        {
            std::lock_guard lock(mutex_);
            queued.swap(queued_);
        }
        for (auto& packet : queued) {
            sent.push_back(packet);
            handler_(std::move(packet));
        }
    }

private:
    std::string fingerprint_;
    std::mutex mutex_;
    std::deque<Packet> queued_;
    PacketHandler handler_;
};

class FileClipboard final : public IClipboard {
public:
    std::optional<ClipboardContent> read() const override { return {}; }
    void write(const ClipboardContent&) override {}
    bool supportsFileClipboard() const override { return true; }
    ClipboardFiles readFiles() const override {
        std::lock_guard lock(mutex_);
        return local_;
    }
    std::uint64_t revision() const override {
        std::lock_guard lock(mutex_);
        return local_.revision;
    }
    void copy(std::vector<fs::path> paths) {
        std::lock_guard lock(mutex_);
        local_.paths = std::move(paths);
        ++local_.revision;
    }
    void writeFiles(const ClipboardFiles& files) override {
        std::lock_guard lock(mutex_);
        if (files.revision == local_.revision) received_ = files.paths;
    }
    std::vector<fs::path> received() const {
        std::lock_guard lock(mutex_);
        return received_;
    }
private:
    mutable std::mutex mutex_;
    ClipboardFiles local_;
    std::vector<fs::path> received_;
};

TEST(FileClipboardLoopback, PullsOnlyNegotiatedSmallManifestsAndKeepsVerifiedFiles) {
    TempFiles temp;
    const auto small = temp.source / "文件.txt";
    const auto other = temp.source / "second.txt";
    const auto big = temp.source / "large.txt";
    std::ofstream(small) << "file data";
    std::ofstream(other) << "second file";
    std::ofstream(big).put('a');
    fs::resize_file(big, 200ULL * 1024 * 1024 + 1);
    FileClipboard leftClipboard;
    FileClipboard rightClipboard;
    auto leftControl = std::make_shared<MemoryChannel>();
    auto rightControl = std::make_shared<MemoryChannel>();
    auto leftBulk = std::make_shared<MemoryChannel>();
    auto rightBulk = std::make_shared<MemoryChannel>();
    leftControl->peer = rightControl;
    rightControl->peer = leftControl;
    leftBulk->peer = rightBulk;
    rightBulk->peer = leftBulk;
    const auto makeOffice = [&](const std::shared_ptr<MemoryChannel>& channel, FileClipboard& clipboard,
                                const fs::path& root) {
        return std::make_shared<OfficeChannels>(channel,
            OfficeOptions{.clipboard = &clipboard, .download_directory = temp.downloads, .on_transfer = {},
                          .local_capabilities = allCaps, .peer_capabilities = allCaps, .staging_root = root});
    };
    auto left = makeOffice(leftControl, leftClipboard, temp.root / "left");
    auto right = makeOffice(rightControl, rightClipboard, temp.root / "right");
    const auto route = [](OfficeChannels& office, const Packet& packet) {
        if (isDragMessage(packet.header.type)) office.receiveDragMessage(packet);
        else office.receiveClipboard(packet, ChannelType::Control);
    };
    leftControl->startAsync([&](Packet packet) { route(*left, packet); });
    rightControl->startAsync([&](Packet packet) { route(*right, packet); });
    ASSERT_TRUE(left->attachBulk(leftBulk));
    ASSERT_TRUE(right->attachBulk(rightBulk));
    const auto drain = [&] {
        leftControl->drain();
        rightControl->drain();
        leftBulk->drain();
        rightBulk->drain();
    };

    leftClipboard.copy({big});
    left->publishClipboard();
    ASSERT_TRUE(eventually([&] { drain(); return !rightControl->sent.empty(); }));
    EXPECT_TRUE(leftControl->sent.empty());
    EXPECT_TRUE(rightClipboard.received().empty());
    const auto first = decodeClipboardSync(rightControl->sent.front().payload);
    EXPECT_EQ(first.mime_type, clipboardFileListMime);
    EXPECT_EQ(decodeClipboardFileList(first.data).files[0].size, 200ULL * 1024 * 1024 + 1);

    leftClipboard.copy({small, other, temp.source});
    left->publishClipboard();
    ASSERT_TRUE(eventually([&] { drain(); return rightClipboard.received().size() == 2; }));
    const auto saved = rightClipboard.received();
    EXPECT_EQ(saved[0].parent_path().filename(), "clipboard_staging");
    EXPECT_EQ(readFile(saved[0]), "file data");
    EXPECT_EQ(readFile(saved[1]), "second file");
    ASSERT_EQ(leftControl->sent.size(), 1u);
    EXPECT_EQ(leftControl->sent.front().header.type, MsgType::DragPullRequest);
    for (const auto& packet : rightControl->sent) {
        EXPECT_EQ(packet.header.type, MsgType::ClipboardSync);
        EXPECT_LT(packet.payload.size(), 1024u);
        const auto message = decodeClipboardSync(packet.payload);
        const auto list = decodeClipboardFileList(message.data);
        EXPECT_EQ(list.files[0].filename, packet == rightControl->sent.front() ? "large.txt" : "文件.txt");
    }
    right->publishClipboard();
    EXPECT_FALSE(eventually([&] { drain(); return leftControl->sent.size() > 1; }, 200ms));
    left->close();
    right->close();
    EXPECT_EQ(readFile(saved[0]), "file data");
}

} // namespace
} // namespace lanremote
