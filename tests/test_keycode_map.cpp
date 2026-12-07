#include "core/keycode_map.hpp"

#include <gtest/gtest.h>

namespace lanremote {
namespace {

TEST(KeycodeMap, MacOsAndLinuxRoundTrip) {
    EXPECT_EQ(macosKeyCodeToHid(0), hid::A);
    EXPECT_EQ(macosKeyCodeToHid(54), hid::RightMeta);
    EXPECT_EQ(linuxEvdevToHid(46), hid::C);
    EXPECT_EQ(linuxEvdevToHid(103), hid::Up);
    int mac_keys{};
    int linux_keys{};
    for (std::uint16_t code = 0; code < 512; ++code) {
        if (const auto usage = macosKeyCodeToHid(code)) {
            EXPECT_EQ(hidToMacosKeyCode(*usage), code);
            ++mac_keys;
        }
        if (const auto usage = linuxEvdevToHid(code)) {
            EXPECT_EQ(hidToLinuxEvdev(*usage), code);
            ++linux_keys;
        }
    }
    EXPECT_GE(mac_keys, 70);
    EXPECT_GE(linux_keys, 70);
    EXPECT_FALSE(macosKeyCodeToHid(0xffff));
    EXPECT_FALSE(linuxEvdevToHid(0xffff));
}

TEST(KeycodeMap, SmartShortcutsPreserveSideShiftAltAndKeyDirection) {
    const KeyEvent mac{hid::C, true, ModLeftMeta};
    const KeyEvent linux{hid::C, true, ModLeftCtrl};
    EXPECT_EQ(mapOfficeKeyEvent(mac, OsType::MacOS, OsType::Linux, true), linux);
    EXPECT_EQ(mapOfficeKeyEvent(linux, OsType::Linux, OsType::MacOS, true), mac);
    EXPECT_EQ(mapOfficeKeyEvent(mac, OsType::MacOS, OsType::Linux, false), mac);
    EXPECT_EQ(mapOfficeKeyEvent(linux, OsType::Linux, OsType::MacOS, false), linux);
    EXPECT_EQ(mapOfficeKeyEvent(mac, OsType::MacOS, OsType::MacOS, true), mac);
    EXPECT_EQ(mapOfficeKeyEvent(mac, OsType::MacOS, OsType::Unknown, true), mac);
    const KeyEvent redo{hid::Z, false, ModRightMeta | ModLeftShift | ModLeftAlt};
    EXPECT_EQ(mapOfficeKeyEvent(redo, OsType::MacOS, OsType::Linux, true),
              (KeyEvent{hid::Z, false, ModRightCtrl | ModLeftShift | ModLeftAlt}));
    const KeyEvent switchApp{hid::Tab, true, ModLeftMeta};
    EXPECT_EQ(mapOfficeKeyEvent(switchApp, OsType::MacOS, OsType::Linux, true), switchApp);
}

} // namespace
} // namespace lanremote
