#include "core/session_host.hpp"

#include "codec/encoder.hpp"
#include "core/cursor_shape.hpp"
#include "core/session_protocol.hpp"
#include "core/office_channels.hpp"
#include "core/wan_abr_controller.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "platform/interfaces.hpp"

#ifdef __APPLE__
#include "platform/macos/pixel_buffer.hpp"
#endif
#include <asio/post.hpp>
#include <asio/thread_pool.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <spdlog/spdlog.h>
#include <unistd.h>

#ifndef LANREMOTE_VERSION
#define LANREMOTE_VERSION "0.1.0"
#endif

namespace lanremote {
namespace {

using namespace session;

struct StreamSettings {
    std::uint32_t display{};
    int bitrate{15000};
    int fps{60};
    int maxWidth{};
    int maxHeight{};
    VideoQualityMode quality{VideoQualityMode::Clarity};
    bool operator==(const StreamSettings&) const = default;
};

struct HostPrivacyPolicy {
    std::atomic_bool allowed{true};
    std::atomic<std::chrono::steady_clock::time_point> escapeUntil{};
};

class HostSession : public std::enable_shared_from_this<HostSession> {
public:
    HostSession(IScreenCapturer& capture, IInputInjector& input, std::shared_ptr<IChannel> control,
                std::vector<DisplayInfo> displays, OfficeOptions officeOptions, HostIdleConfig idle,
                IDragDropBackend* dragBackend, std::function<void(bool)> onInputPaused,
                IPrivacyCurtain* curtain, HostPrivacyPolicy& privacyPolicy, bool trustedBeforeSession,
                asio::thread_pool& privacyTasks)
        : token(generateRandomHex(24)), fingerprint(control->getPeerFingerprintSha256()),
          kind(control->transportKind()), control_(std::move(control)),
          capture_(capture), input_(input), displays_(std::move(displays)),
          dragBackend_(dragBackend), onInputPaused_(std::move(onInputPaused)),
          curtain_(curtain), privacyPolicy_(privacyPolicy), trustedBeforeSession_(trustedBeforeSession),
          privacyTasks_(privacyTasks),
          office_(makeOffice(std::move(officeOptions))),
          idleConfig_(adjustIdleForTransport(idle, kind)),
          attachedDeadline_(std::chrono::steady_clock::now() + 10s) {
        const auto primary = std::ranges::find(displays_, true, &DisplayInfo::is_primary);
        settings_.display = primary == displays_.end() ? displays_.front().id : primary->id;
        if (kind != TransportKind::LanTls) {
            settings_.maxWidth = 2560;
            settings_.maxHeight = 1440;
        }
    }

    static HostIdleConfig adjustIdleForTransport(HostIdleConfig idle, TransportKind transport) {
        if (idle.min_refresh_interval_ms.count() == 0) idle.min_refresh_interval_ms = 2500ms;
        if (idle.static_threshold_ms == HostIdleConfig{}.static_threshold_ms) {
            idle.static_threshold_ms = transport == TransportKind::LanTls ? 500ms : 900ms;
        }
        if (idle.static_refine_frames == 0) idle.static_refine_frames = 2;
        return idle;
    }

    std::function<void()> onEnded;

    void startControl() {
        inputThread_ = std::jthread([this] { inputLoop(); });
        const auto weak = weak_from_this();
        control_->startAsync([weak](Packet packet) {
            if (const auto self = weak.lock()) {
                self->controlPacket(std::move(packet));
            }
        }, [weak](std::string) {
            if (const auto self = weak.lock()) {
                self->cancel();
            }
        });
    }

    bool attach(std::shared_ptr<IChannel> connection) {
        std::lock_guard lock(stateMutex_);
        if (stopped_ || media_ || std::chrono::steady_clock::now() > attachedDeadline_ ||
            !constantTimeEquals(fingerprint, connection->getPeerFingerprintSha256())) {
            return false;
        }
        media_ = std::move(connection);
        ready_.notify_all();
        const auto weak = weak_from_this();
        media_->startAsync([](Packet) {}, [weak](std::string) {
            if (const auto self = weak.lock()) {
                self->cancel();
            }
        });
        const auto media = media_;
        senderThread_ = std::jthread([this, media] { sendLoop(*media); });
        encoderThread_ = std::jthread([this] { encodeLoop(); });
        return true;
    }

    bool attachBulk(const std::shared_ptr<IChannel>& connection) {
        return !stale() && constantTimeEquals(fingerprint, connection->getPeerFingerprintSha256()) &&
            office_->attachBulk(connection);
    }

    std::shared_ptr<OfficeChannels> office() const { return office_; }

    bool stale() const {
        std::lock_guard lock(stateMutex_);
        return stopped_ || (!media_ && std::chrono::steady_clock::now() > attachedDeadline_);
    }

    void cancel() { end(true); }

    void end(bool abort) {
        if (stopped_.exchange(true)) {
            return;
        }
        ready_.notify_all();
        {
            std::lock_guard lock(privacyMutex_);
            ++privacyGeneration_;
            if (curtain_) curtain_->disable();
        }
        if (onEnded) onEnded();
        if (abort) {
            control_->cancel();
        }
        {
            std::lock_guard lock(stateMutex_);
            if (media_) {
                media_->cancel();
            }
        }
        ready_.notify_all();
        sendReady_.notify_one();
        {
            std::lock_guard lock(inputMutex_);
            inputQueue_.clear();
        }
        inputReady_.notify_one();
        cancelDelivery();
        office_->close();
    }

    void stop() {
        end(false);
        control_->close();
        if (encoderThread_.joinable()) {
            encoderThread_.join();
        }
        if (senderThread_.joinable()) {
            senderThread_.join();
        }
        if (inputThread_.joinable()) {
            inputThread_.join();
        }
        std::jthread delivery;
        std::jthread watchdog;
        {
            std::lock_guard lock(deliveryMutex_);
            delivery = std::move(deliveryThread_);
            watchdog = std::move(deliveryWatchdog_);
        }
        if (delivery.joinable()) delivery.join();
        if (watchdog.joinable()) watchdog.join();
        if (media_) {
            media_->close();
        }

    }

    void revokePrivacy() {
        std::lock_guard lock(privacyMutex_);
        if (stopped_ || !curtain_ || !curtain_->isActive()) return;
        ++privacyGeneration_;
        curtain_->disable();
        sendPrivacy({false, false, false, "none", "policy_denied", {}});
    }

    const std::string token;
    const std::string fingerprint;
    const TransportKind kind;

private:
    std::shared_ptr<OfficeChannels> makeOffice(OfficeOptions options) {
        if (options.local_capabilities.dnd) {
            options.delivery_timeout = 5s;
            options.drag_callbacks.deliver = [this](const DragDrop& drop, const DragDropController::Paths& paths) {
                return beginDelivery(drop, paths);
            };
            options.drag_callbacks.cancel_delivery = [this](std::string_view) { cancelDelivery(); };
            options.drag_callbacks.on_hover = [this](const DragPosition& position) {
                if (!canHover(position)) return;
                queueInput(MouseEvent{position.display_id, MouseEventKind::Move, static_cast<float>(position.norm_x),
                                      static_cast<float>(position.norm_y), MouseButton::None});
            };
            options.drag_callbacks.probe_target = [this](const DragPosition& position) -> std::optional<DragTargetHint> {
                if (!canHover(position)) return {};
                return dragBackend_->probeDropTarget(position.display_id, position.norm_x, position.norm_y);
            };
        }
        if (options.local_capabilities.reverse) {
            options.drag_callbacks.capture_reverse = [this](const DragReverseProbe& probe) {
                const auto& pos = probe.position;
                if (!dragBackend_->supportsReverseCapture()) return DragDropController::Paths{};
                auto files = dragBackend_->captureActiveDrag(pos.display_id, pos.norm_x, pos.norm_y);
                if (dragBackend_->reverseCaptureReleasesPointer()) buttons_.erase(MouseButton::Left);
                if (!files.empty()) {
                    buttons_.erase(MouseButton::Left);
                    releaseTrackedInput();
                }
                DragDropController::Paths paths;
                for (auto& file : files) paths.push_back(std::move(file.path));
                return paths;
            };
        }
        return std::make_shared<OfficeChannels>(control_, std::move(options));
    }

    bool canHover(const DragPosition& position) const {
        return !stopped_ && !inputPaused_ &&
               std::ranges::find(displays_, position.display_id, &DisplayInfo::id) != displays_.end();
    }

    void releaseTrackedInput() {
        // Also release explicitly tracked events for injectors that implement releaseAll as a no-op.
        for (auto [usage, event] : keys_) {
            event.down = false;
            event.modifiers = 0;
            try { input_.injectKey(event); } catch (...) {}
        }
        for (auto [button, event] : buttons_) {
            event.event_kind = MouseEventKind::ButtonUp;
            try { input_.injectMouse(event); } catch (...) {}
        }
        keys_.clear();
        buttons_.clear();
        try { input_.releaseAll(); } catch (...) {}
    }

    void setInputPaused(bool pause) {
        {
            std::lock_guard dispatch(inputDispatchMutex_);
            if (inputPaused_.exchange(pause) == pause) return;
            if (pause) {
                std::lock_guard queue(inputMutex_);
                ++inputEpoch_;
                inputQueue_.clear();
            }
            releaseTrackedInput();
        }
        if (onInputPaused_) {
            try { onInputPaused_(pause); } catch (...) {}
        }
    }

    void cancelDelivery() {
        std::lock_guard lock(deliveryMutex_);
        deliveryStop_.request_stop();
        deliveryWatchdog_.request_stop();
        setInputPaused(false);
    }

    DeliveryResult beginDelivery(const DragDrop& drop, const DragDropController::Paths& paths) {
        if (!dragBackend_ || std::ranges::find(displays_, drop.position.display_id, &DisplayInfo::id) == displays_.end()) {
            return DeliveryResult::Unsupported;
        }
        std::lock_guard lock(deliveryMutex_);
        if (stopped_) return DeliveryResult::Failed;
        if (deliveryThread_.joinable()) deliveryThread_.join();
        if (deliveryWatchdog_.joinable()) deliveryWatchdog_.join();
        deliveryStop_ = std::stop_source{};
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        setInputPaused(true);
        try {
            deliveryWatchdog_ = std::jthread([this, deadline, cancel = deliveryStop_](std::stop_token stop) mutable {
                std::mutex mutex;
                std::unique_lock lock(mutex);
                std::condition_variable_any timer;
                timer.wait_until(lock, stop, deadline, [] { return false; });
                if (!stop.stop_requested()) {
                    cancel.request_stop();
                    setInputPaused(false);
                }
            });
            deliveryThread_ = std::jthread([this, drop, paths, stop = deliveryStop_.get_token(),
                                             disarm = deliveryWatchdog_.get_stop_source()]() mutable {
                auto result = DeliveryResult::Failed;
                try {
                    std::vector<DraggedFileMeta> files;
                    files.reserve(paths.size());
                    for (const auto& path : paths) {
                        if (stop.stop_requested()) return;
                        files.push_back({path, path.filename().string(), std::filesystem::file_size(path)});
                    }
                    if (stop.stop_requested()) return;
                    const auto& pos = drop.position;
                    const auto delivery = dragBackend_->deliverDrop(pos.display_id, pos.norm_x, pos.norm_y, files, stop);
                    switch (delivery.status) {
                    case DropDeliveryStatus::Delivered: result = DeliveryResult::Delivered; break;
                    case DropDeliveryStatus::FallbackPasteUsed: result = DeliveryResult::FallbackPaste; break;
                    case DropDeliveryStatus::Unsupported: result = DeliveryResult::Unsupported; break;
                    case DropDeliveryStatus::Failed: break;
                    }
                    if (!delivery.detail.empty()) spdlog::debug("Host drop delivery: {}", delivery.detail);
                } catch (const std::exception& error) {
                    spdlog::debug("Host drop delivery failed: {}", error.what());
                } catch (...) {
                    spdlog::debug("Host drop delivery failed");
                }
                disarm.request_stop();
                if (!stop.stop_requested()) {
                    setInputPaused(false);
                    office_->dragController()->completeDelivery(drop.drag_id, result);
                }
            });
        } catch (...) {
            deliveryWatchdog_.request_stop();
            setInputPaused(false);
            throw;
        }
        return DeliveryResult::Pending;
    }

    void sendPrivacy(const PrivacyModeState& state) {
        if (!control_->trySendPacket(makeJsonPacket(MsgType::PrivacyModeState, 0, encodePrivacyState(state)), 64)) {
            // The viewer must receive the authoritative state or lose this session.
            control_->cancel();
        }
    }

    void queuePrivacy(PrivacyModeRequest request) {
        if (pendingPrivacy_.fetch_add(1) >= 2) {
            --pendingPrivacy_;
            control_->cancel();
            return;
        }
        const auto weak = weak_from_this();
        asio::post(privacyTasks_, [weak, request] {
            if (const auto self = weak.lock()) {
                try { self->applyPrivacy(request); }
                catch (...) { self->control_->cancel(); }
                --self->pendingPrivacy_;
            }
        });
    }

    void applyPrivacy(const PrivacyModeRequest& req) {
        std::unique_lock lock(privacyMutex_);
        if (stopped_) return;
        PrivacyModeState state;
        if (!req.enabled) {
            ++privacyGeneration_;
            if (curtain_) curtain_->disable();
            state.reason = "user_toggle";
        } else if (!trustedBeforeSession_ || !privacyPolicy_.allowed) {
            state.reason = "policy_denied";
        } else if (std::chrono::steady_clock::now() < privacyPolicy_.escapeUntil.load()) {
            state.reason = "local_escape_cooldown";
        } else if (!curtain_) {
            state.reason = "unsupported";
        } else if (curtain_->isActive()) {
            state = activePrivacy_;
        } else {
            std::uint32_t display;
            lock.unlock();
            {
                std::unique_lock settingsLock(stateMutex_);
                if (!media_ && !ready_.wait_until(settingsLock, attachedDeadline_, [this] { return stopped_ || media_; })) {
                    state.reason = "error";
                    state.message = "The media channel did not attach";
                }
                display = settings_.display;
            }
            lock.lock();
            if (stopped_) return;
            if (state.reason == "error") return sendPrivacy(state);
            if (!privacyPolicy_.allowed) return sendPrivacy({false, false, false, "none", "policy_denied", {}});
            try {
                const auto weak = weak_from_this();
                const auto generation = ++privacyGeneration_;
                const auto result = curtain_->enable({req.lock_local_input, req.mute_audio, req.all_displays, display},
                    [weak, generation](std::string) {
                        if (auto self = weak.lock()) {
                            std::lock_guard escapeLock(self->privacyMutex_);
                            if (self->stopped_ || generation != self->privacyGeneration_) return;
                            self->privacyPolicy_.escapeUntil = std::chrono::steady_clock::now() + 10s;
                            ++self->privacyGeneration_;
                            self->curtain_->disable();
                            self->sendPrivacy({false, false, false, "none", "local_escape", {}});
                        }
                    });
                if (stopped_) return;
                if (!privacyPolicy_.allowed) {
                    curtain_->disable();
                    return sendPrivacy({false, false, false, "none", "policy_denied", {}});
                }
                state = {result.active, result.input_locked, result.audio_muted, result.backend,
                         result.reason.empty() ? (result.ok ? "user_toggle" : "error") : result.reason, result.message};
                if (state.active) activePrivacy_ = state;
            } catch (...) {
                curtain_->disable();
                state.reason = "error";
            }
        }
        sendPrivacy(state);
    }

    void controlPacket(Packet packet) {
        if (stopped_) {
            return;
        }
        try {
            if (packet.header.type == MsgType::DragReverseProbe) {
                if (office_->reverseNegotiated()) queueInput(std::get<DragReverseProbe>(decodeDragMessage(packet)));
                return;
            }
            if (isRemoteFileMessage(packet.header.type)) {
                office_->receiveRemoteFileRequest(packet);
                return;
            }
            if (isDragMessage(packet.header.type)) {
                office_->receiveDragMessage(packet);
                return;
            }
            switch (packet.header.type) {
            case MsgType::PrivacyModeRequest:
                if (auto req = decodePrivacyRequest(decodeJson(packet))) queuePrivacy(*req);
                break;
            case MsgType::ClipboardSync:
                office_->receiveClipboard(packet, ChannelType::Control);
                break;
            case MsgType::Ping:
                decodeHeartbeat(packet.payload);
                control_->trySendPacket(makePacket(MsgType::Pong, packet.header.seq_or_ts, std::move(packet.payload)));
                {
                    std::lock_guard lock(cursorMutex_);
                    flushCursor();
                }
                break;
            case MsgType::MouseEvent: {
                auto event = decodeMouseEvent(packet.payload);
                if (std::ranges::find(displays_, event.display_id, &DisplayInfo::id) != displays_.end()) {
                    queueInput(event);
                }
                break;
            }
            case MsgType::KeyEvent:
                queueInput(decodeKeyEvent(packet.payload));
                break;
            case MsgType::RequestIdr:
                needIdr_ = true;
                noteActivity();
                break;
            case MsgType::SelectDisplay: {
                const auto selection = decodeJson(packet);
                const StreamSettings requested{selection.at("display_id").get<std::uint32_t>(),
                    selection.at("bitrate_kbps").get<int>(), selection.at("max_fps").get<int>(),
                    selection.value("max_width", 0), selection.value("max_height", 0),
                    selection.value("quality_mode", "clarity") == "smooth"
                        ? VideoQualityMode::Smooth : VideoQualityMode::Clarity};
                if (requested.bitrate < 500 || requested.bitrate > 100000 || requested.fps < 1 || requested.fps > 120 ||
                    requested.maxWidth < 0 || requested.maxHeight < 0 ||
                    std::ranges::find(displays_, requested.display, &DisplayInfo::id) == displays_.end()) {
                    break;
                }
                {
                    std::lock_guard lock(stateMutex_);
                    settings_ = requested;
                    settingsDirty_ = true;
                }
                ready_.notify_one();
                break;
            }
            default:
                break;
            }
        } catch (const std::exception& error) {
            spdlog::warn("Host control message failed: {}", error.what());
        }
    }

    using InputEvent = std::variant<MouseEvent, KeyEvent, DragReverseProbe>;

    void queueInput(InputEvent event) {
        {
            std::lock_guard lock(inputMutex_);
            if (stopped_ || inputPaused_) {
                return;
            }
            const auto* move = std::get_if<MouseEvent>(&event);
            if (move && move->event_kind == MouseEventKind::Move && !inputQueue_.empty()) {
                const auto* last = std::get_if<MouseEvent>(&inputQueue_.back());
                if (last && last->event_kind == MouseEventKind::Move && last->display_id == move->display_id) {
                    inputQueue_.back() = std::move(event);
                    return;
                }
            }
            if (inputQueue_.size() < 512) {
                inputQueue_.push_back(std::move(event));
                inputReady_.notify_one();
                return;
            }
        }
        spdlog::warn("Host input queue exceeded its limit; releasing held input");
        cancel();
    }

    void handleInput(const MouseEvent& event) {
        if (event.button == MouseButton::Left && event.event_kind == MouseEventKind::ButtonDown &&
            !buttons_.contains(MouseButton::Left)) {
            reverseProbed_ = false;
            if (dragBackend_ && office_->reverseNegotiated()) dragBackend_->recordDragStart();
        }
        input_.injectMouse(event);
        if (event.event_kind == MouseEventKind::ButtonDown) {
            buttons_[event.button] = event;
        } else if (event.event_kind == MouseEventKind::ButtonUp) {
            buttons_.erase(event.button);
        } else if (event.event_kind == MouseEventKind::Move) {
            for (auto& [button, held] : buttons_) {
                held.norm_x = event.norm_x;
                held.norm_y = event.norm_y;
                held.display_id = event.display_id;
            }
        }
    }

    void handleInput(const DragReverseProbe& probe) {
        if (reverseProbed_ || !buttons_.contains(MouseButton::Left) ||
            std::ranges::find(displays_, probe.position.display_id, &DisplayInfo::id) == displays_.end()) return;
        reverseProbed_ = true;
        office_->dragController()->receive(probe);
    }

    void handleInput(const KeyEvent& event) {
        input_.injectKey(event);
        if (event.down) {
            keys_[event.hid_usage] = event;
        } else {
            keys_.erase(event.hid_usage);
        }
    }

    void inputLoop() {
        while (true) {
            InputEvent event;
            std::uint64_t epoch{};
            {
                std::unique_lock lock(inputMutex_);
                inputReady_.wait(lock, [&] { return stopped_ || !inputQueue_.empty(); });
                if (stopped_) {
                    break;
                }
                event = std::move(inputQueue_.front());
                inputQueue_.pop_front();
                epoch = inputEpoch_;
            }
            try {
                {
                    std::lock_guard dispatch(inputDispatchMutex_);
                    if (inputPaused_ || stopped_ || epoch != inputEpoch_) continue;
                    std::visit([this](const auto& input) { handleInput(input); }, event);
                }
                noteActivity();
            } catch (const std::exception& error) {
                spdlog::warn("Host input injection failed: {}", error.what());
            }
        }
        std::lock_guard dispatch(inputDispatchMutex_);
        releaseTrackedInput();
    }

    void noteActivity() {
        {
            std::lock_guard lock(stateMutex_);
            activity_ = true;
        }
        ready_.notify_one();
    }

    void publishCursor(CursorShape shape) {
        if (stopped_) {
            return;
        }
        shape.shape_id = cursorShapeId(shape);
        const auto identity = std::pair{shape.shape_id, shape.visible};
        std::lock_guard lock(cursorMutex_);
        if (identity == sentCursor_) {
            pendingCursor_.reset();
            return;
        }
        pendingCursor_ = std::move(shape);
        flushCursor();
    }

    void flushCursor() {
        if (!pendingCursor_ || stopped_) {
            return;
        }
        if (control_->trySendPacket(makePacket(MsgType::CursorShape, 0, encodeCursorShape(*pendingCursor_)))) {
            sentCursor_ = std::pair{pendingCursor_->shape_id, pendingCursor_->visible};
            pendingCursor_.reset();
        }
    }

    void encodeLoop() {
        const bool wanMode = kind != TransportKind::LanTls;
        unsigned forcedIdrs{};
        HostIdleScheduler idle(idleConfig_);
        const bool relay = kind == TransportKind::WanQuicRelay;
        WanAbrConfig abrConfig;
        abrConfig.sample_interval = 200ms;
        abrConfig.drop_hold = 1000ms;
        abrConfig.initial_bitrate_kbps = relay ? 8000 : 10000;
        abrConfig.min_bitrate_kbps = relay ? 1200 : 1500;
        abrConfig.max_bitrate_kbps = 15000;
        abrConfig.downscale_threshold_kbps = 2000;
        if (relay) {
            abrConfig.upscale_threshold_kbps = 4000;
            abrConfig.ramp_hold = 4000ms;
        }
        std::shared_ptr<IChannel> mediaChannel;
        {
            std::lock_guard lock(stateMutex_);
            mediaChannel = media_;
        }
        const auto initialTransport = relay && mediaChannel ? mediaChannel->metrics() : TransportMetrics{};
        abrConfig.max_bitrate_kbps = relayBitrateLimit(initialTransport, abrConfig.max_bitrate_kbps);
        abrConfig.initial_bitrate_kbps = std::min(abrConfig.initial_bitrate_kbps, abrConfig.max_bitrate_kbps);
        WanAbrController abr(abrConfig);
        auto nextAbrCheck = HostIdleScheduler::Clock::now() + abr.sampleInterval();
        auto throughputStart = HostIdleScheduler::Clock::now();
        std::uint64_t encodedBits{};
        std::optional<double> actualBps;
        auto nextDynamicFrame = HostIdleScheduler::Clock::time_point{};
        bool pendingFrame{};
        std::optional<RawVideoFrame> retained;
        const auto fallbackFrame = [&] {
#ifdef __APPLE__
            if (retained && retained->macos_pixel_buffer) {
                FrameBufferPool pool;
                if (macos::copyNv12(static_cast<CVPixelBufferRef>(retained->macos_pixel_buffer.get()), *retained, pool)) {
                    pendingFrame = true;
                    needIdr_ = true;
                    return;
                }
            }
#endif
            retained.reset();
        };
        std::optional<std::int64_t> lastPts;
        std::unique_ptr<Encoder> encoder;
        std::optional<StreamSettings> current;
        bool hardware{};
        int width{};
        int height{};
        int encoderFps{};
        int clarityFps{};
        HostIdleScheduler::Clock::time_point lastFpsChange{};
        bool encoderPreferSpeed{};
        auto format = PixelFormat::BGRA;
        auto matrix = ColorMatrix::Unknown;
        auto metricsStart = HostIdleScheduler::Clock::now();
        unsigned encodeCount{};
        std::chrono::nanoseconds encodeTime{};
        try {
            if (capture_.supportsCursorOffload()) {
                const auto weak = weak_from_this();
                capture_.setCursorCallback([weak](CursorShape shape) {
                    if (const auto session = weak.lock()) {
                        session->publishCursor(std::move(shape));
                    }
                });
            }
            while (!stopped_) {
                std::optional<RawVideoFrame> raw;
                StreamSettings requested;
                bool activity{};
                {
                    std::unique_lock lock(stateMutex_);
                    ready_.wait(lock, [this] { return stopped_ || mediaOutstanding_ < 2; });
                    const auto wake = [&] {
                        return stopped_ || latest_ || activity_ || (retained && needIdr_) ||
                               !current || settingsDirty_;
                    };
                    auto deadline = retained ? idle.nextDeadline() : std::nullopt;
                    if (pendingFrame && (!deadline || nextDynamicFrame < *deadline)) deadline = nextDynamicFrame;
                    if (wanMode && (!deadline || nextAbrCheck < *deadline)) {
                        deadline = nextAbrCheck;
                    }
                    if (deadline) {
                        ready_.wait_until(lock, *deadline, wake);
                    } else {
                        ready_.wait(lock, wake);
                    }
                    if (stopped_) {
                        break;
                    }
                    requested = settings_;
                    settingsDirty_ = false;
                    activity = std::exchange(activity_, false);
                    raw = std::exchange(latest_, std::nullopt);
                }
                int effectiveFps = requested.fps;
                if (wanMode) {
                    abr.setQualityMode(requested.quality, requested.fps);
                    const int userMax = std::clamp(requested.bitrate, relay ? 3000 : 4000, relay ? 25000 : 30000);
                    abr.setMaxBitrateKbps(relayBitrateLimit(initialTransport, userMax));
                    const auto abrNow = HostIdleScheduler::Clock::now();
                    if (abrNow - throughputStart >= 1s) {
                        actualBps = static_cast<double>(encodedBits) /
                                    std::chrono::duration<double>(abrNow - throughputStart).count();
                        throughputStart = abrNow;
                        encodedBits = 0;
                    }
                    if (mediaChannel && abrNow >= nextAbrCheck) {
                        const auto transport = mediaChannel->metrics();
                        const bool queueDrained = transport.in_flight_packets > 0
                            ? transport.local_unsent_bytes == 0 && transport.local_unsent_packets == 0
                            : transport.queued_bytes <= transport.max_queued_bytes / 8;
                        const bool appLimited = queueDrained && (idle.isIdle() ||
                            (actualBps && *actualBps < abr.targetBitrateKbps() * 450.0));
                        const auto decision = abr.sample(transport, appLimited);
                        nextAbrCheck = abrNow + abr.sampleInterval();
                        if (diagnostics_ && (decision.bitrate_changed || decision.resolution_changed)) {
                            spdlog::info("WAN ABR update bitrate={} kbps (target={} kbps, coarse={}) max={}x{} base_rtt={:.1f} ms",
                                         decision.bitrate_kbps, decision.target_bitrate_kbps, decision.coarse_mode,
                                         decision.recommended_max_width, decision.recommended_max_height, decision.base_rtt_ms);
                        }
                    }
                    requested.bitrate = abr.bitrateKbps();
                    effectiveFps = std::min(requested.fps, abr.recommendedMaxFps());
                    if (requested.quality == VideoQualityMode::Clarity) {
                        if (!current || current->quality != requested.quality || current->fps != requested.fps) {
                            clarityFps = effectiveFps;
                            lastFpsChange = abrNow;
                        } else if (effectiveFps != clarityFps && abrNow - lastFpsChange >= 3s) {
                            clarityFps = effectiveFps;
                            lastFpsChange = abrNow;
                        }
                        effectiveFps = clarityFps;
                    }
                    if (abr.isDownscaled()) {
                        if (requested.maxWidth == 0 || requested.maxWidth > 1920) {
                            requested.maxWidth = 1920;
                        }
                        if (requested.maxHeight == 0 || requested.maxHeight > 1080) {
                            requested.maxHeight = 1080;
                        }
                    }
                }
                if (!current || requested != *current) {
                    const bool captureChanged = !current || current->display != requested.display ||
                        current->fps != requested.fps || current->maxWidth != requested.maxWidth ||
                        current->maxHeight != requested.maxHeight;
                    if (captureChanged) {
                        capture_.stop();
                        {
                            std::lock_guard lock(stateMutex_);
                            latest_.reset();
                        }
                        capture_.start(requested.display, static_cast<unsigned>(requested.fps),
                                       requested.maxWidth, requested.maxHeight, [this](RawVideoFrame frame) {
                            if (diagnostics_) {
                                capturedFrames_.fetch_add(1, std::memory_order_relaxed);
                            }
                            {
                                std::lock_guard lock(stateMutex_);
                                latest_ = std::move(frame);
                            }
                            ready_.notify_one();
                        });
                        raw.reset();
                        retained.reset();
                        pendingFrame = false;
                        nextDynamicFrame = {};
                        current = requested;
                        encoder.reset();
                        idle.reset();
                    } else if (encoder && encoderFps != effectiveFps) {
                        current = requested;
                        encoder.reset();
                        idle.reset();
                    } else if (encoder && current->bitrate != requested.bitrate) {
                        if (encoder->updateBitrate(requested.bitrate)) {
                            current = requested;
                            control_->trySendPacket(makeJsonPacket(MsgType::SelectDisplay, 0,
                                {{"display_id", current->display}, {"bitrate_kbps", current->bitrate},
                                 {"max_fps", current->fps}, {"max_width", current->maxWidth}, {"max_height", current->maxHeight},
                                 {"encoder_backend", encoder->backendName()}}));
                        } else {
                            if (wanMode) {
                                abr.setCoarseMode(true);
                            }
                            current = requested;
                            encoder.reset();
                            idle.reset();
                        }
                    } else {
                        current = requested;
                    }
                }
                if (raw) {
                    retained = std::move(raw);
                    pendingFrame = true;
                }
                if (!retained) {
                    continue;
                }
                auto& frame = *retained;
                const bool native = frame.vaapi_nv12 || frame.macos_pixel_buffer;
                const bool preferSpeed = current->quality == VideoQualityMode::Smooth;
                if (!encoder || hardware != native || width != frame.width || height != frame.height ||
                    format != frame.format || matrix != frame.color_matrix || encoderFps != effectiveFps ||
                    encoderPreferSpeed != preferSpeed) {
                    hardware = native;
                    width = frame.width;
                    height = frame.height;
                    format = frame.format;
                    matrix = frame.color_matrix;
                    encoderFps = effectiveFps;
                    encoderPreferSpeed = preferSpeed;
                    idle.reset();
                    const auto [streamWidth, streamHeight] =
                        computeStreamResolution(width, height, current->maxWidth, current->maxHeight);
                    try {
                        encoder = std::make_unique<Encoder>(EncoderConfig{
                            streamWidth, streamHeight, effectiveFps, current->bitrate, format, matrix, width, height,
                            wanMode, {}, preferSpeed},
                            native ? &frame : nullptr);
                        if (wanMode) {
                            abr.setCoarseMode(!encoder->supportsLiveBitrateUpdate());
                        }
                    } catch (const std::exception& error) {
                        if (!native || !capture_.disableHardwareCapture()) {
                            throw;
                        }
                        spdlog::warn("Falling back to CPU capture after native encoder setup failed: {}", error.what());
                        fallbackFrame();
                        encoder.reset();
                        continue;
                    }
                    needIdr_ = true;
                    control_->trySendPacket(makeJsonPacket(MsgType::SelectDisplay, 0,
                        {{"display_id", current->display}, {"bitrate_kbps", current->bitrate},
                         {"max_fps", current->fps}, {"max_width", current->maxWidth}, {"max_height", current->maxHeight},
                         {"encoder_backend", encoder->backendName()}}));
                }
                const bool force = needIdr_.exchange(false);
                const auto now = HostIdleScheduler::Clock::now();
                const bool waking = activity && idle.isIdle();
                if (activity) idle.noteActivity(now);
                const auto deadline = idle.nextDeadline();
                const bool idleDeadlineDue = deadline && now >= *deadline;
                if (!pendingFrame && !force && !idleDeadlineDue) continue;
                if (effectiveFps < requested.fps && pendingFrame && !force && !waking &&
                    !idleDeadlineDue && !idle.isIdle() && now < nextDynamicFrame) continue;

                const auto action = idle.consider(frame, force, now, pendingFrame);
                pendingFrame = false;
                if (action == IdleFrameAction::Skip) continue;
                nextDynamicFrame = now + std::chrono::microseconds{1'000'000 / effectiveFps};
                const auto capturePts = frame.pts_us;
                if (lastPts && frame.pts_us <= *lastPts) {
                    frame.pts_us = *lastPts + 1;
                }
                lastPts = frame.pts_us;
                const auto encodeStart = diagnostics_ ? HostIdleScheduler::Clock::now() : now;
                std::vector<EncodedVideoPacket> packets;
                try {
                    bool refresh = action == IdleFrameAction::Refresh;
                    if (refresh && wanMode && mediaChannel) {
                        const auto transport = mediaChannel->metrics();
                        refresh = transport.local_unsent_bytes <= 64 * 1024 && transport.loss_rate <= 0.02;
                    }
                    packets = refresh ? encoder->encodeStaticFrame(frame) : encoder->encode(frame, force);
                } catch (const std::exception& error) {
                    if (!native || !capture_.disableHardwareCapture()) {
                        throw;
                    }
                    spdlog::warn("Falling back to CPU capture after native encoding failed: {}", error.what());
                    fallbackFrame();
                    encoder.reset();
                    continue;
                }
                forcedIdrs += force;
                frame.pts_us = capturePts;
                if (diagnostics_) {
                    const auto finish = HostIdleScheduler::Clock::now();
                    encodeTime += finish - encodeStart;
                    ++encodeCount;
                    if (finish - metricsStart >= 1s) {
                        const auto seconds = std::chrono::duration<double>(finish - metricsStart).count();
                        const auto elapsed = std::chrono::duration<double, std::milli>(encodeTime).count();
                        unsigned sent;
                        std::chrono::nanoseconds sendTime;
                        {
                            std::lock_guard lock(stateMutex_);
                            sent = std::exchange(sentFrames_, 0);
                            sendTime = std::exchange(sendWait_, std::chrono::nanoseconds{});
                        }
                        const double sendWaitMs = sent ? std::chrono::duration<double, std::milli>(sendTime).count() / sent : 0;
                        spdlog::info("Video {}x{} {} quality={} effectiveFps={} capture {:.1f} fps encode {:.1f} fps "
                                     "avg encode {:.2f} ms send {:.1f} fps sendWaitMs={:.2f} bitrate {} kbps TLS drops 0 force-IDR {}",
                                     frame.width, frame.height, frame.macos_pixel_buffer ? "CVPixelBuffer/VT" : native ? "DMA-BUF/VAAPI" : (frame.format == PixelFormat::NV12 ? "NV12" : "BGRA"),
                                     preferSpeed ? "smooth" : "clarity", effectiveFps, capturedFrames_.exchange(0) / seconds,
                                     encodeCount / seconds, elapsed / encodeCount, sent / seconds, sendWaitMs, current->bitrate, forcedIdrs);
                        metricsStart = finish;
                        encodeCount = 0;
                        forcedIdrs = 0;
                        encodeTime = {};
                    }
                }
                for (auto& output : packets) {
                    if (wanMode) encodedBits += static_cast<std::uint64_t>(output.data.size()) * 8;
                    std::unique_lock lock(stateMutex_);
                    ready_.wait(lock, [this] { return stopped_ || mediaOutstanding_ < 2; });
                    if (stopped_) {
                        break;
                    }
                    outgoingVideo_.push_back(std::move(output));
                    ++mediaOutstanding_;
                    sendReady_.notify_one();
                }
            }
        } catch (const std::exception& error) {
            spdlog::warn("Host video pipeline stopped: {}", error.what());
            cancel();
        }
        try {
            capture_.stop();
            capture_.setCursorCallback({});
        } catch (const std::exception& error) {
            spdlog::warn("Stopping capture failed: {}", error.what());
        }
    }

    void sendLoop(IChannel& media) {
        std::uint32_t sequence{};
        try {
            while (true) {
                EncodedVideoPacket output;
                {
                    std::unique_lock lock(stateMutex_);
                    sendReady_.wait(lock, [this] { return stopped_ || !outgoingVideo_.empty(); });
                    if (stopped_) {
                        return;
                    }
                    output = std::move(outgoingVideo_.front());
                    outgoingVideo_.pop_front();
                }
                // Keep the reservation until the transport accepts the frame.
                const auto packet = makePacket(MsgType::VideoFrame, sequence++, encodeVideoFrame(output));
                const auto start = diagnostics_ ? HostIdleScheduler::Clock::now() : HostIdleScheduler::Clock::time_point{};
                media.sendPacket(packet);
                const auto elapsed = diagnostics_ ? HostIdleScheduler::Clock::now() - start : HostIdleScheduler::Clock::duration{};
                {
                    std::lock_guard lock(stateMutex_);
                    if (diagnostics_) {
                        ++sentFrames_;
                        sendWait_ += elapsed;
                    }
                    --mediaOutstanding_;
                }
                ready_.notify_one();
            }
        } catch (const std::exception& error) {
            if (!stopped_) {
                spdlog::warn("Host media transmission stopped: {}", error.what());
                cancel();
            }
        }
    }

    std::shared_ptr<IChannel> control_;
    IScreenCapturer& capture_;
    IInputInjector& input_;
    const std::vector<DisplayInfo> displays_;
    IDragDropBackend* const dragBackend_;
    const std::function<void(bool)> onInputPaused_;
    IPrivacyCurtain* const curtain_;
    HostPrivacyPolicy& privacyPolicy_;
    const bool trustedBeforeSession_;
    asio::thread_pool& privacyTasks_;
    std::atomic_uint pendingPrivacy_{};
    std::mutex privacyMutex_;
    unsigned privacyGeneration_{};
    PrivacyModeState activePrivacy_;
    const std::shared_ptr<OfficeChannels> office_;
    const HostIdleConfig idleConfig_;
    const std::chrono::steady_clock::time_point attachedDeadline_;
    mutable std::mutex stateMutex_;
    std::condition_variable ready_;
    std::condition_variable sendReady_;
    std::deque<EncodedVideoPacket> outgoingVideo_;
    unsigned mediaOutstanding_{};
    std::mutex cursorMutex_;
    std::optional<std::pair<std::uint64_t, bool>> sentCursor_;
    std::optional<CursorShape> pendingCursor_;
    StreamSettings settings_;
    bool settingsDirty_{true};
    std::optional<RawVideoFrame> latest_;
    bool activity_{};
    std::shared_ptr<IChannel> media_;
    std::atomic<bool> stopped_{};
    std::atomic<bool> needIdr_{};
    const bool diagnostics_ = std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS") != nullptr;
    std::atomic<unsigned> capturedFrames_{};
    unsigned sentFrames_{};
    std::chrono::nanoseconds sendWait_{};
    std::mutex deliveryMutex_;
    std::mutex inputDispatchMutex_;
    std::atomic<bool> inputPaused_{};
    std::atomic<std::uint64_t> inputEpoch_{};
    std::mutex inputMutex_;
    std::condition_variable inputReady_;
    std::deque<InputEvent> inputQueue_;
    std::map<std::uint16_t, KeyEvent> keys_;
    std::map<MouseButton, MouseEvent> buttons_;
    bool reverseProbed_{};
    std::jthread encoderThread_;
    std::jthread senderThread_;
    std::jthread inputThread_;
    std::stop_source deliveryStop_;
    std::jthread deliveryThread_;
    std::jthread deliveryWatchdog_;
};

} // namespace

struct SessionHost::Impl {
    Impl(IScreenCapturer& screen, IInputInjector& injector, const TlsContext& tls, TrustStore& peers,
         HostIdleConfig idle, PinRateLimiter::Now pinClock)
        : capture(screen), input(injector), identity(tls), trust(peers), idleConfig(idle),
          pinLimiter(std::move(pinClock)) {}

    std::shared_ptr<OfficeChannels> office() {
        std::lock_guard lock(stateMutex);
        return activeOffice.lock();
    }

    void notifyBulkReady() {
        std::lock_guard lock(stateMutex);
        if (onBulkReady) asio::post(notifications, onBulkReady);
    }

    void notifySession(bool activeNow) {
        std::lock_guard lock(stateMutex);
        if (onSessionState) {
            asio::post(notifications, [cb = onSessionState, activeNow] {
                try { cb(activeNow); }
                catch (...) { spdlog::warn("Host session state callback failed"); }
            });
        }
    }

    using Clock = std::chrono::steady_clock;

    struct PreAuthSlot {
        std::atomic<bool> busy{};
        std::jthread worker;
    };

    void startAccepting() {
        std::lock_guard lock(admissionMutex);
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
        accepting = true;
    }

    bool submit(PreboundChannels channels, TlsServer::PendingHandshake handshake = {}) {
        std::lock_guard lock(admissionMutex);
        const auto available = std::ranges::find_if(slots, [](const auto& slot) { return !slot.busy.load(); });
        if (!accepting || available == slots.end()) {
            channels.cancel();
            return false;
        }
        auto& slot = *available;
        if (slot.worker.joinable()) {
            slot.worker.join();
        }
        slot.busy = true;
        try {
            slot.worker = std::jthread([this, &slot, channels, handshake = std::move(handshake)]
                                       (std::stop_token stop) mutable {
                try {
                    if (handshake) {
                        channels.control = handshake({});
                    }
                    if (channels.control) {
                        const std::stop_callback cancel(stop, [&] { channels.cancel(); });
                        if (!stop.stop_requested()) {
                            route(channels);
                        }
                    }
                } catch (...) {
                    channels.cancel();
                }
                channels = {};
                slot.busy = false;
            });
        } catch (...) {
            slot.busy = false;
            channels.cancel();
            throw;
        }
        return true;
    }

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            try {
                auto handshake = server->acceptTcp();
                if (!handshake) {
                    break;
                }
                submit({}, std::move(handshake));
            } catch (const std::exception& error) {
                if (!stop.stop_requested()) {
                    spdlog::debug("Host connection closed: {}", error.what());
                }
            }
        }
    }

    void closeAdmission() {
        {
            std::lock_guard lock(admissionMutex);
            accepting = false;
            for (auto& slot : slots) {
                slot.worker.request_stop();
            }
        }
        for (auto& slot : slots) {
            if (slot.worker.joinable()) {
                slot.worker.join();
            }
        }
        sshTunnels.stop();
        std::shared_ptr<HostSession> stopping;
        {
            std::lock_guard lock(activeMutex);
            stopping = std::move(active);
        }
        if (stopping) stopping->stop();
    }

    void reapStaleSession() {
        if (active && active->stale()) {
            active->stop();
            active.reset();
        }
    }

    void route(const PreboundChannels& channels) {
        const auto& connection = channels.control;
        const auto hello = expect(*connection, MsgType::ChannelHello, 2s);
        const auto channel = hello.at("channel").get<std::string>();
        if (channel == "ssh_tunnel") {
            authenticateSsh(connection, hello);
            return;
        }
        if (channel == "control") {
            if (sshOnlyMode) {
                connection->sendPacket(makeJsonPacket(MsgType::AuthResult, 0,
                    {{"ok", false}, {"reason", "Host is running in SSH-only mode"}}));
                connection->close();
                return;
            }
            authenticate(channels, hello);
            return;
        }
        std::lock_guard lock(activeMutex);
        reapStaleSession();
        if (!channels.media && !channels.bulk && connection->transportKind() == TransportKind::LanTls &&
            active && active->kind == connection->transportKind() && constantTimeEquals(active->token, hello.value("session_id", ""))) {
            const bool attached = channel == "media" ? active->attach(connection)
                : channel == "bulk" && active->attachBulk(connection);
            if (attached) {
                if (channel == "bulk") notifyBulkReady();
                return;
            }
        }
        channels.cancel();
    }

    void authenticateSsh(const std::shared_ptr<IChannel>& connection, const Json& hello) {
        const auto reject = [&](std::string_view reason) {
            connection->sendPacket(makeJsonPacket(MsgType::AuthResult, 0, {{"ok", false}, {"reason", reason}}));
            connection->close();
        };
        const auto& remote = connection->getPeerFingerprintSha256();
        const auto wanDisabled = [&] {
            return connection->transportKind() != TransportKind::LanTls && wanPolicy == WanAccessPolicy::Disabled;
        };
        if (!sshTunnels.config().enabled) return reject("SSH tunneling is disabled");
        if (wanDisabled()) return reject("WAN access is disabled");
        if (!trust.contains(remote)) return reject("SSH tunneling requires a trusted device");
        auto name = hello.value("device_name", "LanRemote SSH");
        if (name.size() > 255 || hello.value("protocol_version", 0) != 1) {
            return reject("Invalid SSH tunnel hello");
        }
        connection->sendPacket(makeJsonPacket(MsgType::AuthChallenge, 0,
            {{"nonce_hex", generateRandomHex(32)}, {"salt_hex", generateRandomHex(16)}}));
        const auto response = expect(*connection, MsgType::AuthResponse, 3s);
        if (!constantTimeEquals(remote, response.value("client_fingerprint", "")) ||
            !response.value("trusted_reconnect", false) || response.contains("hmac_hex") ||
            !trust.contains(remote)) {
            return reject("SSH tunneling requires a trusted device");
        }
        if (wanDisabled()) return reject("WAN access is disabled");
        // Refresh under the trust file's exclusive lock, without recreating a
        // trust entry removed while the loopback connection was in progress.
        const auto reason = sshTunnels.admit(connection, name, hello.value("ssh_delivery_ack", false), [&] {
            return !wanDisabled() && trust.refreshTrusted(remote, name);
        });
        if (!reason.empty()) reject(reason);
    }

    void authenticate(const PreboundChannels& channels, const Json& hello) {
        const auto& connection = channels.control;
        const auto reject = [&](std::string_view reason) {
            connection->sendPacket(makeJsonPacket(MsgType::AuthResult, 0,
                {{"ok", false}, {"session_id", ""}, {"reason", reason}, {"displays", Json::array()}}));
            connection->close();
            channels.cancel();
        };
        const auto& remote = connection->getPeerFingerprintSha256();
        const auto kind = connection->transportKind();
        const auto ip = connection->remoteEndpoint();
        const bool wan = kind != TransportKind::LanTls;
        const auto policy = wanPolicy.load();
        if (wan && policy == WanAccessPolicy::Disabled) {
            reject("WAN access is disabled");
            return;
        }
        if (wan && policy == WanAccessPolicy::TrustedOnly && !trust.contains(remote)) {
            reject("WAN access requires a trusted device");
            return;
        }
        const bool pendingTrust = wan && hello.value("pending_trust", false);
        auto name = hello.value("device_name", "LanRemote Viewer");
        if (name.size() > 255) {
            reject("Invalid device name");
            return;
        }
        const auto deadline = Clock::now() + (pendingTrust ? 60s : 3s);
        const auto receive = [&] {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining <= 0ms) {
                throw std::runtime_error("Authentication timed out");
            }
            auto packet = connection->recvPacket(remaining);
            if (!packet || Clock::now() >= deadline) {
                throw std::runtime_error("Authentication timed out");
            }
            return std::move(*packet);
        };
        const auto nonce = generateRandomHex(32);
        connection->sendPacket(makeJsonPacket(MsgType::AuthChallenge, 0,
            {{"nonce_hex", nonce}, {"salt_hex", generateRandomHex(16)}}));
        auto packet = receive();
        if (pendingTrust && packet.header.type == MsgType::ChannelHello) {
            const auto confirmation = decodeJson(packet);
            if (confirmation.value("channel", "") != "control" || confirmation.value("pending_trust", false)) {
                throw std::runtime_error("Invalid pending-trust confirmation");
            }
            name = confirmation.value("device_name", name);
            packet = receive();
        }
        if (packet.header.type != MsgType::AuthResponse) {
            throw std::runtime_error("Unexpected authentication message");
        }
        if (name.size() > 255) {
            reject("Invalid device name");
            return;
        }
        const auto response = decodeJson(packet);
        if (!constantTimeEquals(remote, response.value("client_fingerprint", ""))) {
            reject("Client certificate fingerprint mismatch");
            return;
        }
        const bool reconnect = response.value("trusted_reconnect", false);
        if (const auto reason = authenticatePeer(wan, reconnect, remote, ip, nonce, response); !reason.empty()) {
            reject(reason);
            return;
        }

        std::unique_lock activeLock(activeMutex);
        reapStaleSession();
        if (active && wan && reconnect && constantTimeEquals(active->fingerprint, remote)) {
            // Same trusted peer reconnecting after a silent WAN drop: stop the
            // stale session without ending the desktop capture/Wayland Portal lease.
            active->stop();
            active.reset();
        }
        if (active) {
            activeLock.unlock();
            reject("Host already has an active session");
            return;
        }

        std::vector<DisplayInfo> displays;
        try {
            displays = capture.displays();
        } catch (const std::exception& error) {
            spdlog::warn("Cannot enumerate displays: {}", error.what());
        }
        if (displays.empty()) {
            activeLock.unlock();
            reject("No capturable displays. Check the Host screen recording permission.");
            return;
        }
        auto listing = Json::array();
        for (const auto& display : displays) {
            listing.push_back(displayJson(display));
        }
        const bool trustedBeforeSession = trust.contains(remote);
        if (reconnect || response.value("remember_peer", false)) {
            trust.remember(remote, name);
        }
        OfficeOptions options;
        IDragDropBackend* backend{};
        std::function<void(bool)> pause;
        {
            std::lock_guard lock(stateMutex);
            options = officeOptions;
            backend = dragBackend;
            pause = onInputPaused;
        }
        options.expect_bulk = !wan || static_cast<bool>(channels.bulk);
        options.local_capabilities = localOfficeCapabilities(options.clipboard, !wan || channels.bulk, backend);
        options.peer_capabilities = readOfficeCapabilities(hello);
        const auto localCaps = options.local_capabilities;
        auto accepted = std::make_shared<HostSession>(capture, input, connection, std::move(displays),
                                                       std::move(options), idleConfig, backend, std::move(pause),
                                                       privacyCurtain, privacyPolicy, trustedBeforeSession, privacyTasks);
        char hostNameBuf[128]{};
        if (::gethostname(hostNameBuf, sizeof(hostNameBuf) - 1) != 0) {
            hostNameBuf[0] = '\0';
        }
        Json result{{"ok", true}, {"session_id", accepted->token}, {"reason", ""}, {"displays", std::move(listing)},
             {"host_os", osName(nativeOs)}, {"host_name", std::string(hostNameBuf)}, {"input_backend", input.backendName()},
             {"bulk", !wan || static_cast<bool>(channels.bulk)},
             {"cursor_offload", capture.supportsCursorOffload()}, {"cursor_embedded", capture.embedsCursor()},
             {"app_version", LANREMOTE_VERSION}, {"transport_mode", transportName(kind)}};
        writeOfficeCapabilities(result, localCaps);
        auto privacy = privacyCurtain ? privacyCurtain->capabilities() : PrivacyCapabilities{};
        privacy.allowed = privacy.supported && trustedBeforeSession && privacyPolicy.allowed;
        if (privacy.supported && !privacy.allowed) {
            privacy.detail = trustedBeforeSession ? "host_disabled" : "trust_required";
        }
        writePrivacyCapabilities(result, privacy);
        connection->sendPacket(makeJsonPacket(MsgType::AuthResult, 0, result));
        {
            std::lock_guard lock(stateMutex);
            activeOffice = accepted->office();
        }
        accepted->onEnded = [this] { notifySession(false); };
        notifySession(true);
        try {
            accepted->startControl();
            if ((channels.media && !accepted->attach(channels.media)) ||
                (channels.bulk && !accepted->attachBulk(channels.bulk))) {
                throw std::runtime_error("Could not attach prebound streams");
            }
        } catch (...) {
            {
                std::lock_guard lock(stateMutex);
                activeOffice.reset();
            }
            accepted->stop();
            throw;
        }
        active = std::move(accepted);
        if (channels.bulk) notifyBulkReady();
    }

    std::string_view authenticatePeer(bool wan, bool reconnect, std::string_view remote, std::string_view ip,
                                      std::string_view nonce, const Json& response) {
        const auto policy = wanPolicy.load();
        if (wan && policy == WanAccessPolicy::Disabled) {
            return "WAN access is disabled";
        }
        const bool requiresTrust = wan && policy == WanAccessPolicy::TrustedOnly;
        if (requiresTrust && !reconnect) {
            return "WAN access requires a trusted device";
        }
        if (reconnect) {
            if (!trust.contains(remote)) {
                return requiresTrust ? "WAN access requires a trusted device" : "Trusted reconnect denied";
            }
            std::lock_guard lock(stateMutex);
            pinLimiter.recordSuccess(remote);
            return {};
        }

        if (wan && ip.empty()) {
            return "WAN PIN authentication requires a source IP";
        }
        std::unique_lock lock(stateMutex);
        if (!pinLimiter.allows(remote, ip)) {
            return "PIN temporarily locked. Try again later";
        }
        const auto expected = computeAuthHmac(pin, nonce, identity.getCertFingerprintSha256(), remote);
        if (constantTimeEquals(expected, response.value("hmac_hex", ""))) {
            pinLimiter.recordSuccess(remote);
            return {};
        }
        if (pinLimiter.recordFailure(remote, ip).rotate_pin) {
            auto replacement = generatePin6();
            while (replacement == pin) {
                replacement = generatePin6();
            }
            pin = replacement;
            auto callback = onPinRotated;
            lock.unlock();
            if (callback) {
                try {
                    callback(std::move(replacement));
                } catch (...) {
                    spdlog::warn("Host PIN rotation callback failed");
                }
            }
        }
        return "Incorrect PIN";
    }

    IScreenCapturer& capture;
    IInputInjector& input;
    const TlsContext& identity;
    TrustStore& trust;
    const HostIdleConfig idleConfig;
    OfficeOptions officeOptions;
    IDragDropBackend* dragBackend{};
    std::function<void(bool)> onInputPaused;
    bool waylandPasteFallback{true};
    bool waylandReverseCapture{true};
    std::weak_ptr<OfficeChannels> activeOffice;
    mutable std::mutex lifecycle;
    std::mutex stateMutex;
    std::string pin;
    std::unique_ptr<TlsServer> server;
    std::mutex admissionMutex;
    std::array<PreAuthSlot, 4> slots;
    bool accepting{};
    std::mutex activeMutex;
    IPrivacyCurtain* privacyCurtain{};
    HostPrivacyPolicy privacyPolicy;
    PinRateLimiter pinLimiter;
    SshTunnelManager sshTunnels;
    std::atomic<bool> sshOnlyMode{};
    std::atomic<WanAccessPolicy> wanPolicy{WanAccessPolicy::TrustedOnly};
    std::function<void(std::string)> onPinRotated;
    std::shared_ptr<HostSession> active;
    std::jthread worker;
    std::function<void(bool)> onSessionState;
    std::function<void()> onBulkReady;
    asio::thread_pool notifications{1};
    asio::thread_pool privacyTasks{1};
};

SessionHost::SessionHost(IScreenCapturer& capture, IInputInjector& input, const TlsContext& identity,
                         TrustStore& trust, HostIdleConfig idle, PinRateLimiter::Now pinClock)
    : impl_(std::make_unique<Impl>(capture, input, identity, trust, idle, std::move(pinClock))) {}
SessionHost::~SessionHost() {
    stop();
    impl_->privacyTasks.join();
    impl_->notifications.join();
}

void SessionHost::start(std::string pin, std::string_view address, std::uint16_t port) {
    std::lock_guard lock(impl_->lifecycle);
    if (impl_->worker.joinable()) {
        throw std::logic_error("Host is already listening");
    }
    if (!impl_->sshOnlyMode || !pin.empty()) setPin(std::move(pin));
    impl_->server = std::make_unique<TlsServer>(impl_->identity, address, port);
    try {
        impl_->sshTunnels.start();
        impl_->startAccepting();
    } catch (...) {
        impl_->sshTunnels.stop();
        impl_->server.reset();
        throw;
    }
}

void SessionHost::stop() {
    std::lock_guard lock(impl_->lifecycle);
    if (!impl_->worker.joinable()) {
        if (impl_->privacyCurtain) impl_->privacyCurtain->disable();
        return;
    }
    impl_->worker.request_stop();
    impl_->server->stop();
    impl_->worker.join();
    impl_->closeAdmission();
    if (impl_->privacyCurtain) impl_->privacyCurtain->disable();
    impl_->server.reset();
    impl_->capture.endSession();
}

std::uint16_t SessionHost::port() const {
    std::lock_guard lock(impl_->lifecycle);
    return impl_->server ? impl_->server->port() : 0;
}

void SessionHost::setPin(std::string pin) {
    if (!isPin(pin)) {
        throw std::invalid_argument("Host PIN must be six digits");
    }
    std::lock_guard lock(impl_->stateMutex);
    impl_->pin = std::move(pin);
}

std::string SessionHost::currentPin() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->pin;
}

void SessionHost::setPrivacyCurtain(IPrivacyCurtain* curtain) {
    std::lock_guard lock(impl_->lifecycle);
    if (impl_->worker.joinable()) throw std::logic_error("Set privacy curtain before starting Host");
    impl_->privacyCurtain = curtain;
}

void SessionHost::setPrivacyModeAllowed(bool allowed) {
    impl_->privacyPolicy.allowed = allowed;
    if (!allowed) {
        std::shared_ptr<HostSession> session;
        {
            std::lock_guard lock(impl_->activeMutex);
            session = impl_->active;
        }
        if (session) session->revokePrivacy();
    }
}

bool SessionHost::isPrivacyModeActive() const {
    std::lock_guard lock(impl_->lifecycle);
    return impl_->privacyCurtain && impl_->privacyCurtain->isActive();
}

void SessionHost::setWanAccessPolicy(WanAccessPolicy policy) {
    impl_->wanPolicy = policy;
}

void SessionHost::setSshTunnelConfig(SshTunnelConfig config) { impl_->sshTunnels.setConfig(config); }
void SessionHost::setSshOnlyMode(bool enabled) {
    std::lock_guard lock(impl_->lifecycle);
    if (impl_->worker.joinable()) throw std::logic_error("SSH-only mode must be set before starting Host");
    impl_->sshOnlyMode = enabled;
}
std::size_t SessionHost::activeSshTunnelCount() const { return impl_->sshTunnels.activeCount(); }

void SessionHost::setSessionStateCallback(std::function<void(bool)> callback, std::function<void()> bulkReady) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->onSessionState = std::move(callback);
    impl_->onBulkReady = std::move(bulkReady);
}

void SessionHost::setPinRotatedCallback(std::function<void(std::string)> callback) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->onPinRotated = std::move(callback);
}

bool SessionHost::acceptPreboundSession(PreboundChannels channels) {
    if (!validPreboundChannels(channels)) {
        channels.cancel();
        return false;
    }
    return impl_->submit(std::move(channels));
}

void SessionHost::setClipboard(IClipboard* clipboard) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->officeOptions.clipboard = clipboard;
    if (impl_->dragBackend) impl_->dragBackend->setWaylandPasteFallback(clipboard, impl_->waylandPasteFallback);
}

void SessionHost::setDragDropBackend(IDragDropBackend* backend, std::function<void(bool)> onInputPaused) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->dragBackend = backend;
    impl_->onInputPaused = std::move(onInputPaused);
    if (backend) {
        backend->setWaylandPasteFallback(impl_->officeOptions.clipboard, impl_->waylandPasteFallback);
        backend->setWaylandReverseCapture(impl_->waylandReverseCapture);
    }
}

void SessionHost::setWaylandPasteFallback(bool enabled) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->waylandPasteFallback = enabled;
    if (impl_->dragBackend) impl_->dragBackend->setWaylandPasteFallback(impl_->officeOptions.clipboard, enabled);
}

void SessionHost::setWaylandReverseCapture(bool enabled) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->waylandReverseCapture = enabled;
    if (impl_->dragBackend) impl_->dragBackend->setWaylandReverseCapture(enabled);
}

bool SessionHost::hasActiveSession() const {
    const auto office = impl_->office();
    return office && office->hasBulk();
}

void SessionHost::setOpenDropDirectory(std::function<void(std::filesystem::path)> open) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->officeOptions.drag_callbacks.open_directory = std::move(open);
}

void SessionHost::setDownloadDirectory(std::filesystem::path directory) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->officeOptions.download_directory = std::move(directory);
}

void SessionHost::setFileTransferProgress(std::function<void(FileTransferProgress)> callback) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->officeOptions.on_transfer = std::move(callback);
}

void SessionHost::clipboardChanged() {
    if (const auto office = impl_->office()) {
        office->publishClipboard();
    }
}

std::string SessionHost::sendFile(const std::filesystem::path& path, std::string filename) {
    if (const auto office = impl_->office()) {
        return office->sendFile(path, std::move(filename));
    }
    throw std::runtime_error("No active Viewer session");
}

void SessionHost::cancelFile(std::string_view id) {
    if (const auto office = impl_->office()) {
        office->cancelFile(id);
    }
}

} // namespace lanremote
