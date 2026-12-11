#include "platform/factory.hpp"

#if defined(__linux__)
#include "core/wayland_support.hpp"
#include <cstdlib>
#ifdef LANREMOTE_HAS_WAYLAND
#include "platform/linux/wayland_portal.hpp"
#include <mutex>
#endif
#endif

#if defined(__APPLE__)
namespace lanremote::macos {
#elif defined(__linux__)
namespace lanremote::x11 {
#else
#error LanRemote native backends require macOS or Linux
#endif

void initialize();
std::unique_ptr<IPrivacyCurtain> createPrivacyCurtain(IScreenCapturer* capturer);
std::unique_ptr<IScreenCapturer> createScreenCapturer();
std::unique_ptr<IInputInjector> createInputInjector();
std::unique_ptr<IDragDropBackend> createDragDropBackend();
std::unique_ptr<IPermissionChecker> createPermissionChecker();
std::unique_ptr<IPowerAssertion> createPowerAssertion(std::string reason);

} // namespace platform backend

#ifdef LANREMOTE_HAS_WAYLAND
namespace lanremote::wayland {

std::unique_ptr<IScreenCapturer> createScreenCapturer(std::shared_ptr<WaylandPortal> portal);
std::unique_ptr<IInputInjector> createInputInjector(std::shared_ptr<WaylandPortal> portal);
std::unique_ptr<IDragDropBackend> createDragDropBackend(IInputInjector* input);
std::unique_ptr<IPermissionChecker> createPermissionChecker(std::shared_ptr<WaylandPortal> portal);

} // namespace lanremote::wayland
#endif

namespace lanremote {

#ifdef __APPLE__
namespace native = macos;
#else
namespace native = x11;
#endif

#ifdef LANREMOTE_HAS_WAYLAND
namespace {

std::string_view environment(const char* name) {
    const char* value = std::getenv(name);
    return value ? std::string_view(value) : std::string_view{};
}

std::shared_ptr<wayland::WaylandPortal> sharedPortal() {
    static std::weak_ptr<wayland::WaylandPortal> cache;
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    auto portal = cache.lock();
    if (!portal) {
        portal = std::make_shared<wayland::WaylandPortal>();
        cache = portal;
    }
    return portal;
}

} // namespace
#endif

bool usesWaylandPortal() noexcept {
#ifdef LANREMOTE_HAS_WAYLAND
    return detectLinuxSessionKind(environment("XDG_SESSION_TYPE"), environment("WAYLAND_DISPLAY"),
                                  environment("DISPLAY")) == LinuxSessionKind::Wayland;
#else
    return false;
#endif
}

#ifdef LANREMOTE_HAS_WAYLAND
std::shared_ptr<wayland::WaylandPortal> waylandClipboardPortal() {
    return usesWaylandPortal() ? sharedPortal() : nullptr;
}
#endif

void initializePlatform() { native::initialize(); }

std::unique_ptr<IPrivacyCurtain> createPrivacyCurtain(IScreenCapturer* capturer) {
    return native::createPrivacyCurtain(capturer);
}

std::unique_ptr<IScreenCapturer> createScreenCapturer() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (usesWaylandPortal()) {
        return wayland::createScreenCapturer(sharedPortal());
    }
#endif
    return native::createScreenCapturer();
}

std::unique_ptr<IInputInjector> createInputInjector() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (usesWaylandPortal()) {
        return wayland::createInputInjector(sharedPortal());
    }
#endif
    return native::createInputInjector();
}

std::unique_ptr<IDragDropBackend> createDragDropBackend(IInputInjector* input) {
#ifdef LANREMOTE_HAS_WAYLAND
    if (usesWaylandPortal()) return wayland::createDragDropBackend(input);
#else
    static_cast<void>(input);
#endif
    return native::createDragDropBackend();
}

std::unique_ptr<IPermissionChecker> createPermissionChecker() {
#ifdef LANREMOTE_HAS_WAYLAND
    if (usesWaylandPortal()) {
        return wayland::createPermissionChecker(sharedPortal());
    }
#endif
    return native::createPermissionChecker();
}

std::unique_ptr<IPowerAssertion> createPowerAssertion(std::string reason) {
    return native::createPowerAssertion(std::move(reason));
}

} // namespace lanremote
