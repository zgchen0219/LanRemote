#pragma once

#include <X11/Xlib.h>

#include <atomic>
#include <mutex>

namespace lanremote::x11 {

// Xlib reports request failures through a process-wide handler. Serialize the
// traps and consume only errors for this thread and its private display.
class RequestErrorTrap {
public:
    explicit RequestErrorTrap(Display* display) : display_(display), lock_(mutex_) {
        previous_.store(XSetErrorHandler(&handle));
        active_ = this;
    }

    ~RequestErrorTrap() {
        XSetErrorHandler(previous_.load());
        active_ = nullptr;
    }

    bool sync() const {
        XSync(display_, False);
        return !failed_;
    }

    bool succeeded() const { return !failed_; }

private:
    static int handle(Display* display, XErrorEvent* event) {
        if (active_ && active_->display_ == display) {
            active_->failed_ = true;
            return 0;
        }
        if (const auto previous = previous_.load(); previous && previous != &handle) {
            return previous(display, event);
        }
        return 0;
    }

    inline static std::mutex mutex_;
    inline static std::atomic<XErrorHandler> previous_{};
    inline static thread_local RequestErrorTrap* active_{};
    Display* display_;
    std::unique_lock<std::mutex> lock_;
    bool failed_{};
};


} // namespace lanremote::x11
