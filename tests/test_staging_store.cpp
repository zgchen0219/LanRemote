#include "core/protocol.hpp"
#include "core/staging_store.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <sys/stat.h>

namespace lanremote {
namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;

class StagingStoreTest : public testing::Test {
protected:
    const fs::path temp = fs::canonical(fs::temp_directory_path()) / ("lanremote-staging-" + generateRandomHex(12));
    const fs::path root = temp / "staging";
    StagingStore store{root};

    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(temp, ignored);
    }
};

TEST_F(StagingStoreTest, PrivateDirectoriesRejectTraversalAndSymlinks) {
    const auto batch = store.batchDirectory("session", "drag", true);
    for (const auto& path : {root, root / "session", batch.parent_path(), batch}) {
        struct stat info {};
        ASSERT_EQ(::stat(path.c_str(), &info), 0);
        EXPECT_EQ(info.st_mode & 0777, 0700);
    }
    EXPECT_THROW(store.batchDirectory("../outside", "drag"), std::invalid_argument);
    EXPECT_THROW(store.batchDirectory("session", "nested/drag"), std::invalid_argument);
    fs::create_directory_symlink(batch, root / "symlink");
    EXPECT_THROW(store.batchDirectory("symlink", "drag"), std::system_error);
    fs::create_directory_symlink(batch, root / "session" / "alias");
    EXPECT_THROW(store.batchDirectory("session", "alias"), std::system_error);
    fs::create_directory_symlink(root, temp / "alias");
    StagingStore linked{temp / "alias" / "nested"};
    EXPECT_THROW(linked.batchDirectory("session", "drag"), std::system_error);
}

TEST_F(StagingStoreTest, PromotesRegularFilesWithoutClobberingAndUsesRename) {
    const auto batch = store.batchDirectory("session", "drag");
    const auto first = batch / "file.txt";
    std::ofstream(first) << "first";
    const auto destination = temp / "downloads";
    fs::create_directory(destination);
    std::ofstream(destination / "file.txt") << "original";
    struct stat original {};
    ASSERT_EQ(::stat(first.c_str(), &original), 0);
    const auto promoted = store.promoteToDefaultDirectory(first, destination);
    EXPECT_EQ(promoted.filename(), "file (1).txt");
    EXPECT_FALSE(fs::exists(first));
    struct stat moved {};
    ASSERT_EQ(::stat(promoted.c_str(), &moved), 0);
    EXPECT_EQ(original.st_ino, moved.st_ino);
    std::string content;
    std::ifstream(promoted) >> content;
    EXPECT_EQ(content, "first");
    fs::create_symlink(promoted, batch / "alias");
    EXPECT_THROW(store.promoteToDefaultDirectory(batch / "alias", destination), std::invalid_argument);
    EXPECT_THROW(store.promoteToDefaultDirectory(promoted, destination), std::invalid_argument);
}

TEST_F(StagingStoreTest, PrunesExpiredSessionsAndOldestCompletedBatches) {
    const auto oldSession = root / "old-session";
    fs::create_directories(oldSession / "abandoned");
    const auto now = fs::file_time_type::clock::now();
    fs::last_write_time(oldSession, now - 25h);

    const auto oldest = store.batchDirectory("live", "oldest");
    const auto older = store.batchDirectory("live", "older");
    const auto fresh = store.batchDirectory("live", "fresh");
    const auto active = store.batchDirectory("live", "active");
    for (const auto& dir : {oldest, older, fresh, active}) std::ofstream(dir / "file") << "1234";
    for (const auto& name : {"oldest", "older", "fresh"}) store.markCompleted("live", name);
    fs::last_write_time(root / "live" / ".completed-oldest", now - 30min);
    fs::last_write_time(root / "live" / ".completed-older", now - 15min);
    fs::last_write_time(root / "live" / ".completed-fresh", now - 2min);
    fs::last_write_time(root / "live", now - 25h);
    store.pruneExpired(24h, 12);
    EXPECT_FALSE(fs::exists(oldSession));
    EXPECT_FALSE(fs::exists(oldest));
    EXPECT_TRUE(fs::exists(older));
    store.pruneExpired(24h, 0);
    EXPECT_FALSE(fs::exists(older));
    EXPECT_TRUE(fs::exists(fresh));
    EXPECT_TRUE(fs::exists(active));
}

} // namespace
} // namespace lanremote
