#include "core/file_transfer.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
constexpr std::string_view id = "0123456789abcdef0123456789abcdef";
constexpr std::string_view helloDigest = "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824";

class TemporaryDirectory {
public:
    TemporaryDirectory() : path(std::filesystem::temp_directory_path() / ("lanremote-file-" + generateRandomHex(16))) {
        std::filesystem::create_directories(path);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

class FileTransferReliability : public testing::Test {
protected:
    bool offer(std::string_view filename, std::uint64_t size) {
        return receiver.receive(makeJsonPacket(MsgType::FileOffer, 0,
            {{"transfer_id", id}, {"filename", filename}, {"size", size}}));
    }

    bool sendHello(std::uint64_t offset = 0) {
        std::vector<std::uint8_t> payload{
            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67,
            0x89, 0xab, 0xcd, 0xef, 0, 0, 0, 0, 0, 0, 0, 0, 'h', 'e', 'l', 'l', 'o'};
        for (std::size_t byte = 0; byte < 8; ++byte) {
            payload[16 + byte] = static_cast<std::uint8_t>(offset >> ((7 - byte) * 8));
        }
        return receiver.receive(makePacket(MsgType::FileChunk, 0, std::move(payload)));
    }

    bool complete(std::string_view status, std::string_view hash = {}) {
        return receiver.receive(makeJsonPacket(MsgType::FileComplete, 0,
            {{"transfer_id", id}, {"status", status}, {"sha256", hash}}));
    }

    bool waitFor(FileTransferState state) {
        std::unique_lock lock(mutex);
        return updated.wait_for(lock, 2s, [&] {
            return std::ranges::any_of(progress, [state](const auto& event) { return event.state == state; });
        });
    }

    TemporaryDirectory temporary;
    const std::filesystem::path downloads = temporary.path / "downloads";
    std::mutex mutex;
    std::condition_variable updated;
    std::vector<FileTransferProgress> progress;
    FileTransferManager receiver{downloads, [](const Packet&) { return true; }, [this](FileTransferProgress event) {
        {
            std::lock_guard lock(mutex);
            progress.push_back(std::move(event));
        }
        updated.notify_all();
    }};
};

TEST(FileTransferFilename, KeepsOnlySafeBasename) {
    EXPECT_EQ(sanitizeFilename("../../escape/../../demo.txt"), "demo.txt");
    EXPECT_EQ(sanitizeFilename("C:\\temp\\demo.txt"), "demo.txt");
    EXPECT_EQ(sanitizeFilename("C:demo.txt"), "demo.txt");
    EXPECT_EQ(sanitizeFilename(std::string("demo\0.txt", 9)), "demo.txt");
    EXPECT_EQ(sanitizeFilename("demo\r\n..txt"), "demotxt");
    EXPECT_EQ(sanitizeFilename(".."), "unnamed_file");
    EXPECT_EQ(sanitizeFilename("a/b/"), "unnamed_file");
    EXPECT_LE(sanitizeFilename(std::string(300, 'a')).size(), 200U);
}

TEST_F(FileTransferReliability, CorruptDigestRemovesPartialAndNeverPublishes) {
    ASSERT_TRUE(offer("test.txt", 5));
    ASSERT_TRUE(waitFor(FileTransferState::Offered));
    ASSERT_TRUE(std::filesystem::exists(downloads / "test.txt.part"));
    ASSERT_TRUE(sendHello());
    ASSERT_TRUE(complete("sent", std::string(64, '0')));
    ASSERT_TRUE(waitFor(FileTransferState::Failed));
    EXPECT_FALSE(std::filesystem::exists(downloads / "test.txt.part"));
    EXPECT_FALSE(std::filesystem::exists(downloads / "test.txt"));
}

TEST_F(FileTransferReliability, InvalidOffsetRemovesPartial) {
    ASSERT_TRUE(offer("test.txt", 5));
    ASSERT_TRUE(waitFor(FileTransferState::Offered));
    ASSERT_TRUE(sendHello(1));
    ASSERT_TRUE(waitFor(FileTransferState::Failed));
    EXPECT_TRUE(std::filesystem::is_empty(downloads));
}

TEST_F(FileTransferReliability, CancellationAndConcurrentCloseCleanUp) {
    ASSERT_TRUE(offer("test.txt", 5));
    ASSERT_TRUE(waitFor(FileTransferState::Offered));
    receiver.cancel(id);
    ASSERT_TRUE(waitFor(FileTransferState::Cancelled));
    EXPECT_TRUE(std::filesystem::is_empty(downloads));

    ASSERT_TRUE(offer("second.txt", 5));
    {
        std::unique_lock lock(mutex);
        ASSERT_TRUE(updated.wait_for(lock, 2s, [&] {
            return std::ranges::any_of(progress, [](const auto& event) {
                return event.state == FileTransferState::Offered && event.filename == "second.txt";
            });
        }));
    }
    std::jthread closing([&] { receiver.close(); });
    receiver.close();
    closing.join();
    EXPECT_TRUE(std::filesystem::is_empty(downloads));
}

TEST_F(FileTransferReliability, ExistingSymlinkIsNeverOverwrittenOrFollowed) {
    std::filesystem::create_directories(downloads);
    const auto outside = temporary.path / "outside";
    std::ofstream(outside) << "original";
    std::filesystem::create_symlink(outside, downloads / "demo.txt");

    ASSERT_TRUE(offer("../../ignored/demo.txt", 5));
    ASSERT_TRUE(waitFor(FileTransferState::Offered));
    ASSERT_TRUE(sendHello());
    ASSERT_TRUE(complete("sent", helloDigest));
    ASSERT_TRUE(waitFor(FileTransferState::Completed));

    EXPECT_TRUE(std::filesystem::is_symlink(downloads / "demo.txt"));
    EXPECT_FALSE(std::filesystem::exists(downloads / "demo.txt.part"));
    auto read = [](const std::filesystem::path& path) {
        std::ifstream input(path);
        std::string value;
        input >> value;
        return value;
    };
    EXPECT_EQ(read(outside), "original");
    EXPECT_EQ(read(downloads / "demo (1).txt"), "hello");
}

} // namespace
} // namespace lanremote
