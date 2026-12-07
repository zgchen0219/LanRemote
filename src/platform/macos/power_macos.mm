#include "platform/interfaces.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>

#include <memory>
#include <string>
#include <utility>

namespace lanremote::macos {
namespace {

class MacPowerAssertion final : public IPowerAssertion {
public:
    explicit MacPowerAssertion(std::string reason) : reason_(std::move(reason)) {}

    ~MacPowerAssertion() override { release(); }

    void setActive(bool active) override {
        if (active == active_) {
            return;
        }
        if (active) {
            acquire();
        } else {
            release();
        }
    }

    bool isActive() const noexcept override { return active_; }

private:
    void acquire() {
        CFStringRef cfReason = CFStringCreateWithCString(
            kCFAllocatorDefault, reason_.empty() ? "LanRemote WAN Standby" : reason_.c_str(),
            kCFStringEncodingUTF8);
        if (!cfReason) {
            return;
        }
        IOPMAssertionID id = kIOPMNullAssertionID;
        const IOReturn status = IOPMAssertionCreateWithName(
            kIOPMAssertionTypePreventUserIdleSystemSleep,
            kIOPMAssertionLevelOn,
            cfReason,
            &id);
        CFRelease(cfReason);
        if (status == kIOReturnSuccess) {
            assertion_id_ = id;
            active_ = true;
        }
    }

    void release() noexcept {
        if (!active_) {
            return;
        }
        IOPMAssertionRelease(assertion_id_);
        assertion_id_ = kIOPMNullAssertionID;
        active_ = false;
    }

    std::string reason_;
    IOPMAssertionID assertion_id_{kIOPMNullAssertionID};
    bool active_{false};
};

} // namespace

std::unique_ptr<IPowerAssertion> createPowerAssertion(std::string reason) {
    return std::make_unique<MacPowerAssertion>(std::move(reason));
}

} // namespace lanremote::macos
