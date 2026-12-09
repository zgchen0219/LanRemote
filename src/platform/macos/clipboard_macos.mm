#import <AppKit/AppKit.h>
#include <cstdint>

namespace lanremote {
std::int64_t macosPasteboardChangeCount() {
    return [[NSPasteboard generalPasteboard] changeCount];
}
} // namespace lanremote
