#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace lanremote {
std::int64_t macosPasteboardChangeCount() {
    return [[NSPasteboard generalPasteboard] changeCount];
}
bool macosWritePasteboardText(std::string_view utf8) {
    if (utf8.empty()) return false;
    @autoreleasepool {
        NSString* text = [[NSString alloc] initWithBytes:utf8.data()
                                                  length:utf8.size()
                                                encoding:NSUTF8StringEncoding];
        if (!text) return false;
        NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
        [pasteboard clearContents];
        return [pasteboard setString:text forType:NSPasteboardTypeString];
    }
}
bool macosWritePasteboardPng(std::span<const std::uint8_t> png) {
    if (png.empty()) return false;
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:png.data() length:png.size()];
        if (!data) return false;
        NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
        [pasteboard clearContents];
        return [pasteboard setData:data forType:NSPasteboardTypePNG];
    }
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
void* macosBeginNoAppNapActivity(const char* reason) {
    @autoreleasepool {
        NSString* text = reason ? [NSString stringWithUTF8String:reason] : @"LanRemote clipboard sync";
        id<NSObject> token = [[NSProcessInfo processInfo]
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                              reason:text ? text : @"LanRemote clipboard sync"];
        return token ? const_cast<void*>(CFBridgingRetain(token)) : nullptr;
    }
}
void macosEndNoAppNapActivity(void* token) {
    if (!token) return;
    @autoreleasepool {
        id<NSObject> activity = CFBridgingRelease(token);
        [[NSProcessInfo processInfo] endActivity:activity];
    }
}
} // namespace lanremote
