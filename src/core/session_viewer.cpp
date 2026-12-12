#include "core/session_viewer.hpp"

#include "codec/decoder.hpp"
#include "core/session_protocol.hpp"
#include "core/frame_pacing.hpp"
#include "core/office_channels.hpp"
#include "net/trust_store.hpp"
#include "net/transport.hpp"

#include <algorithm>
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
#include <memory>
#include <mutex>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <spdlog/spdlog.h>

namespace lanremote {
namespace {

using namespace session;
using Clock = std::chrono::steady_clock;
using Connection = std::shared_ptr<IChannel>;

class ViewerConnection : public std::enable_shared_from_this<ViewerConnection> {
public:
    ViewerConnection(const TlsContext& identity, TrustStore& trust, const ViewerCallbacks& callbacks,
                     OfficeOptions options)
        : identity_(identity), trust_(trust), callbacks_(callbacks), officeOptions_(std::move(options)) {}

    OsType remoteOs() const noexcept { return remoteOs_.load(); }

    std::string peerFingerprint() const {
        std::lock_guard lock(mutex_);
        return lastServerFp_;
    }

    std::string remoteHostName() const {
        std::lock_guard lock(mutex_);
        return remoteHostName_;
    }

    TransportKind transportKind() const noexcept {
        std::lock_guard lock(mutex_);
        return transport_kind_;
    }

    std::shared_ptr<OfficeChannels> office() {
        std::lock_guard lock(mutex_);
        return office_;
    }

    void setClipboardEnabled(bool enabled) {
        std::lock_guard lock(mutex_);
        officeOptions_.clipboard_enabled = enabled;
        if (office_) {
            office_->setClipboardEnabled(enabled);
        }
    }

    void rememberDisplaySelection(std::uint32_t id, int bitrate_kbps, int max_fps, int max_width, int max_height,
                                  std::string_view quality_mode) {
        std::lock_guard lock(mutex_);
        lastDisplaySelection_ = DisplaySelection{id, bitrate_kbps, max_fps, max_width, max_height, std::string(quality_mode)};
    }

    PrivacyCapabilities peerPrivacyCapabilities() const {
        std::lock_guard lock(mutex_);
        return privacyCaps_;
    }

    PrivacyModeState privacyState() const {
        std::lock_guard lock(mutex_);
        return privacyState_;
    }

    bool setPrivacyMode(const PrivacyModeRequest& req) {
        std::lock_guard lock(mutex_);
        if (!connected_ || finished_ || !control_) return false;
        if (!control_->trySendPacket(makeJsonPacket(MsgType::PrivacyModeRequest, 0, encodePrivacyRequest(req)))) {
            return false;
        }
        if (req.enabled) {
            requestedPrivacy_ = req;
        } else {
            requestedPrivacy_.reset();
            restorePrivacyOnReconnect_.reset();
        }
        return true;
    }

    void run(const ViewerOptions& options, PreboundChannels bound, std::stop_token stop) {
        const auto cleanupChannels = [&] {
            const auto [control, media] = connections();
            if (const auto channels = office()) {
                channels->close();
            }
            if (media) {
                media->close();
            }
            if (control) {
                control->close();
            }
            std::lock_guard lock(mutex_);
            office_.reset();
            media_.reset();
            control_.reset();
            connected_ = false;
            privacyState_ = {};
            privacyCaps_ = {};
            requestedPrivacy_.reset();
        };

        auto activeBound = std::move(bound);
        bool firstPass = true;
        while (!stop.stop_requested()) {
            try {
                if (firstPass) {
                    firstPass = false;
                    connect(options, activeBound, stop, false);
                    activeBound = {};
                }
                decodeLoop(stop);
            } catch (const std::exception& error) {
                if (!stop.stop_requested()) {
                    setFinished(error.what());
                }
            } catch (...) {
                setFinished("Viewer failed");
            }
            cleanupChannels();
            activeBound.cancel();
            activeBound = {};

            const bool canReconnect = !stop.stop_requested() && connectedOnce_ &&
                transport_kind_ != TransportKind::LanTls && !lastServerFp_.empty() &&
                trust_.contains(lastServerFp_) && static_cast<bool>(options.reconnect_connector) &&
                options.reconnect_window.count() > 0;
            if (!canReconnect) {
                break;
            }

            const auto deadline = Clock::now() + options.reconnect_window;
            int attempt = 0;
            bool recovered = false;
            while (!stop.stop_requested() && Clock::now() < deadline) {
                std::chrono::milliseconds delay{1000};
                if (!options.reconnect_backoffs.empty()) {
                    const auto idx = std::min<std::size_t>(static_cast<std::size_t>(attempt),
                                                           options.reconnect_backoffs.size() - 1);
                    delay = options.reconnect_backoffs[idx];
                }
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
                if (remaining <= 0ms) {
                    break;
                }
                const auto sleepFor = std::min(delay, remaining);
                {
                    std::unique_lock lock(mutex_);
                    if (ready_.wait_for(lock, stop, sleepFor, [&] { return stop.stop_requested(); })) {
                        break;
                    }
                }
                if (stop.stop_requested() || Clock::now() >= deadline) {
                    break;
                }
                ++attempt;
                if (callbacks_.onReconnecting) {
                    try {
                        callbacks_.onReconnecting(attempt, "网络波动，正在重连…");
                    } catch (const std::exception& error) {
                        spdlog::warn("Viewer reconnect status callback failed: {}", error.what());
                    }
                }
                try {
                    auto nextChannels = options.reconnect_connector(stop);
                    if (stop.stop_requested()) {
                        nextChannels.cancel();
                        break;
                    }
                    if (!validPreboundChannels(nextChannels)) {
                        nextChannels.cancel();
                        continue;
                    }
                    {
                        std::lock_guard lock(mutex_);
                        finished_ = false;
                        connected_ = false;
                        awaitingKey_ = true;
                        nextVideoSequence_.reset();
                        mediaQueue_.clear();
                        reason_.clear();
                    }
                    ViewerOptions retryOptions = options;
                    retryOptions.pin.clear();
                    retryOptions.expected_fingerprint = lastServerFp_;
                    if (retryOptions.host.empty() && nextChannels.control) {
                        retryOptions.host = nextChannels.control->remoteEndpoint();
                    }
                    connect(retryOptions, nextChannels, stop, true);
                    recovered = true;
                    break;
                } catch (const std::exception& error) {
                    if (!stop.stop_requested()) {
                        std::lock_guard lock(mutex_);
                        reason_ = error.what();
                    }
                    cleanupChannels();
                } catch (...) {
                    cleanupChannels();
                }
            }
            if (!recovered) {
                break;
            }
        }
        setFinished("Disconnected");
        cleanupChannels();
        activeBound.cancel();
        if (callbacks_.onDisconnected) {
            try {
                callbacks_.onDisconnected(reason_);
            } catch (const std::exception& error) {
                spdlog::warn("Viewer disconnect callback failed: {}", error.what());
            } catch (...) {
                spdlog::warn("Viewer disconnect callback failed");
            }
        }
    }

    void setFinished(std::string reason) {
        Connection control;
        Connection media;
        {
            std::lock_guard lock(mutex_);
            if (finished_) {
                return;
            }
            finished_ = true;
            reason_ = std::move(reason);
            if (!connected_) {
                control = control_;
                media = media_;
            }
        }
        if (media) {
            media->cancel();
        }
        if (control) {
            control->cancel();
        }
        ready_.notify_all();
    }

    bool send(Packet packet, bool required = false) {
        Connection control;
        {
            std::lock_guard lock(mutex_);
            if (finished_ || !connected_) {
                return false;
            }
            control = control_;
        }
        const bool queued = control && control->trySendPacket(std::move(packet));
        if (!queued && required) {
            setFinished("Control send queue is unavailable");
        }
        return queued;
    }

private:
    std::pair<Connection, Connection> connections() {
        std::lock_guard lock(mutex_);
        return {control_, media_};
    }

    void keep(Connection connection, bool control) {
        {
            std::lock_guard lock(mutex_);
            if (!finished_) {
                (control ? control_ : media_) = std::move(connection);
                return;
            }
        }
        connection->cancel();
        throw std::runtime_error("Connection cancelled");
    }

    void connect(const ViewerOptions& options, const PreboundChannels& bound, std::stop_token stop, bool reconnecting) {
        const auto connectTls = [&](std::string_view fingerprint) -> Connection {
            TlsClient client(identity_);
            return client.connect(options.host, options.port, fingerprint, stop);
        };
        auto control = bound.control ? bound.control : connectTls(options.expected_fingerprint);
        keep(control, true);

        const auto serverFp = control->getPeerFingerprintSha256();
        if (bound.control && !options.expected_fingerprint.empty() &&
            !constantTimeEquals(serverFp, normalizeFingerprint(options.expected_fingerprint))) {
            throw std::runtime_error("Peer fingerprint mismatch");
        }
        const auto kind = control->transportKind();
        const bool wan = kind != TransportKind::LanTls;
        const auto viewerFp = identity_.getCertFingerprintSha256();
        const auto peerName = options.peer_name.empty() ? options.host : options.peer_name;
        const bool known = trust_.contains(serverFp);
        if (options.pin.empty() && !known) {
            throw std::runtime_error("A PIN is required for an unknown certificate");
        }
        Json hello{{"channel", "control"}, {"session_id", ""}, {"device_name", options.device_name},
                   {"os", osName(options.os)}};
        const auto localCaps = localOfficeCapabilities(officeOptions_.clipboard, !wan || bound.bulk, nullptr, true);
        writeOfficeCapabilities(hello, localCaps);
        std::optional<Json> challenge;
        const auto readChallenge = [&] {
            const auto first = control->recvPacket(handshakeTimeout);
            if (!first) {
                throw std::runtime_error("Host did not respond to authentication");
            }
            if (first->header.type == MsgType::AuthResult) {
                throw std::runtime_error(decodeJson(*first).value("reason", "Authentication was denied"));
            }
            if (first->header.type != MsgType::AuthChallenge) {
                throw std::runtime_error("Unexpected session message");
            }
            return decodeJson(*first);
        };
        if (!known && options.expected_fingerprint.empty()) {
            // An arbitrated LAN Control socket still has the Host's short
            // ChannelHello deadline. Reconnect only the winning LAN path.
            const bool reconnectLan = !wan && !bound.media && !bound.bulk;
            if (wan) {
                auto pending = hello;
                pending["pending_trust"] = true;
                control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, pending));
                challenge = readChallenge();
            } else if (reconnectLan) {
                // Reconnect after a human decision so LAN Host timeout behavior stays unchanged.
                control->cancel();
            }
            if (!callbacks_.onVerifyPeerFingerprint || !callbacks_.onVerifyPeerFingerprint(serverFp, peerName)) {
                throw std::runtime_error("Certificate fingerprint was declined");
            }
            if (stop.stop_requested()) {
                return;
            }
            if (reconnectLan) {
                control = connectTls(serverFp);
                keep(control, true);
            }
        }
        if (stop.stop_requested()) {
            return;
        }

        const bool reconnect = options.pin.empty();
        const bool remember = known || (callbacks_.onRememberPeer ? callbacks_.onRememberPeer() : options.remember_peer);
        control->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0, hello));
        if (!challenge) {
            challenge = readChallenge();
        }
        const auto nonce = challenge->at("nonce_hex").get<std::string>();
        static_cast<void>(challenge->at("salt_hex").get<std::string>());
        const auto hmac = reconnect ? std::string{} : computeAuthHmac(options.pin, nonce, serverFp, viewerFp);
        control->sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
            {{"hmac_hex", hmac}, {"client_fingerprint", viewerFp}, {"trusted_reconnect", reconnect},
             {"remember_peer", remember}}));
        const auto auth = expect(*control, MsgType::AuthResult);
        if (!auth.at("ok").get<bool>()) {
            throw std::runtime_error(auth.value("reason", "Authentication was denied"));
        }
        const bool cursorOffload = auth.value("cursor_offload", false);
        if (callbacks_.onCursorOffload) {
            callbacks_.onCursorOffload(cursorOffload, auth.value("cursor_embedded", !cursorOffload));
        }
        const auto sessionId = auth.at("session_id").get<std::string>();
        remoteOs_ = parseOs(auth.value("host_os", "unknown"));
        input_backend_ = auth.value("input_backend", "");
        {
            std::lock_guard lock(mutex_);
            transport_kind_ = kind;
            privacyCaps_ = readPrivacyCapabilities(auth);
            if (!auth.contains("privacy_mode")) privacyCaps_.detail = "legacy_peer";
            remoteHostName_ = auth.value("host_name", "");
        }
        remote_app_version_ = auth.value("app_version", "");
        std::vector<DisplayInfo> displays;
        for (const auto& display : auth.at("displays")) {
            displays.push_back(readDisplay(display));
        }
        if (sessionId.empty() || displays.empty()) {
            throw std::runtime_error("Host returned incomplete session information");
        }

        const auto media = bound.media ? bound.media : connectTls(serverFp);
        keep(media, false);
        if (!bound.media) {
            media->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
                {{"channel", "media"}, {"session_id", sessionId}, {"device_name", options.device_name},
                 {"os", osName(options.os)}}));
        }
        if (remember) {
            trust_.remember(serverFp, peerName);
        }
        std::shared_ptr<OfficeChannels> channels;
        {
            std::lock_guard lock(mutex_);
            auto officeOptions = officeOptions_;
            officeOptions.local_capabilities = localCaps;
            officeOptions.peer_capabilities = readOfficeCapabilities(auth);
            officeOptions.expect_bulk = auth.value("bulk", false);
            channels = std::make_shared<OfficeChannels>(control, std::move(officeOptions));
            office_ = channels;
        }
        const auto weak = weak_from_this();
        const auto closed = [weak](std::string reason) {
            if (const auto self = weak.lock()) {
                self->setFinished(reason.empty() ? "Host closed the connection" : std::move(reason));
            }
        };
        control->startAsync([weak](Packet packet) {
            if (const auto self = weak.lock()) {
                self->controlPacket(std::move(packet));
            }
        }, closed);
        media->startAsync([weak](Packet packet) {
            if (const auto self = weak.lock()) {
                self->mediaPacket(std::move(packet));
            }
        }, closed);

        if (auth.value("bulk", false) && !stop.stop_requested()) {
            try {
                const auto bulk = bound.bulk ? bound.bulk : connectTls(serverFp);
                if (!bound.bulk) {
                    bulk->sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
                        {{"channel", "bulk"}, {"session_id", sessionId}, {"device_name", options.device_name},
                         {"os", osName(options.os)}}));
                }
                if (!channels->attachBulk(bulk)) channels->markBulkUnavailable();
            } catch (const std::exception& error) {
                channels->markBulkUnavailable();
                if (!stop.stop_requested()) {
                    spdlog::warn("Bulk channel unavailable: {}", error.what());
                }
            }
        }

        {
            std::lock_guard lock(mutex_);
            if (finished_) {
                return;
            }
            connected_ = true;
            connectedOnce_ = true;
            lastServerFp_ = serverFp;
        }
        if (reconnecting && callbacks_.onReconnecting) {
            try {
                callbacks_.onReconnecting(0, "已恢复连接");
            } catch (const std::exception& error) {
                spdlog::warn("Viewer reconnect recovered callback failed: {}", error.what());
            }
        }
        if (callbacks_.onConnected) {
            callbacks_.onConnected(std::move(displays));
        }
        if (reconnecting) {
            std::optional<DisplaySelection> selection;
            {
                std::lock_guard lock(mutex_);
                selection = lastDisplaySelection_;
            }
            if (selection) {
                send(makeJsonPacket(MsgType::SelectDisplay, 0,
                    {{"display_id", selection->id}, {"bitrate_kbps", selection->bitrate_kbps},
                     {"max_fps", selection->max_fps}, {"max_width", selection->max_width},
                     {"max_height", selection->max_height}, {"quality_mode", selection->quality_mode}}));
            }
            std::optional<PrivacyModeRequest> reapply;
            {
                std::lock_guard lock(mutex_);
                if (privacyCaps_.allowed) reapply = restorePrivacyOnReconnect_;
                else restorePrivacyOnReconnect_.reset();
            }
            if (reapply) setPrivacyMode(*reapply);
        }
    }

    void controlPacket(Packet packet) {
        try {
            if (packet.header.type == MsgType::PrivacyModeState) {
                const auto state = decodePrivacyState(decodeJson(packet));
                if (!state) return;
                {
                    std::lock_guard lock(mutex_);
                    privacyState_ = *state;
                    if (state->active && requestedPrivacy_) {
                        restorePrivacyOnReconnect_ = requestedPrivacy_;
                    } else if (!state->active) {
                        restorePrivacyOnReconnect_.reset();
                    }
                    requestedPrivacy_.reset();
                }
                if (callbacks_.onPrivacyStateChanged) callbacks_.onPrivacyStateChanged(*state);
            } else if (packet.header.type == MsgType::FileListResponse) {
                if (const auto channels = office(); channels && channels->remoteFilePullAvailable()) {
                    auto response = std::get<FileListResponse>(decodeRemoteFileMessage(packet));
                    channels->noteRemoteFileResponse(response);
                    if (callbacks_.onRemoteFileList) callbacks_.onRemoteFileList(std::move(response));
                }
            } else if (isDragMessage(packet.header.type)) {
                if (const auto channels = office()) {
                    channels->receiveDragMessage(packet);
                }
            } else if (packet.header.type == MsgType::ClipboardSync) {
                if (const auto channels = office()) {
                    channels->receiveClipboard(packet, ChannelType::Control);
                }
            } else if (packet.header.type == MsgType::Pong) {
                const auto sent = decodeHeartbeat(packet.payload);
                const auto arrived = monotonicUs();
                std::lock_guard lock(mutex_);
                if (sent == lastPing_ && sent <= arrived) {
                    rtt_ = static_cast<double>(arrived - sent) / 1000.0;
                }
            } else if (packet.header.type == MsgType::CursorShape) {
                auto shape = decodeCursorShape(packet.payload);
                if (callbacks_.onCursorShape) {
                    callbacks_.onCursorShape(std::move(shape));
                }
            } else if (packet.header.type == MsgType::SelectDisplay) {
                const auto display = decodeJson(packet);
                std::lock_guard lock(mutex_);
                backend_ = display.value("encoder_backend", "");
            }
        } catch (const std::exception& error) {
            spdlog::debug("Viewer control message ignored: {}", error.what());
        }
    }

    void mediaPacket(Packet packet) {
        if (packet.header.type != MsgType::VideoFrame) {
            return;
        }
        bool needKey{};
        {
            std::lock_guard lock(mutex_);
            if (finished_) {
                return;
            }
            bytesReceived_ += packet.payload.size();
            constexpr std::size_t queueLimit = 8;
            const bool key = packet.payload.size() >= 18 && packet.payload[16] == 1;
            if (key || mediaQueue_.size() >= queueLimit ||
                (nextVideoSequence_ && *nextVideoSequence_ != packet.header.seq_or_ts)) {
                queueDrops_ += mediaQueue_.size();
                mediaQueue_.clear();
                awaitingKey_ = !key;
            }
            nextVideoSequence_ = packet.header.seq_or_ts + 1;
            if (!awaitingKey_) {
                mediaQueue_.push_back({std::move(packet), Clock::now()});
                maxQueueDepth_ = std::max(maxQueueDepth_, mediaQueue_.size());
            } else {
                ++queueDrops_;
                needKey = shouldRequestKey();
            }
        }
        if (needKey) {
            send(makePacket(MsgType::RequestIdr, 0, {}));
        }
        ready_.notify_one();
    }

    // Called with mutex_ held so queue drops and decode failures share one retry limit.
    bool shouldRequestKey() {
        const auto now = Clock::now();
        if (lastKeyRequest_ && now - *lastKeyRequest_ < 400ms) {
            return false;
        }
        lastKeyRequest_ = now;
        return true;
    }

    void decodeLoop(std::stop_token stop) {
        Decoder decoder(std::nullopt, callbacks_.nativeVideoOutput);
        std::string_view loggedDecoder;
        auto intervalStart = Clock::now();
        auto nextPing = intervalStart;
        std::size_t rendered{};
        int videoWidth{};
        int videoHeight{};
        const bool diagnostics = std::getenv("LANREMOTE_VIDEO_DIAGNOSTICS") != nullptr;
        ActiveFrameIntervals intervals;
        std::vector<double> queueWaits;
        Clock::duration decodeTime{};
        std::size_t decodeCount{};
        while (!stop.stop_requested()) {
            std::optional<Packet> packet;
            std::optional<ViewerStats> stats;
            bool ping{}, needKey{}, emitOutput{true};
            Clock::duration queueWait{};
            std::size_t queueDrops{}, maxQueueDepth{};
            {
                std::unique_lock lock(mutex_);
                ready_.wait_until(lock, nextPing, [&] { return finished_ || !mediaQueue_.empty(); });
                if (finished_) {
                    break;
                }
                const auto now = Clock::now();
                ping = now >= nextPing;
                if (ping) {
                    if (now - intervalStart >= 1s) {
                        const auto seconds = std::chrono::duration<double>(now - intervalStart).count();
                        stats = ViewerStats{rtt_, static_cast<double>(rendered) / seconds,
                            static_cast<double>(bytesReceived_) * 8.0 / 1000.0 / seconds, backend_, input_backend_,
                            loggedDecoder.empty() ? std::string{} : std::string(loggedDecoder),
                            transport_kind_, 0.0, remote_app_version_, videoWidth, videoHeight};
                        bytesReceived_ = 0;
                        queueDrops = std::exchange(queueDrops_, 0);
                        maxQueueDepth = std::exchange(maxQueueDepth_, mediaQueue_.size());
                        rendered = 0;
                        intervalStart = now;
                    }
                    nextPing = now + 1s;
                }
                if (!mediaQueue_.empty()) {
                    // A new IDR clears its predecessors, so only the head can be a keyframe.
                    if (mediaQueue_.size() >= 3 && now - mediaQueue_.front().received_at > 150ms &&
                        !mediaQueue_.front().isKey()) {
                        queueDrops_ += mediaQueue_.size();
                        mediaQueue_.clear();
                        awaitingKey_ = true;
                        needKey = shouldRequestKey();
                    } else {
                        queueWait = now - mediaQueue_.front().received_at;
                        // Any newer packet implies original depth >= 2, even before 35 ms.
                        packet = std::move(mediaQueue_.front().packet);
                        mediaQueue_.pop_front();
                        emitOutput = mediaQueue_.empty();
                    }
                }
            }
            if (needKey) send(makePacket(MsgType::RequestIdr, 0, {}));
            if (ping) {
                sendPing();
            }
            if (stats && transport_kind_ != TransportKind::LanTls) {
                const auto [control, media] = connections();
                stats->loss_rate = media->metrics().loss_rate;
                const auto transportRtt = control->metrics().smoothed_rtt_ms;
                if (transportRtt > 0.0) {
                    stats->rtt_ms = transportRtt;
                }
            }
            if (stats && diagnostics) {
                const auto [p50, p95, p99, maximum] = summarizeFrameIntervals(intervals.samples);
                const double avgDecodeMs = decodeCount ? std::chrono::duration<double, std::milli>(decodeTime).count() / decodeCount : 0;
                spdlog::info("Receiver {:.1f} fps RTT {:.2f} ms frame intervals P50 {:.2f} P95 {:.2f} P99 {:.2f} Max {:.2f} ms "
                             "avg decode ms {:.2f} queue drops {} max queue depth {} active_intervals={} "
                             "over_50ms_pct={:.2f} queue_wait_p95_ms={:.2f} catchup_skipped={}",
                             stats->fps, stats->rtt_ms, p50, p95, p99, maximum, avgDecodeMs, queueDrops, maxQueueDepth,
                             intervals.samples.size(), intervals.slowPercent(), summarizeFrameIntervals(queueWaits)[1],
                             std::exchange(catchupSkipped_, 0));
                intervals.samples.clear();
                queueWaits.clear();
                decodeTime = {};
                decodeCount = 0;
            }
            if (stats && callbacks_.onStats) {
                callbacks_.onStats(std::move(*stats));
            }
            if (packet) {
                try {
                    const auto encoded = decodeVideoFrame(packet->payload);
                    const auto start = diagnostics ? Clock::now() : Clock::time_point{};
                    auto frames = decoder.decode(encoded, emitOutput);
                    if (diagnostics) {
                        decodeTime += Clock::now() - start;
                        ++decodeCount;
                        queueWaits.push_back(std::chrono::duration<double, std::milli>(queueWait).count());
                        if (!emitOutput) ++catchupSkipped_;
                    }
                    for (auto& frame : frames) {
                        if (loggedDecoder != decoder.backendName()) {
                            loggedDecoder = decoder.backendName();
                            spdlog::info("H.264 decoder backend: {}", loggedDecoder);
                        }
                        if (diagnostics) intervals.record(Clock::now());
                        videoWidth = frame.width;
                        videoHeight = frame.height;
                        ++rendered;
                        if (callbacks_.onFrame) {
                            callbacks_.onFrame(std::move(frame));
                        }
                    }
                } catch (const std::exception& error) {
                    spdlog::debug("Viewer decode failed: {}", error.what());
                    bool request;
                    {
                        std::lock_guard lock(mutex_);
                        while (!mediaQueue_.empty() && !mediaQueue_.front().isKey()) {
                            mediaQueue_.pop_front();
                            ++queueDrops_;
                        }
                        awaitingKey_ = mediaQueue_.empty();
                        request = awaitingKey_ && shouldRequestKey();
                    }
                    if (request) {
                        send(makePacket(MsgType::RequestIdr, 0, {}));
                    }
                }
            }
        }
    }

    void sendPing() {
        const auto timestamp = monotonicUs();
        {
            std::lock_guard lock(mutex_);
            lastPing_ = timestamp;
        }
        const auto heartbeat = encodeHeartbeat(timestamp);
        send(makePacket(MsgType::Ping, 0, {heartbeat.begin(), heartbeat.end()}));
    }

    struct DisplaySelection {
        std::uint32_t id{};
        int bitrate_kbps{};
        int max_fps{};
        int max_width{};
        int max_height{};
        std::string quality_mode;
    };

    const TlsContext& identity_;
    TrustStore& trust_;
    const ViewerCallbacks& callbacks_;
    OfficeOptions officeOptions_;
    std::shared_ptr<OfficeChannels> office_;
    std::atomic<OsType> remoteOs_{OsType::Unknown};
    mutable std::mutex mutex_;
    std::condition_variable_any ready_;
    Connection control_;
    Connection media_;
    struct QueuedVideo {
        Packet packet;
        Clock::time_point received_at;
        bool isKey() const { return packet.payload.size() >= 18 && packet.payload[16] == 1; }
    };
    std::deque<QueuedVideo> mediaQueue_;
    std::size_t catchupSkipped_{};
    std::size_t queueDrops_{};
    std::size_t maxQueueDepth_{};
    std::optional<std::uint32_t> nextVideoSequence_;
    std::optional<Clock::time_point> lastKeyRequest_;
    std::optional<DisplaySelection> lastDisplaySelection_;
    PrivacyCapabilities privacyCaps_;
    PrivacyModeState privacyState_;
    std::optional<PrivacyModeRequest> requestedPrivacy_;
    std::optional<PrivacyModeRequest> restorePrivacyOnReconnect_;
    bool awaitingKey_{true};
    std::string reason_;
    std::string lastServerFp_;
    std::string remoteHostName_;
    std::string backend_;
    std::string input_backend_;
    TransportKind transport_kind_{TransportKind::LanTls};
    std::string remote_app_version_;
    std::size_t bytesReceived_{};
    std::uint64_t lastPing_{};
    double rtt_{};
    bool connected_{};
    bool connectedOnce_{};
    bool finished_{};
};

} // namespace

struct SessionViewer::Impl {
    Impl(const TlsContext& tls, TrustStore& peers, ViewerCallbacks actions)
        : identity(tls), trust(peers), callbacks(std::move(actions)) {}

    std::shared_ptr<ViewerConnection> connection() const {
        std::lock_guard lock(mutex);
        return current;
    }

    const TlsContext& identity;
    TrustStore& trust;
    ViewerCallbacks callbacks;
    OfficeOptions officeOptions;
    mutable std::mutex mutex;
    std::shared_ptr<ViewerConnection> current;
    std::jthread worker;
};

SessionViewer::SessionViewer(const TlsContext& identity, TrustStore& trust, ViewerCallbacks callbacks)
    : impl_(std::make_unique<Impl>(identity, trust, std::move(callbacks))) {}

SessionViewer::~SessionViewer() { disconnect(); }

void SessionViewer::connect(ViewerOptions options) {
    connect(std::move(options), {});
}

void SessionViewer::connect(ViewerOptions options, PreboundChannels channels) {
    const bool usingPrebound = channels.control || channels.media || channels.bulk;
    const bool needsEndpoint = !usingPrebound || (channels.control && !channels.bulk &&
        channels.control->transportKind() == TransportKind::LanTls) || !channels.media;
    if ((usingPrebound && !validPreboundChannels(channels)) ||
        (needsEndpoint && (options.host.empty() || options.port == 0)) ||
        (!options.pin.empty() && !isPin(options.pin))) {
        throw std::invalid_argument("Invalid viewer endpoint or six-digit PIN");
    }
    disconnect();
    std::lock_guard lock(impl_->mutex);
    if (impl_->worker.joinable()) {
        throw std::logic_error("Cannot reconnect from a Viewer callback");
    }
    auto optionsForOffice = impl_->officeOptions;
    optionsForOffice.on_transfer = impl_->callbacks.onTransferProgress;
    optionsForOffice.drag_callbacks.accept_forward = false;
    optionsForOffice.drag_callbacks.on_target_hint = impl_->callbacks.onDragTargetHint;
    optionsForOffice.drag_callbacks.on_clipboard_too_large = impl_->callbacks.onClipboardFilesTooLarge;
    optionsForOffice.drag_callbacks.on_message = [callback = impl_->callbacks.onDragFeedback,
                                                  reverse = impl_->callbacks.onReverseOffer](const DragMessage& message) {
        if (const auto* feedback = std::get_if<DragFeedback>(&message); callback && feedback) callback(*feedback);
        if (const auto* offer = std::get_if<DragReverseOffer>(&message); reverse && offer) reverse(*offer);
    };
    auto state = std::make_shared<ViewerConnection>(impl_->identity, impl_->trust, impl_->callbacks,
                                                    std::move(optionsForOffice));
    impl_->worker = std::jthread([state, options = std::move(options), channels = std::move(channels)]
                                 (std::stop_token stop) {
        state->run(options, channels, stop);
    });
    impl_->current = std::move(state);
}

void SessionViewer::disconnect() {
    std::jthread stopping;
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->worker.joinable()) {
            return;
        }
        impl_->worker.request_stop();
        impl_->current->setFinished("Disconnected");
        if (impl_->worker.get_id() == std::this_thread::get_id()) {
            return;
        }
        stopping = std::move(impl_->worker);
        impl_->current.reset();
    }
}

void SessionViewer::sendMouseEvent(const MouseEvent& event) {
    if (const auto state = impl_->connection()) {
        const bool required = event.event_kind == MouseEventKind::ButtonDown || event.event_kind == MouseEventKind::ButtonUp;
        state->send(makePacket(MsgType::MouseEvent, 0, encodeMouseEvent(event)), required);
    }
}

void SessionViewer::sendKeyEvent(const KeyEvent& event) {
    if (const auto state = impl_->connection()) {
        state->send(makePacket(MsgType::KeyEvent, 0, encodeKeyEvent(event)), true);
    }
}

void SessionViewer::requestIdr() {
    if (const auto state = impl_->connection()) {
        state->send(makePacket(MsgType::RequestIdr, 0, {}));
    }
}

void SessionViewer::selectDisplay(std::uint32_t id, int bitrate_kbps, int max_fps, int max_width, int max_height,
                                  std::string_view quality_mode) {
    quality_mode = quality_mode == "smooth" ? "smooth" : "clarity";
    if (const auto state = impl_->connection()) {
        state->rememberDisplaySelection(id, bitrate_kbps, max_fps, max_width, max_height, quality_mode);
        state->send(makeJsonPacket(MsgType::SelectDisplay, 0,
            {{"display_id", id}, {"bitrate_kbps", bitrate_kbps}, {"max_fps", max_fps},
             {"max_width", max_width}, {"max_height", max_height}, {"quality_mode", quality_mode}}));
    }
}

PrivacyCapabilities SessionViewer::peerPrivacyCapabilities() const {
    const auto current = impl_->connection();
    return current ? current->peerPrivacyCapabilities() : PrivacyCapabilities{};
}

PrivacyModeState SessionViewer::privacyState() const {
    const auto current = impl_->connection();
    return current ? current->privacyState() : PrivacyModeState{};
}

bool SessionViewer::setPrivacyMode(const PrivacyModeRequest& request) {
    const auto current = impl_->connection();
    return current && current->setPrivacyMode(request);
}

OsType SessionViewer::remoteOs() const noexcept {
    const auto state = impl_->connection();
    return state ? state->remoteOs() : OsType::Unknown;
}

std::string SessionViewer::peerFingerprint() const {
    const auto state = impl_->connection();
    return state ? state->peerFingerprint() : std::string{};
}

std::string SessionViewer::remoteHostName() const {
    const auto state = impl_->connection();
    return state ? state->remoteHostName() : std::string{};
}

TransportKind SessionViewer::transportKind() const noexcept {
    const auto state = impl_->connection();
    return state ? state->transportKind() : TransportKind::LanTls;
}

void SessionViewer::setClipboard(IClipboard* clipboard) {
    std::lock_guard lock(impl_->mutex);
    impl_->officeOptions.clipboard = clipboard;
}

void SessionViewer::setDownloadDirectory(std::filesystem::path directory) {
    std::lock_guard lock(impl_->mutex);
    impl_->officeOptions.download_directory = std::move(directory);
}

void SessionViewer::setClipboardEnabled(bool enabled) {
    std::lock_guard lock(impl_->mutex);
    impl_->officeOptions.clipboard_enabled = enabled;
    if (impl_->current) {
        impl_->current->setClipboardEnabled(enabled);
    }
}

void SessionViewer::clipboardChanged() {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) {
            office->publishClipboard();
        }
    }
}

std::string SessionViewer::sendFile(const std::filesystem::path& path, std::string filename) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) {
            return office->sendFile(path, std::move(filename));
        }
    }
    throw std::runtime_error("No active Host session");
}

std::string SessionViewer::sendFile(const FileTransferRequest& request) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) return office->sendFile(request);
    }
    throw std::runtime_error("No active Host session");
}

bool SessionViewer::peerSupportsRemoteFilePull() const {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) return office->remoteFilePullAvailable();
    }
    return false;
}

std::string SessionViewer::requestRemoteFileList(const std::string& path) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->remoteFilePullAvailable()) {
            FileListRequest request{generateRandomHex(16), path};
            if (state->send(encodeRemoteFileMessage(request))) return request.req_id;
        }
    }
    return {};
}

bool SessionViewer::requestRemoteDownload(const std::vector<std::string>& paths, std::filesystem::path directory) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->remoteFilePullAvailable()) {
            return office->requestRemoteDownload({generateRandomHex(16), paths}, std::move(directory));
        }
    }
    return false;
}

bool SessionViewer::peerSupportsDragDrop() const {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) return office->canSendDrag();
    }
    return false;
}

bool SessionViewer::peerSupportsReverseDrag() const {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) return office->canReverseDrag();
    }
    return false;
}

bool SessionViewer::probeReverseDrag(const DragReverseProbe& probe) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->canReverseDrag()) {
            return office->dragController()->probeReverse(probe);
        }
    }
    return false;
}

bool SessionViewer::pullReverseDrag(std::string_view drag, ReversePullCallback completion) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->canReverseDrag()) {
            return office->dragController()->pullReverse(drag, std::move(completion));
        }
    }
    return false;
}

ReversePullResult SessionViewer::finishReverseDrag(std::string_view drag, bool save) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->dragController()) {
            return office->dragController()->finishReverse(drag, save);
        }
    }
    return {{}, false, "Remote session is no longer active"};
}

void SessionViewer::cancelReverseDrag(std::string_view drag) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->dragController()) {
            office->dragController()->cancelReverse(drag);
        }
    }
}

DndBackend SessionViewer::peerDragBackend() const {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) return office->peerDragBackend();
    }
    return DndBackend::None;
}

bool SessionViewer::sendDrag(const DragMessage& message, bool required) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office(); office && office->canSendDrag()) {
            return state->send(encodeDragMessage(message), required);
        }
    }
    return false;
}

bool SessionViewer::sendDragEnter(const DragEnter& message) { return sendDrag(message, true); }
bool SessionViewer::sendDragMove(const DragMove& message) { return sendDrag(message, false); }
bool SessionViewer::sendDragLeave(const DragLeave& message) { return sendDrag(message, true); }
bool SessionViewer::sendDragDrop(const DragDrop& message) { return sendDrag(message, true); }

bool SessionViewer::openDropDirectory(std::string_view drag_id) {
    return sendDrag(DragFeedback{std::string(drag_id), "open_directory", DragResult::FallbackDefault, {}, {}}, false);
}

void SessionViewer::cancelFile(std::string_view id) {
    if (const auto state = impl_->connection()) {
        if (const auto office = state->office()) {
            office->cancelFile(id);
        }
    }
}

} // namespace lanremote
