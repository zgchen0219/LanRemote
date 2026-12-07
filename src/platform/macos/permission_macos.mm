#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include "platform/factory.hpp"

namespace lanremote::macos {
namespace {

void openPrivacySettings(NSString* pane) {
    NSURL* url = [NSURL URLWithString:
        [@"x-apple.systempreferences:com.apple.preference.security?" stringByAppendingString:pane]];
    [[NSWorkspace sharedWorkspace] openURL:url];
}

class PermissionChecker final : public IPermissionChecker {
public:
    bool canCaptureScreen() const override {
        return CGPreflightScreenCaptureAccess();
    }

    bool canInjectInput() const override {
        return AXIsProcessTrusted();
    }

    void requestScreenCapture() override {
        @autoreleasepool {
            if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) {
                openPrivacySettings(@"Privacy_ScreenCapture");
            }
        }
    }

    void requestInputInjection() override {
        @autoreleasepool {
            NSDictionary* options = @{(__bridge NSString*)kAXTrustedCheckOptionPrompt: @YES};
            if (!AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options)) {
                openPrivacySettings(@"Privacy_Accessibility");
            }
        }
    }
};

} // namespace

void initialize() {}
std::unique_ptr<IPermissionChecker> createPermissionChecker() { return std::make_unique<PermissionChecker>(); }

} // namespace lanremote::macos
