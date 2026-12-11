#pragma once

#include "core/types.hpp"
#include "core/ssh_tunnel_host.hpp"
#include "platform/interfaces.hpp"
#include "core/host_idle.hpp"
#include "core/pin_rate_limiter.hpp"
#include "net/channel.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {

class IClipboard;
class IDragDropBackend;
struct FileTransferProgress;
class TlsContext;
class TrustStore;

enum class WanAccessPolicy : std::uint8_t { Disabled, TrustedOnly, TrustedOrPin };

class NullScreenCapturer final : public IScreenCapturer {
public:
    std::vector<DisplayInfo> displays() const override { return {}; }
    void start(std::uint32_t, unsigned, FrameCallback) override {}
    void stop() override {}
};

class NullInputInjector final : public IInputInjector {
public:
    void injectMouse(const MouseEvent&) override {}
    void injectKey(const KeyEvent&) override {}
    bool inputAvailable() const override { return false; }
};

class SessionHost {
public:
    SessionHost(IScreenCapturer& capture, IInputInjector& input, const TlsContext& identity, TrustStore& trust,
                HostIdleConfig idle = {}, PinRateLimiter::Now pinClock = PinRateLimiter::Clock::now);
    ~SessionHost();

    // Retains the current Control session and rejects new ones until it ends.
    void start(std::string pin, std::string_view address = "0.0.0.0", std::uint16_t port = 17890);
    void stop();
    std::uint16_t port() const;
    void setPin(std::string pin);
    std::string currentPin() const;
    void setPrivacyCurtain(IPrivacyCurtain* curtain);
    void setPrivacyModeAllowed(bool allowed);
    bool isPrivacyModeActive() const;
    void setWanAccessPolicy(WanAccessPolicy policy);
    void setSshTunnelConfig(SshTunnelConfig config);
    void setSshOnlyMode(bool enabled);
    std::size_t activeSshTunnelCount() const;
    // Invoked on a pre-auth worker. Dispatch to the owner before calling stop().
    void setPinRotatedCallback(std::function<void(std::string)> callback);
    // Takes ownership of the streams, closing them if admission fails.
    bool acceptPreboundSession(PreboundChannels channels);

    // Setup before start(). Keep the clipboard adapter alive until stop() returns.
    void setClipboard(IClipboard* clipboard);
    // Configure before starting the Host. The backend must outlive the session.
    void setDragDropBackend(IDragDropBackend* backend, std::function<void(bool)> on_input_paused = {});
    void setWaylandPasteFallback(bool enabled);
    void setWaylandReverseCapture(bool enabled);
    void setSessionStateCallback(std::function<void(bool)> callback,
                                 std::function<void()> bulkReady = {});
    bool hasActiveSession() const;
    void setOpenDropDirectory(std::function<void(std::filesystem::path)> open);
    void setDownloadDirectory(std::filesystem::path directory);
    void setFileTransferProgress(std::function<void(FileTransferProgress)> callback);
    void clipboardChanged();
    std::string sendFile(const std::filesystem::path& path, std::string filename = {});
    void cancelFile(std::string_view transfer_id);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace lanremote
