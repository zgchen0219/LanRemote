#pragma once

#include "platform/interfaces.hpp"
#include <memory>

namespace lanremote {

// Call before other desktop libraries initialize the platform connection.
void initializePlatform();
#ifdef LANREMOTE_HAS_WAYLAND
namespace wayland { class WaylandPortal; }
std::shared_ptr<wayland::WaylandPortal> waylandClipboardPortal();
#endif
bool usesWaylandPortal() noexcept;
std::unique_ptr<IScreenCapturer> createScreenCapturer();
std::unique_ptr<IPrivacyCurtain> createPrivacyCurtain(IScreenCapturer* capturer);
std::unique_ptr<IInputInjector> createInputInjector();
std::unique_ptr<IDragDropBackend> createDragDropBackend(IInputInjector* input);
std::unique_ptr<IPermissionChecker> createPermissionChecker();
std::unique_ptr<IPowerAssertion> createPowerAssertion(std::string reason = "LanRemote WAN Standby");

} // namespace lanremote
