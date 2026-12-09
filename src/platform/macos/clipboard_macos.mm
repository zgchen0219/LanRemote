#import <AppKit/AppKit.h>
#include <cstdint>
#include <filesystem>
#include <vector>

namespace lanremote {
std::int64_t macosPasteboardChangeCount() {
    return [[NSPasteboard generalPasteboard] changeCount];
}
bool macosWritePasteboardFileUrls(const std::vector<std::filesystem::path>& paths) {
    if (paths.empty()) return false;
    @autoreleasepool {
        NSMutableArray<NSURL*>* urls = [NSMutableArray arrayWithCapacity:paths.size()];
        for (const auto& path : paths) {
            NSURL* url = [NSURL fileURLWithFileSystemRepresentation:path.c_str() isDirectory:NO relativeToURL:nil];
            if (!url) return false;
            [urls addObject:url];
        }
        NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
        [pasteboard clearContents];
        return [pasteboard writeObjects:urls];
    }
}
} // namespace lanremote
