#include "core/keycode_map.hpp"
#include "core/click_counter.hpp"
#include "net/network_utils.hpp"
#include <net/if.h>
#include "core/protocol.hpp"
#include "core/wayland_portal_store.hpp"
#include "core/wayland_support.hpp"
#include "core/stream_resolution.hpp"

#include <array>
#include <atomic>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <iterator>
#include <stdexcept>
#include <thread>

namespace lanremote {
namespace {

TEST(WaylandRouting, ExplicitSessionTakesPriorityOverFallbackDisplays) {
    struct Case {
        std::string_view type, wayland, x11;
        LinuxSessionKind expected;
    };
    constexpr std::array cases{
        Case{"wayland", "", "", LinuxSessionKind::Wayland},
        Case{"wayland", "", ":0", LinuxSessionKind::Wayland},
        Case{"wayland", "wayland-0", ":0", LinuxSessionKind::Wayland},
        Case{"x11", "", "", LinuxSessionKind::X11},
        Case{"x11", "wayland-0", ":0", LinuxSessionKind::X11},
        Case{"", "wayland-0", ":0", LinuxSessionKind::Wayland},
        Case{"", "wayland-1", "", LinuxSessionKind::Wayland},
        Case{"", "", ":0", LinuxSessionKind::X11},
        Case{"", "", "", LinuxSessionKind::Unknown},
        Case{"tty", "wayland-0", "", LinuxSessionKind::Unknown},
        Case{"tty", "wayland-0", ":7", LinuxSessionKind::X11},
    };
    for (const auto& [type, wayland, x11, expected] : cases) {
        SCOPED_TRACE(std::string(type) + "/" + std::string(wayland) + "/" + std::string(x11));
        EXPECT_EQ(detectLinuxSessionKind(type, wayland, x11), expected);
    }
}

class WaylandTokens : public ::testing::Test {
protected:
    WaylandTokens()
        : directory(std::filesystem::temp_directory_path() / ("lanremote-portal-" + generateRandomHex(12))),
          file(directory / "wayland_portal.json"), store(directory) {}

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }

    const std::filesystem::path directory;
    const std::filesystem::path file;
    const WaylandPortalStore store;
};

TEST_F(WaylandTokens, PersistsPrivateFileAndAtomicallyReplacesIt) {
    EXPECT_FALSE(store.loadToken());
    store.saveToken("initial");
    EXPECT_EQ(store.loadToken(), "initial");
    namespace fs = std::filesystem;
    EXPECT_EQ(fs::status(file).permissions(), fs::perms::owner_read | fs::perms::owner_write);

    std::ifstream previous(file);
    ASSERT_TRUE(previous.good());
    store.saveToken("renewed");
    EXPECT_EQ(store.loadToken(), "renewed");
    const std::string contents{std::istreambuf_iterator<char>(previous), {}};
    EXPECT_NE(contents.find("initial"), std::string::npos);
    EXPECT_EQ(std::distance(fs::directory_iterator(directory), fs::directory_iterator{}), 1);

    store.clearToken();
    EXPECT_FALSE(store.loadToken());
    EXPECT_FALSE(fs::exists(file));
    EXPECT_NO_THROW(store.clearToken());
}

TEST_F(WaylandTokens, ReadersNeverSeePartialConcurrentUpdates) {
    store.saveToken("first");
    std::atomic<bool> valid{true};
    std::jthread reader([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const auto token = store.loadToken();
            if (!token || (*token != "first" && *token != "second")) {
                valid = false;
                break;
            }
        }
    });
    for (int i = 0; i < 20; ++i) {
        store.saveToken(i % 2 == 0 ? "second" : "first");
    }
    reader.request_stop();
    reader.join();
    EXPECT_TRUE(valid.load());
}

TEST_F(WaylandTokens, RejectsCorruptOrUnsafeDataAndCanRecover) {
    store.saveToken("valid");
    std::ofstream(file, std::ios::trunc) << "{broken";
    EXPECT_FALSE(store.loadToken());
    std::ofstream(file, std::ios::trunc) << R"({"restore_token":42})";
    EXPECT_FALSE(store.loadToken());
    store.saveToken("recovered");
    EXPECT_EQ(store.loadToken(), "recovered");
    EXPECT_THROW(store.saveToken(""), std::invalid_argument);
    EXPECT_THROW(store.saveToken(std::string(4097, 'x')), std::invalid_argument);
    EXPECT_EQ(store.loadToken(), "recovered");

    std::filesystem::permissions(file, std::filesystem::perms::group_read, std::filesystem::perm_options::add);
    EXPECT_FALSE(store.loadToken());
    store.saveToken("private");
    EXPECT_EQ(store.loadToken(), "private");
}

TEST_F(WaylandTokens, DoesNotFollowTokenSymlinks) {
    store.saveToken("unchanged");
    const auto target = directory / "original.json";
    std::filesystem::rename(file, target);
    std::filesystem::create_symlink(target, file);
    EXPECT_FALSE(store.loadToken());
    store.saveToken("new");
    EXPECT_EQ(store.loadToken(), "new");
    EXPECT_FALSE(std::filesystem::is_symlink(file));
    std::ifstream original(target);
    const std::string contents{std::istreambuf_iterator<char>(original), {}};
    EXPECT_NE(contents.find("unchanged"), std::string::npos);
}

TEST_F(WaylandTokens, LoadsLegacyTokenAndPersistsClipboardCheck) {
    store.saveToken("fixture");
    std::ofstream(file, std::ios::trunc) << R"({"restore_token":"legacy-fixture"})";
    const auto legacy = store.loadState();
    ASSERT_TRUE(legacy);
    EXPECT_EQ(legacy->token, "legacy-fixture");
    EXPECT_FALSE(legacy->clipboard_checked);

    store.saveState("updated-fixture", true);
    const auto updated = store.loadState();
    ASSERT_TRUE(updated);
    EXPECT_EQ(updated->token, "updated-fixture");
    EXPECT_TRUE(updated->clipboard_checked);
    EXPECT_EQ(store.loadToken(), "updated-fixture");
    store.clearToken();
    EXPECT_FALSE(store.loadState());
}

TEST(WaylandClipboard, SelectsPreferredMime) {
    std::vector<std::string> mimes{"STRING", "text/plain", "UTF8_STRING", "text/plain;charset=utf-8",
                                   "text/uri-list", "image/tiff", "image/webp", "image/bmp", "image/jpeg", "image/png"};
    while (!mimes.empty()) {
        EXPECT_EQ(selectWaylandClipboardMime(mimes), mimes.back());
        mimes.pop_back();
    }
    EXPECT_TRUE(selectWaylandClipboardMime(std::array{std::string("application/unknown")}).empty());
}

TEST(WaylandClipboard, OffersCompatibleMimeTypes) {
    EXPECT_EQ(waylandOfferedMimeTypes(clipboardTextMime),
              (std::vector<std::string_view>{clipboardTextMime, "UTF8_STRING", "text/plain"}));
    EXPECT_EQ(waylandOfferedMimeTypes(clipboardPngMime), (std::vector<std::string_view>{clipboardPngMime}));
    EXPECT_EQ(waylandOfferedMimeTypes(clipboardFileListMime),
              (std::vector<std::string_view>{"x-special/gnome-copied-files", "text/uri-list"}));
    EXPECT_TRUE(waylandOfferedMimeTypes("application/unknown").empty());
}

TEST_F(WaylandTokens, FormatsAndParsesLocalFileSelections) {
    store.saveToken("fixture");
    const auto special = directory / "a b#%.txt";
    std::ofstream(special).put('x');
    std::filesystem::create_symlink(special, directory / "link");
    const std::vector<std::filesystem::path> paths{special, "relative", std::string("/bad\0path", 9)};
    const auto uri = formatWaylandFileSelection("text/uri-list", paths);
    ASSERT_TRUE(uri.ends_with("/a%20b%23%25.txt\r\n"));
    EXPECT_EQ(uri.find("\r\n"), uri.size() - 2);
    EXPECT_EQ(formatWaylandFileSelection("x-special/gnome-copied-files", paths),
              "copy\n" + uri.substr(0, uri.size() - 2));
    EXPECT_EQ(formatWaylandFileSelection("x-special/gnome-copied-files", {"/a b", "/c#d"}),
              "copy\nfile:///a%20b\nfile:///c%23d");

    const auto ignored = formatWaylandFileSelection("text/uri-list", {directory, directory / "link", directory / "missing"});
    EXPECT_EQ(parseWaylandUriList("# comment\r\n\r\nfile://remote/ignore\r\nfile:///bad%00path\n"
                                  "file:///bad%XXpath\n" + ignored + uri), (std::vector{special}));
    std::string repeated;
    for (std::size_t i = 0; i <= dragFileLimit; ++i) repeated += uri;
    EXPECT_EQ(parseWaylandUriList(repeated).size(), dragFileLimit);
}

TEST(WaylandInput, AbsolutePositionIsRelativeToEachStreamAndClamped) {
    EXPECT_EQ(waylandPointerPosition(.5f, .25f, 1920, 1080), std::make_pair(960.0, 270.0));
    EXPECT_EQ(waylandPointerPosition(.5f, .25f, 2560, 1440), std::make_pair(1280.0, 360.0));
    EXPECT_EQ(waylandPointerPosition(1.f, 1.f, 3840, 2160), std::make_pair(3839.0, 2159.0));
    EXPECT_EQ(waylandPointerPosition(-1.f, 5.f, 800, 600), std::make_pair(0.0, 599.0));
    EXPECT_EQ(waylandPointerPosition(std::numeric_limits<float>::quiet_NaN(), .7f, 800, 0),
              std::make_pair(0.0, 0.0));
}

TEST(WaylandInput, NegotiatedPixelsAndAppliedCropMatchPointerCoordinates) {
    EXPECT_EQ(waylandPointerPosition(.5f, .5f, 2560, 1440, 3840, 2160), std::make_pair(1920.0, 1080.0));
    EXPECT_EQ(waylandPointerPosition(.5f, .5f, 2560, 1440), std::make_pair(1280.0, 720.0));
    const auto crop = waylandFrameCrop(3840, 2160, {15, 7, 3801, 2137}, true);
    EXPECT_EQ(crop.x, 16);
    EXPECT_EQ(crop.y, 8);
    EXPECT_EQ(crop.width, 3800);
    EXPECT_EQ(crop.height, 2136);
    EXPECT_EQ(waylandPointerPosition(0, 0, 2560, 1440, 3840, 2160, crop), std::make_pair(16.0, 8.0));
    EXPECT_EQ(waylandPointerPosition(.5f, .5f, 2560, 1440, 3840, 2160, crop), std::make_pair(1916.0, 1076.0));
    EXPECT_EQ(waylandPointerPosition(1, 1, 2560, 1440, 3840, 2160, crop), std::make_pair(3815.0, 2143.0));
    EXPECT_EQ(waylandLogicalPosition(1920, 1080, 3840, 2160, 2560, 1440), std::make_pair(1280.0, 720.0));
    EXPECT_EQ(waylandLogicalPosition(3839, 2159, 3840, 2160, 2560, 1440), std::make_pair(2559.0, 1439.0));
    const auto [logicalX, logicalY] = waylandLogicalPosition(16, 8, 3840, 2160, 2560, 1440);
    EXPECT_DOUBLE_EQ(logicalX, 16.0 / 1.5);
    EXPECT_DOUBLE_EQ(logicalY, 8.0 / 1.5);
    const auto clipped = waylandFrameCrop(3840, 2160, {3829, 2149, 32, 32}, false);
    EXPECT_EQ(clipped.width, 10);
    EXPECT_EQ(clipped.height, 10);
}

TEST(StreamResolution, FitsBoundsWithoutUpscalingAndKeepsEvenCodecDimensions) {
    EXPECT_EQ(computeStreamResolution(3840, 2160, 2560, 1440), std::make_pair(2560, 1440));
    EXPECT_EQ(computeStreamResolution(3420, 2224, 2560, 1440), std::make_pair(2214, 1440));
    EXPECT_EQ(computeStreamResolution(3840, 2160, 1920, 1080), std::make_pair(1920, 1080));
    EXPECT_EQ(computeStreamResolution(640, 360, 2560, 1440), std::make_pair(640, 360));
    EXPECT_EQ(computeStreamResolution(3840, 2160, 0, 0), std::make_pair(3840, 2160));
    EXPECT_EQ(computeStreamResolution(641, 361, 0, 0), std::make_pair(640, 360));
    EXPECT_EQ(computeStreamResolution(3840, 2160, 1, 1), std::make_pair(2, 2));
}

TEST(WaylandInput, ScaledVideoKeepsCoordinatesInThePhysicalSourceSpace) {
    for (const auto& [width, height] : {std::pair{2560, 1440}, std::pair{1920, 1080}}) {
        ASSERT_EQ(computeStreamResolution(3840, 2160, width, height), std::make_pair(width, height));
        for (float fraction : {0.f, .5f, 1.f}) {
            const auto x = fraction * width;
            const auto y = fraction * height;
            const auto [sourceX, sourceY] = waylandPointerPosition(x / width, y / height, 2560, 1440, 3840, 2160);
            const auto expected = std::make_pair(std::min(2559.0, 2560.0 * fraction),
                                                 std::min(1439.0, 1440.0 * fraction));
            EXPECT_EQ(waylandLogicalPosition(sourceX, sourceY, 3840, 2160, 2560, 1440), expected);
        }
    }
}

TEST(WaylandInput, ButtonsAndRawEvdevNeverUseTheX11Offset) {
    EXPECT_EQ(waylandButtonCode(MouseButton::Left), 0x110);
    EXPECT_EQ(waylandButtonCode(MouseButton::Right), 0x111);
    EXPECT_EQ(waylandButtonCode(MouseButton::Middle), 0x112);
    EXPECT_EQ(waylandButtonCode(MouseButton::Back), 0x113);
    EXPECT_EQ(waylandButtonCode(MouseButton::Forward), 0x114);
    EXPECT_FALSE(waylandButtonCode(MouseButton::None));
    EXPECT_EQ(waylandEvdevKeycode(hid::A), 30);
    EXPECT_NE(waylandEvdevKeycode(hid::A), 38);
    EXPECT_EQ(waylandEvdevKeycode(hid::LeftCtrl), 29);
    EXPECT_EQ(waylandEvdevKeycode(hid::RightMeta), 126);
    EXPECT_FALSE(waylandEvdevKeycode(0xffff));
}

TEST(MouseClicks, CountWithinTimeAndDistanceAndReset) {
    using namespace std::chrono_literals;
    ClickCounter clicks;
    const auto now = ClickCounter::Clock::now();
    EXPECT_EQ(clicks.press(MouseButton::Left, 10, 10, now), 1);
    EXPECT_EQ(clicks.press(MouseButton::Left, 13, 14, now + 500ms), 2);
    EXPECT_EQ(clicks.press(MouseButton::Left, 13, 14, now + 700ms), 3);
    EXPECT_EQ(clicks.press(MouseButton::Left, 30, 14, now + 701ms), 1);
    EXPECT_EQ(clicks.press(MouseButton::Right, 30, 14, now + 702ms), 1);
    EXPECT_EQ(clicks.press(MouseButton::Right, 30, 14, now + 1300ms), 1);
}

TEST(NetworkInterfaces, FiltersVirtualAndPrioritizesPrivate) {
    const std::vector<NetworkInterface> all{
        {"lo", "127.0.0.1", IFF_UP | IFF_LOOPBACK},
        {"utun1024", "198.18.0.1", IFF_UP | IFF_POINTOPOINT},
        {"en0", "192.168.1.20", IFF_UP | IFF_MULTICAST},
        {"docker0", "172.17.0.1", IFF_UP | IFF_MULTICAST},
        {"en1", "169.254.1.3", IFF_UP | IFF_MULTICAST}
    };
    const auto result = selectLanInterfaces(all, false);
    ASSERT_EQ(result.size(), 1u);
    EXPECT_EQ(result.front().address, "192.168.1.20");
    const auto fallback = selectLanInterfaces({{"tun0", "198.18.0.1", IFF_UP | IFF_POINTOPOINT}}, false);
    ASSERT_EQ(fallback.size(), 1u);
}
} // namespace
} // namespace lanremote
