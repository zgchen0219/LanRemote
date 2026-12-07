#include "platform/linux/x11_backend.hpp"
#include "core/wayland_support.hpp"
#ifdef LANREMOTE_HAS_WAYLAND
#include "platform/linux/wayland_portal.hpp"
#endif

#include <X11/extensions/XTest.h>
#include <X11/extensions/Xrandr.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace lanremote::x11 {
namespace {

bool waylandSession() {
    const auto environment = [](const char* name) {
        const char* value = std::getenv(name);
        return value ? std::string_view(value) : std::string_view{};
    };
    if (detectLinuxSessionKind(environment("XDG_SESSION_TYPE"), environment("WAYLAND_DISPLAY"),
                               environment("DISPLAY")) != LinuxSessionKind::Wayland) {
        return false;
    }
#ifndef LANREMOTE_HAS_WAYLAND
    static const bool logged = [] {
        std::fputs("LanRemote: this build omits Wayland support. Use a Wayland-enabled build or a native X11 session.\n",
                   stderr);
        return true;
    }();
    return logged;
#else
    return true;
#endif
}

bool initializeXlib() {
    static const bool initialized = [] {
        if (!XInitThreads()) {
            std::fputs("LanRemote: Xlib could not initialize its threading support.\n", stderr);
            return false;
        }
        return true;
    }();
    return initialized;
}

class PermissionChecker final : public IPermissionChecker {
public:
    bool canCaptureScreen() const override { return static_cast<bool>(openDisplay()); }

    bool canInjectInput() const override {
        auto display = openDisplay();
        return display && hasXTest(display.get());
    }

    void requestScreenCapture() override {
        if (!canCaptureScreen() && !waylandSession()) {
            std::fputs("LanRemote: connect to the active X11 desktop with valid DISPLAY and Xauthority credentials.\n",
                       stderr);
        }
    }

    void requestInputInjection() override {
        if (!canInjectInput() && !waylandSession()) {
            std::fputs("LanRemote: input requires access to an X11 server with the XTEST extension.\n", stderr);
        }
    }
};

} // namespace

void initialize() { static_cast<void>(initializeXlib()); }

DisplayHandle openDisplay() {
    if (!initializeXlib() || waylandSession()) {
        return {};
    }
    return DisplayHandle(XOpenDisplay(nullptr));
}

bool hasXTest(Display* display) {
    int event{}, error{}, major{}, minor{};
    return XTestQueryExtension(display, &event, &error, &major, &minor);
}

std::vector<DisplayTarget> displayTargets(Display* display) {
    const auto root = DefaultRootWindow(display);
    std::vector<DisplayTarget> targets;
    int major{}, minor{};
    if (XRRQueryVersion(display, &major, &minor) && (major > 1 || (major == 1 && minor >= 2))) {
        const bool current = major > 1 || minor >= 3;
        const std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)> resources(
            current ? XRRGetScreenResourcesCurrent(display, root) : XRRGetScreenResources(display, root),
            XRRFreeScreenResources);
        if (resources) {
            const auto primary = current ? XRRGetOutputPrimary(display, root) : None;
            for (int i = 0; i < resources->ncrtc; ++i) {
                const auto id = resources->crtcs[i];
                const std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)> crtc(
                    XRRGetCrtcInfo(display, resources.get(), id), XRRFreeCrtcInfo);
                if (!crtc || crtc->mode == None || crtc->width == 0 || crtc->height == 0) {
                    continue;
                }

                std::string name = "Display " + std::to_string(id);
                bool isPrimary = false;
                for (int outputIndex = 0; outputIndex < crtc->noutput; ++outputIndex) {
                    const auto outputId = crtc->outputs[outputIndex];
                    const std::unique_ptr<XRROutputInfo, decltype(&XRRFreeOutputInfo)> output(
                        XRRGetOutputInfo(display, resources.get(), outputId), XRRFreeOutputInfo);
                    if (output && output->name && output->nameLen > 0 &&
                        (outputIndex == 0 || outputId == primary)) {
                        name.assign(output->name, static_cast<std::size_t>(output->nameLen));
                    }
                    isPrimary = isPrimary || outputId == primary;
                }

                targets.push_back({{static_cast<std::uint32_t>(id), std::move(name),
                                    static_cast<int>(crtc->width), static_cast<int>(crtc->height),
                                    1.0f, isPrimary}, crtc->x, crtc->y});
            }
        }
    }
    if (targets.empty()) {
        XWindowAttributes geometry{};
        const int screen = DefaultScreen(display);
        const bool queried = XGetWindowAttributes(display, root, &geometry);
        const int width = queried ? geometry.width : DisplayWidth(display, screen);
        const int height = queried ? geometry.height : DisplayHeight(display, screen);
        targets.push_back({{0, "Primary display", width, height, 1.0f, true}, 0, 0});
    } else if (std::ranges::none_of(targets, [](const DisplayTarget& target) {
                   return target.info.is_primary;
               })) {
        targets.front().info.is_primary = true;
    }
    return targets;
}

class NoopPowerAssertion final : public IPowerAssertion {
public:
    void setActive(bool) override {}
    bool isActive() const noexcept override { return false; }
};

std::unique_ptr<IPermissionChecker> createPermissionChecker() { return std::make_unique<PermissionChecker>(); }

std::unique_ptr<IPowerAssertion> createPowerAssertion(std::string) {
    return std::make_unique<NoopPowerAssertion>();
}

} // namespace lanremote::x11

#ifdef LANREMOTE_HAS_WAYLAND
namespace lanremote::wayland {
namespace {

class PortalPermissionChecker final : public IPermissionChecker {
public:
    explicit PortalPermissionChecker(std::shared_ptr<WaylandPortal> portal) : portal_(std::move(portal)) {}

    bool canCaptureScreen() const override { return portal_->canCaptureScreen(); }
    bool canInjectInput() const override { return portal_->canInjectInput(); }
    void requestScreenCapture() override { portal_->requestAuthorization(); }
    void requestInputInjection() override { portal_->requestAuthorization(); }

private:
    std::shared_ptr<WaylandPortal> portal_;
};

} // namespace

std::unique_ptr<IPermissionChecker> createPermissionChecker(std::shared_ptr<WaylandPortal> portal) {
    return std::make_unique<PortalPermissionChecker>(std::move(portal));
}

} // namespace lanremote::wayland
#endif
