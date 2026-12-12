#include "net/quic_transport.hpp"

#include "net/tls_context.hpp"
#include "net/trust_store.hpp"

#include <asio/post.hpp>
#include <asio/steady_timer.hpp>

#include <algorithm>
#include <cmath>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

#include <openssl/x509.h>

extern "C" {
#include <picotls.h>
#include <picotls/openssl.h>
#include <picoquic_internal.h>
#include <picoquic_bbr.h>
#include <picoquic_cubic.h>
}

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Endpoint = QuicEndpoint::Endpoint;
constexpr char alpn[] = "lanremote-quic-v1";
constexpr std::array<std::uint64_t, 3> streamIds{0, 4, 8};
constexpr unsigned mediaLane = 1;
constexpr unsigned bulkLane = 2;
constexpr std::size_t mediaFloor = 256 * 1024;
constexpr std::size_t queueLimit = 32 * 1024 * 1024;
constexpr std::size_t receiveLimit = 32 * 1024 * 1024;
constexpr std::size_t controlAndBulkLimit = 512 * 1024;
constexpr std::size_t maxPackets = 32;
constexpr std::size_t localUnsentLimit = 2;

std::size_t mediaInFlightLimit(double rttMs) {
    if (rttMs <= 0) return 8;
    const auto frames = std::ceil(60.0 * std::clamp(rttMs, 20.0, 250.0) / 1000.0);
    return std::clamp<std::size_t>(static_cast<std::size_t>(frames) + 4, 6, 20);
}

constexpr std::uint8_t bulkOpening = 0;
constexpr std::uint64_t protocolError = 1;

Endpoint fromNative(const sockaddr* address) {
    Endpoint result;
    if (!address) return result;
    std::size_t size;
    if (address->sa_family == AF_INET) {
        size = sizeof(sockaddr_in);
    } else if (address->sa_family == AF_INET6) {
        size = sizeof(sockaddr_in6);
    } else {
        return result;
    }
    std::memcpy(result.data(), address, size);
    result.resize(size);
    return result;
}

struct Attempt {
    std::atomic<bool> cancelled{};
    std::string expected;
    QuicEndpoint::Result result;
    Clock::time_point timeout{Clock::now() + 5s};
};

struct Lane {
    struct Frame {
        std::array<std::uint8_t, packetHeaderSize> header;
        std::vector<std::uint8_t> data;
        std::size_t size() const { return header.size() + data.size(); }
    };

    std::deque<Frame> outgoing;
    std::deque<std::uint64_t> unacked;
    std::size_t queuedBytes{};
    std::uint64_t submitted{};
    std::uint64_t sentOffset{};
    std::uint64_t acknowledged{};
    std::array<std::uint8_t, packetHeaderSize> inputHeader{};
    std::size_t headerUsed{};
    std::optional<Packet> partial;
    std::deque<Packet> incoming;
    std::size_t inboundBytes{};
    IChannel::PacketHandler handler;
    IChannel::CloseHandler closeHandler;

    std::size_t localUnsentBytes() const {
        return queuedBytes + static_cast<std::size_t>(submitted - sentOffset);
    }

    std::size_t localUnsentPackets() const {
        return outgoing.size() + std::count_if(unacked.begin(), unacked.end(),
            [this](auto end) { return end > sentOffset; });
    }

    std::size_t pending() const {
        return queuedBytes + static_cast<std::size_t>(submitted - acknowledged);
    }

    void parse(std::span<const std::uint8_t> bytes) {
        while (!bytes.empty()) {
            if (!partial) {
                const auto amount = std::min(bytes.size(), inputHeader.size() - headerUsed);
                std::copy_n(bytes.begin(), amount, inputHeader.begin() + headerUsed);
                headerUsed += amount;
                bytes = bytes.subspan(amount);
                if (headerUsed < inputHeader.size()) break;
                partial.emplace(Packet{decodeHeader(inputHeader), {}});
                headerUsed = 0;
            }
            auto& packet = *partial;
            const auto amount = std::min(bytes.size(), packet.header.payload_len - packet.payload.size());
            packet.payload.insert(packet.payload.end(), bytes.begin(), bytes.begin() + amount);
            bytes = bytes.subspan(amount);
            if (packet.payload.size() == packet.header.payload_len) {
                const auto size = packetHeaderSize + packet.payload.size();
                if (incoming.size() >= 256 || size > receiveLimit - inboundBytes) {
                    throw std::runtime_error("QUIC receive queue is full");
                }
                inboundBytes += size;
                incoming.push_back(std::move(packet));
                partial.reset();
            }
        }
    }
};

struct Connection {
    struct LossSample {
        Clock::time_point at;
        std::uint64_t sent{};
        std::uint64_t lost{};
    };

    std::mutex mutex;
    std::condition_variable changed;
    std::array<Lane, 3> lanes;
    std::shared_ptr<Attempt> attempt;
    std::function<void()> wake;
    asio::io_context::executor_type executor;
    std::string fingerprint; // Written on the event thread before publication.
    Endpoint peerEndpoint;
    std::string peerIp;
    TransportMetrics quality;
    std::deque<LossSample> lossWindow;
    Clock::time_point closeDeadline{};
    std::string closedReason;
    bool client{};
    bool ready{};
    bool published{};
    bool bulkOpened{};
    bool abort{};
    bool closed{};

    Connection(asio::io_context& io, Endpoint peer, bool relayed, bool outgoing, std::function<void()> notify)
        : wake(std::move(notify)), executor(io.get_executor()), peerEndpoint(peer),
          peerIp(relayed ? "wan-relay" : peer.address().to_string()), client(outgoing) {
        quality.kind = relayed ? TransportKind::WanQuicRelay
                               : (peer.address().is_v6() ? TransportKind::WanQuicIpv6 : TransportKind::WanQuicIpv4);
        lossWindow.push_back({Clock::now(), 0, 0});
    }

    std::size_t mediaWatermark() const {
        const double rttSec = std::clamp(quality.smoothed_rtt_ms, 20.0, 250.0) / 1000.0;
        const auto bdpBytes = static_cast<std::size_t>((static_cast<double>(quality.pacing_rate_bps) / 8.0) * rttSec * 2.0);
        return std::clamp(bdpBytes, mediaFloor, std::size_t{2 * 1024 * 1024});
    }

    std::size_t watermark(unsigned lane) const {
        return lane == mediaLane ? mediaWatermark() : controlAndBulkLimit;
    }

    bool writable() const { return !closed && !abort && closeDeadline == Clock::time_point{}; }
};

class QuicChannel final : public IChannel {
public:
    QuicChannel(std::shared_ptr<Connection> connection, unsigned lane)
        : connection_(std::move(connection)), lane_(lane) {}

    void sendPacket(const Packet& packet) override {
        auto& c = *connection_;
        if (c.executor.running_in_this_thread()) throw std::logic_error("Blocking send on the QUIC event thread");
        if (lane_ == mediaLane && c.client) throw std::logic_error("Viewer cannot send on the media stream");
        auto frame = makeFrame(packet);
        std::unique_lock lock(c.mutex);
        auto& lane = c.lanes[lane_];
        c.changed.wait(lock, [&] {
            return !c.writable() || hasRoom(c, lane, frame, maxPackets);
        });
        if (!c.writable()) throw std::runtime_error("QUIC channel is closed");
        add(lane, std::move(frame));
        lock.unlock();
        c.wake();
    }

    bool trySendPacket(Packet packet, std::size_t max_pending) override {
        auto& c = *connection_;
        if (lane_ == mediaLane && c.client) return false;
        auto frame = makeFrame(std::move(packet));
        {
            std::lock_guard lock(c.mutex);
            auto& lane = c.lanes[lane_];
            if (!c.writable() || !hasRoom(c, lane, frame, max_pending)) return false;
            add(lane, std::move(frame));
        }
        c.wake();
        return true;
    }

    std::optional<Packet> recvPacket() override { return receive(std::nullopt); }
    std::optional<Packet> recvPacket(std::chrono::milliseconds timeout) override { return receive(timeout); }

    void startAsync(PacketHandler handler, CloseHandler closed) override {
        if (!handler) throw std::invalid_argument("Missing QUIC packet handler");
        auto& c = *connection_;
        {
            std::lock_guard lock(c.mutex);
            auto& lane = c.lanes[lane_];
            if (lane.handler) throw std::logic_error("QUIC stream already has an async reader");
            lane.handler = std::move(handler);
            lane.closeHandler = std::move(closed);
        }
        c.wake();
    }

    const std::string& getPeerFingerprintSha256() const noexcept override { return connection_->fingerprint; }
    std::string protocolVersion() override { return "TLSv1.3"; }
    TransportKind transportKind() const noexcept override { return connection_->quality.kind; }
    std::string remoteEndpoint() const noexcept override {
        try { return connection_->peerIp; } catch (...) { return {}; }
    }

    TransportMetrics metrics() const override {
        std::lock_guard lock(connection_->mutex);
        auto report = connection_->quality;
        const auto& lane = connection_->lanes[lane_];
        report.queued_bytes = lane.pending();
        report.local_unsent_bytes = lane.localUnsentBytes();
        report.local_unsent_packets = lane.localUnsentPackets();
        report.in_flight_packets = lane.outgoing.size() + lane.unacked.size() - report.local_unsent_packets;
        report.max_queued_bytes = connection_->watermark(lane_);
        return report;
    }

    void cancel() noexcept override {
        try {
            auto& c = *connection_;
            {
                std::lock_guard lock(c.mutex);
                c.abort = true;
            }
            c.changed.notify_all();
            c.wake();
        } catch (...) {
        }
    }

    void close() override {
        auto& c = *connection_;
        Clock::time_point deadline;
        {
            std::lock_guard lock(c.mutex);
            if (!c.writable()) return;
            deadline = c.closeDeadline = Clock::now() + 250ms;
        }
        c.changed.notify_all();
        c.wake();
        if (!c.executor.running_in_this_thread()) {
            std::unique_lock lock(c.mutex);
            c.changed.wait_until(lock, deadline + 20ms, [&] { return c.closed; });
        }
    }

private:
    static Lane::Frame makeFrame(Packet packet) {
        if (packet.payload.size() != packet.header.payload_len) throw std::invalid_argument("QUIC frame length mismatch");
        return {encodeHeader(packet.header), std::move(packet.payload)};
    }

    bool hasRoom(const Connection& c, const Lane& lane, const Lane::Frame& frame, std::size_t limit) const {
        const auto pending = lane.pending();
        if (frame.size() > queueLimit - pending || !limit) return false;
        if (lane_ == mediaLane) {
            if (!pending) return true; // A single IDR may exceed the watermark.
            if (lane.localUnsentPackets() >= localUnsentLimit) return false;
            limit = std::min(limit, mediaInFlightLimit(c.quality.smoothed_rtt_ms));
        }
        return pending <= c.watermark(lane_) && lane.outgoing.size() + lane.unacked.size() < std::min(limit, maxPackets);
    }

    static void add(Lane& lane, Lane::Frame frame) {
        const auto bytes = frame.size();
        lane.outgoing.push_back(std::move(frame));
        lane.queuedBytes += bytes;
    }

    std::optional<Packet> receive(std::optional<std::chrono::milliseconds> timeout) {
        auto& c = *connection_;
        if (c.executor.running_in_this_thread()) throw std::logic_error("Blocking receive on the QUIC event thread");
        std::unique_lock lock(c.mutex);
        auto& lane = c.lanes[lane_];
        if (lane.handler) throw std::logic_error("QUIC stream already has an async reader");
        const auto available = [&] { return c.closed || c.abort || !lane.incoming.empty(); };
        if (timeout) {
            if (!c.changed.wait_for(lock, *timeout, available)) return std::nullopt;
        } else {
            c.changed.wait(lock, available);
        }
        if (lane.incoming.empty()) return std::nullopt;
        auto packet = std::move(lane.incoming.front());
        lane.incoming.pop_front();
        lane.inboundBytes -= packetHeaderSize + packet.payload.size();
        return packet;
    }

    std::shared_ptr<Connection> connection_;
    unsigned lane_;
};

} // namespace

struct QuicEndpoint::Impl : std::enable_shared_from_this<Impl> {
    // The OpenSSL certificate adapter invokes this pin policy on its decoded
    // leaf, then installs its own verify_sign callback and EVP_PKEY lifetime.
    struct PinningVerifyCertificate : ptls_openssl_override_verify_certificate_t {
        explicit PinningVerifyCertificate(Impl& endpoint) : owner(endpoint) {
            const std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store(X509_STORE_new(), X509_STORE_free);
            if (!store || ptls_openssl_init_verify_certificate(&openssl, store.get()) != 0) {
                throw std::runtime_error("Could not initialize QUIC certificate verifier");
            }
            cb = verifyPin;
            openssl.override_callback = this;
            openssl.super.algos = algorithms.data();
        }
        ~PinningVerifyCertificate() { ptls_openssl_dispose_verify_certificate(&openssl); }

        static int verifyPin(ptls_openssl_override_verify_certificate_t* base, ptls_t* tls, int, int,
                             X509* leaf, STACK_OF(X509)*) noexcept {
            auto& self = *static_cast<PinningVerifyCertificate*>(base);
            try {
                if (!leaf) return PTLS_ALERT_CERTIFICATE_REQUIRED;
                auto* cnx = static_cast<picoquic_cnx_t*>(*ptls_get_data_ptr(tls));
                return cnx ? self.owner.verify(cnx, leaf) : PTLS_ALERT_BAD_CERTIFICATE;
            } catch (...) {
                return PTLS_ALERT_BAD_CERTIFICATE;
            }
        }

        static constexpr std::array<std::uint16_t, 2> algorithms{
            PTLS_SIGNATURE_ECDSA_SECP256R1_SHA256, UINT16_MAX};
        Impl& owner;
        ptls_openssl_verify_certificate_t openssl{};
    };

    Impl(asio::io_context& context, WanUdpMux& transport, const Identity& identity, Listener inbound)
        : io(context), mux(transport), timer(io), listener(std::move(inbound)), pin(*this),
          engine(nullptr, picoquic_free) {
        if (identity.certificate.empty() != identity.privateKey.empty() ||
            (listener.accept && identity.certificate.empty())) {
            throw std::invalid_argument("QUIC requires certificate and private key together");
        }
        engine.reset(picoquic_create(16, identity.certificate.empty() ? nullptr : identity.certificate.c_str(),
            identity.privateKey.empty() ? nullptr : identity.privateKey.c_str(), nullptr,
            alpn, callback, this, nullptr, nullptr, nullptr, picoquic_current_time(), nullptr, nullptr, nullptr, 0));
        if (!engine) throw std::runtime_error("Could not create QUIC endpoint");
        auto* quic = engine.get();
        picoquic_set_verify_certificate_callback(quic, &pin.openssl.super, nullptr);
        picoquic_set_client_authentication(quic, 1);
        picoquic_set_max_half_open_retry_threshold(quic, 4);
        picoquic_set_default_idle_timeout(quic, 15000);
        picoquic_set_default_pmtud_policy(quic, picoquic_pmtud_required);
        // Leave headroom for the 17-byte encrypted relay header without IP fragmentation.
        picoquic_set_mtu_max(quic, 1380);
        // Keep enough independent receive credit for Control, Media and Bulk.
        auto tp = *picoquic_get_default_tp(quic);
        tp.initial_max_streams_bidi = 3;
        tp.initial_max_streams_uni = 0;
        tp.initial_max_stream_data_bidi_local = queueLimit;
        tp.initial_max_stream_data_bidi_remote = queueLimit;
        tp.initial_max_data = 3 * queueLimit;
        tp.migration_disabled = 0;
        picoquic_set_default_tp(quic, &tp);
        const auto* setting = std::getenv("LANREMOTE_QUIC_CC");
        picoquic_set_default_congestion_algorithm(quic,
            setting && std::string_view(setting) == "cubic" ? picoquic_cubic_algorithm : picoquic_bbr_algorithm);
    }

    ~Impl() {
        engine.reset();
        for (const auto& entry : sessions) disconnect(*entry.second, "QUIC endpoint stopped");
    }

    void wake() {
        if (scheduled.exchange(true)) return;
        asio::post(io, [weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                self->scheduled = false;
                self->pump();
            }
        });
    }

    std::shared_ptr<Connection> makeConnection(Endpoint peer, bool client) {
        const bool relayed = mux.isRelayEndpoint(peer);
        auto connection = std::make_shared<Connection>(io, peer, relayed, client, [weak = weak_from_this()] {
            if (const auto self = weak.lock()) self->wake();
        });
        connection->quality.relay_max_kbps = mux.relayMaxKbps(peer);
        return connection;
    }

    static Endpoint peerOf(picoquic_cnx_t* cnx) {
        sockaddr* peer = nullptr;
        picoquic_get_peer_addr(cnx, &peer);
        return fromNative(peer);
    }

    int verify(picoquic_cnx_t* cnx, X509* leaf) {
        const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(X509_get_pubkey(leaf), EVP_PKEY_free);
        std::array<char, 32> curve{};
        if (!key || !EVP_PKEY_is_a(key.get(), "EC") ||
            EVP_PKEY_get_group_name(key.get(), curve.data(), curve.size(), nullptr) != 1 ||
            OBJ_txt2nid(curve.data()) != NID_X9_62_prime256v1) return PTLS_ALERT_BAD_CERTIFICATE;
        std::array<unsigned char, 32> hash{};
        unsigned length = 0;
        if (!X509_digest(leaf, EVP_sha256(), hash.data(), &length) || length != hash.size()) {
            return PTLS_ALERT_BAD_CERTIFICATE;
        }
        constexpr std::string_view hex = "0123456789abcdef";
        std::string fingerprint;
        fingerprint.reserve(2 * hash.size());
        for (const auto byte : hash) {
            fingerprint.push_back(hex[byte >> 4]);
            fingerprint.push_back(hex[byte & 15]);
        }

        auto found = sessions.find(cnx);
        std::string expected;
        if (found != sessions.end() && found->second->client) {
            expected = found->second->attempt->expected;
        } else {
            if (!listener.accept) return PTLS_ALERT_BAD_CERTIFICATE;
            const auto peer = peerOf(cnx);
            if (listener.expectedPeer) {
                const auto configured = listener.expectedPeer(peer);
                if (!configured) return PTLS_ALERT_BAD_CERTIFICATE;
                if (!configured->empty()) expected = normalizeFingerprint(*configured);
            }
            if (found == sessions.end()) found = sessions.emplace(cnx, makeConnection(peer, false)).first;
        }
        if (!expected.empty() && !constantTimeEquals(expected, fingerprint)) return PTLS_ALERT_BAD_CERTIFICATE;
        found->second->fingerprint = std::move(fingerprint);
        return 0; // The Picotls OpenSSL verifier still has to verify CertificateVerify.
    }

    void receive(const Endpoint& peer, std::span<const std::uint8_t> bytes) {
        auto sender = peer;
        const bool v6 = peer.address().is_v6();
        Endpoint local(v6 ? asio::ip::udp::v6() : asio::ip::udp::v4(), v6 ? mux.localPortV6() : mux.localPortV4());
        picoquic_cnx_t* first = nullptr;
        // The mux owns mutable receive storage until this callback returns.
        picoquic_incoming_packet_ex(engine.get(), const_cast<std::uint8_t*>(bytes.data()), bytes.size(),
            sender.data(), local.data(), 0, 0, &first, picoquic_current_time());
        if (first && !sessions.contains(first) && !first->client_mode) {
            first->path[0]->send_mtu = PICOQUIC_ENFORCED_INITIAL_MTU;
            sessions.emplace(first, makeConnection(peer, false));
        }
    }

    void start(Endpoint remote, const std::shared_ptr<Attempt>& attempt) {
        if (attempt->cancelled) {
            auto done = std::exchange(attempt->result, {});
            if (done) done({}, "QUIC connection cancelled");
            return;
        }
        auto* cnx = picoquic_create_cnx(engine.get(), picoquic_null_connection_id, picoquic_null_connection_id,
                                      remote.data(), picoquic_current_time(), 1, "lanremote", alpn, 1);
        if (!cnx) {
            auto done = std::exchange(attempt->result, {});
            if (done) done({}, "Could not allocate QUIC connection");
            return;
        }
        auto session = makeConnection(remote, true);
        session->attempt = attempt;
        sessions.emplace(cnx, session);
        cnx->path[0]->send_mtu = PICOQUIC_ENFORCED_INITIAL_MTU;
        if (picoquic_start_client_cnx(cnx) != 0) {
            disconnect(*session, "Could not start QUIC handshake");
            picoquic_close_immediate(cnx);
        }
        pump();
    }

    static void disconnect(Connection& session, std::string reason) {
        {
            std::lock_guard lock(session.mutex);
            if (session.closed) return;
            session.closed = true;
            session.closedReason = std::move(reason);
            for (auto& lane : session.lanes) {
                lane.outgoing.clear();
                lane.queuedBytes = 0;
            }
        }
        session.changed.notify_all();
    }

    static int callback(picoquic_cnx_t* cnx, std::uint64_t stream, std::uint8_t* bytes, std::size_t size,
                        picoquic_call_back_event_t event, void* context, void*) noexcept {
        auto& self = *static_cast<Impl*>(context);
        try {
            const auto found = self.sessions.find(cnx);
            if (found == self.sessions.end()) return 0;
            auto& session = *found->second;
            switch (event) {
            case picoquic_callback_ready: {
                const auto* negotiated = picoquic_tls_get_negotiated_alpn(cnx);
                if (session.fingerprint.empty() || !negotiated || std::string_view(negotiated) != alpn ||
                    picoquic_tls_is_psk_handshake(cnx)) return -1;
                picoquic_enable_keep_alive(cnx, 5000000);
                if (session.client) {
                    // QUIC ID 4 is client-initiated bidi. A FIN-only opener
                    // leaves the Host as the only sender of application bytes.
                    if (picoquic_add_to_stream(cnx, 4, nullptr, 0, 1) ||
                        picoquic_add_to_stream(cnx, 8, &bulkOpening, 1, 0)) return -1;
                    session.lanes[bulkLane].submitted = 1;
                }
                session.ready = true;
                return 0;
            }
            case picoquic_callback_stream_data:
            case picoquic_callback_stream_fin: {
                const auto foundLane = std::ranges::find(streamIds, stream);
                if (foundLane == streamIds.end()) return -1;
                const auto lane = static_cast<unsigned>(foundLane - streamIds.begin());
                if (lane == mediaLane && !session.client) {
                    return size == 0 && event == picoquic_callback_stream_fin ? 0 : -1;
                }
                std::span<const std::uint8_t> data(bytes, size);
                if (lane == bulkLane && !session.client && !session.bulkOpened && !data.empty()) {
                    if (data.front() != bulkOpening) return -1;
                    session.bulkOpened = true;
                    data = data.subspan(1);
                }
                if (!data.empty()) {
                    std::lock_guard lock(session.mutex);
                    session.lanes[lane].parse(data);
                    session.changed.notify_all();
                }
                if (event == picoquic_callback_stream_fin) disconnect(session, "Peer finished a QUIC stream");
                return 0;
            }
            case picoquic_callback_close:
            case picoquic_callback_application_close:
            case picoquic_callback_stateless_reset:
            case picoquic_callback_stream_reset:
            case picoquic_callback_stop_sending:
                disconnect(session, session.ready ? "QUIC peer closed the connection" : "QUIC authentication failed");
                return 0;
            default: return 0;
            }
        } catch (...) {
            return -1;
        }
    }

    static bool flush(picoquic_cnx_t* cnx, Connection& session) {
        std::lock_guard lock(session.mutex);
        for (unsigned i = 0; i < streamIds.size(); ++i) {
            auto& lane = session.lanes[i];
            if (lane.outgoing.empty()) continue;
            const auto id = streamIds[i];
            // The client opens Media and Bulk. A peer packet may reorder the
            // openers ahead of or behind Control on the way to the Host.
            if (!session.client && !picoquic_find_stream(cnx, id)) continue;
            if (picoquic_set_stream_priority(cnx, id, static_cast<std::uint8_t>(id)) != 0) return false;
            while (!lane.outgoing.empty()) {
                auto& frame = lane.outgoing.front();
                if (picoquic_add_to_stream(cnx, id, frame.header.data(), frame.header.size(), 0) ||
                    (!frame.data.empty() && picoquic_add_to_stream(cnx, id, frame.data.data(), frame.data.size(), 0))) {
                    return false;
                }
                const auto size = frame.size();
                lane.submitted += size;
                lane.queuedBytes -= size;
                lane.unacked.push_back(lane.submitted);
                lane.outgoing.pop_front();
            }
        }
        return true;
    }

    static bool updateSentOffset(Lane& lane, const picoquic_stream_head_t* stream) {
        const auto previous = lane.sentOffset;
        lane.sentOffset = std::max(lane.sentOffset, std::min(lane.submitted, stream->sent_offset));
        return lane.sentOffset > previous;
    }

    static bool refresh(picoquic_cnx_t* cnx, Connection& session) {
        picoquic_path_quality_t path{};
        picoquic_get_default_path_quality(cnx, &path);
        const auto now = Clock::now();
        std::lock_guard lock(session.mutex);
        session.quality.smoothed_rtt_ms = static_cast<double>(path.rtt) / 1000.0;
        if (session.lossWindow.empty() || now - session.lossWindow.back().at >= 20ms) {
            session.lossWindow.push_back({now, path.sent, path.lost});
        }
        while (session.lossWindow.size() > 1 && now - session.lossWindow[1].at >= 500ms) {
            session.lossWindow.pop_front();
        }
        const auto& base = session.lossWindow.front();
        const std::uint64_t deltaSent = path.sent >= base.sent ? path.sent - base.sent : 0;
        const std::uint64_t deltaLost = path.lost >= base.lost ? path.lost - base.lost : 0;
        session.quality.loss_rate = deltaSent
            ? std::min(1.0, static_cast<double>(deltaLost) / static_cast<double>(deltaSent))
            : 0.0;
        session.quality.pacing_rate_bps = path.pacing_rate * 8;
        bool pending = false;
        for (unsigned i = 0; i < streamIds.size(); ++i) {
            auto& lane = session.lanes[i];
            if (auto* stream = picoquic_find_stream(cnx, streamIds[i])) {
                updateSentOffset(lane, stream);
                auto* first = picoquic_sack_first_item(&stream->sack_list);
                if (first && first->start_of_sack_range == 0) {
                    lane.acknowledged = std::min(lane.submitted, first->end_of_sack_range + 1);
                }
            }
            while (!lane.unacked.empty() && lane.unacked.front() <= lane.acknowledged) lane.unacked.pop_front();
            pending |= lane.pending() != 0;
        }
        session.changed.notify_all();
        return pending;
    }

    static void dispatch(Connection& session) {
        for (auto& lane : session.lanes) {
            while (true) {
                std::optional<Packet> packet;
                IChannel::PacketHandler handler;
                IChannel::CloseHandler closed;
                std::string reason;
                {
                    std::lock_guard lock(session.mutex);
                    if (lane.handler && !lane.incoming.empty()) {
                        handler = lane.handler;
                        packet = std::move(lane.incoming.front());
                        lane.incoming.pop_front();
                        lane.inboundBytes -= packetHeaderSize + packet->payload.size();
                    } else if (session.closed && lane.closeHandler) {
                        closed = std::exchange(lane.closeHandler, {});
                        reason = session.closedReason;
                    } else {
                        break;
                    }
                }
                try {
                    if (packet) handler(std::move(*packet));
                    else closed(std::move(reason));
                } catch (...) {
                    std::lock_guard lock(session.mutex);
                    session.abort = true;
                    break;
                }
            }
        }
    }

    void publish(const std::shared_ptr<Connection>& session) {
        if (!session->ready && !session->closed) return;
        if (session->attempt) {
            auto done = std::exchange(session->attempt->result, {});
            if (!done) return;
            if (session->closed || session->attempt->cancelled) {
                done({}, session->closedReason.empty() ? "QUIC connection cancelled" : session->closedReason);
                return;
            }
            done(channels(session), {});
        } else if (!session->closed && !session->published) {
            session->published = true;
            listener.accept(channels(session));
        }
    }

    static PreboundChannels channels(const std::shared_ptr<Connection>& session) {
        return {std::make_shared<QuicChannel>(session, 0), std::make_shared<QuicChannel>(session, 1),
                std::make_shared<QuicChannel>(session, 2)};
    }

    void pump() {
        constexpr auto maxWake = 20000;
        const auto now = Clock::now();
        for (auto* cnx = picoquic_get_first_cnx(engine.get()); cnx; cnx = picoquic_get_next_cnx(cnx)) {
            const auto found = sessions.find(cnx);
            if (found == sessions.end()) continue;
            auto& session = *found->second;
            const bool pending = refresh(cnx, session);
            bool cancel;
            bool finish;
            {
                std::lock_guard lock(session.mutex);
                cancel = session.abort || (session.attempt &&
                    (session.attempt->cancelled || (!session.ready && now >= session.attempt->timeout)));
                finish = session.closeDeadline != Clock::time_point{} && (!pending || now >= session.closeDeadline);
            }
            if (cancel || finish || (session.ready && !session.closed && !flush(cnx, session))) {
                picoquic_close(cnx, cancel || finish ? 0 : protocolError);
                disconnect(session, cancel ? "QUIC connection cancelled or timed out" : "QUIC connection closed");
            }
        }

        std::array<std::uint8_t, PICOQUIC_MAX_PACKET_SIZE> wire{};
        constexpr unsigned packetBudget = 128;
        unsigned sent = 0;
        for (; sent < packetBudget; ++sent) {
            sockaddr_storage destination{}, source{};
            int iface = 0;
            std::size_t length = 0;
            if (picoquic_prepare_next_packet(engine.get(), picoquic_current_time(), wire.data(), wire.size(),
                &length, &destination, &source, &iface, nullptr, nullptr) || !length) break;
            mux.send(fromNative(reinterpret_cast<const sockaddr*>(&destination)), std::span(wire).first(length));
        }

        for (auto it = sessions.begin(); it != sessions.end();) {
            auto live = picoquic_get_first_cnx(engine.get());
            while (live && live != it->first) live = picoquic_get_next_cnx(live);
            auto& session = it->second;
            if (!live) {
                disconnect(*session, "QUIC connection ended");
            } else if (sent > 0) {
                // Packet preparation advances stream offsets after the pre-send refresh.
                bool advanced = false;
                {
                    std::lock_guard lock(session->mutex);
                    for (unsigned i = 0; i < streamIds.size(); ++i) {
                        if (auto* stream = picoquic_find_stream(live, streamIds[i])) {
                            advanced |= updateSentOffset(session->lanes[i], stream);
                        }
                    }
                }
                if (advanced) session->changed.notify_all();
            }
            try {
                publish(session);
                dispatch(*session);
            } catch (...) {
                std::lock_guard lock(session->mutex);
                session->abort = true;
            }
            if (!live) {
                if (session->quality.kind == TransportKind::WanQuicRelay) {
                    mux.unregisterRelayRoute(session->peerEndpoint);
                }
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (picoquic_get_first_cnx(engine.get())) {
            const auto delay = picoquic_get_next_wake_delay(engine.get(), picoquic_current_time(), maxWake);
            if (sent == packetBudget && delay <= 0) {
                timerArmed = false;
                timer.cancel();
                wake();
                return;
            }
            const auto deadline = Clock::now() + std::chrono::microseconds(std::max<std::int64_t>(delay, 0));
            if (timerArmed && deadline >= timerDeadline && deadline - timerDeadline <= 1ms) return;
            timerDeadline = deadline;
            timerArmed = true;
            timer.expires_at(deadline);
            timer.async_wait([weak = weak_from_this(), deadline](const asio::error_code& error) {
                if (!error) {
                    if (const auto self = weak.lock(); self && self->timerDeadline == deadline) {
                        self->timerArmed = false;
                        self->pump();
                    }
                }
            });
        } else if (timerArmed) {
            timerArmed = false;
            timer.cancel();
        }
    }

    asio::io_context& io;
    WanUdpMux& mux;
    asio::steady_timer timer;
    Clock::time_point timerDeadline{};
    bool timerArmed{};
    Listener listener;
    std::atomic<bool> scheduled{};
    PinningVerifyCertificate pin;
    std::unique_ptr<picoquic_quic_t, decltype(&picoquic_free)> engine;
    std::map<picoquic_cnx_t*, std::shared_ptr<Connection>> sessions;
};

QuicEndpoint::QuicEndpoint(asio::io_context& io, WanUdpMux& mux, const TlsContext& identity, Listener listener)
    : QuicEndpoint(io, mux, Identity{identity.certificatePath(), identity.privateKeyPath()}, std::move(listener)) {}

QuicEndpoint::QuicEndpoint(asio::io_context& io, WanUdpMux& mux, Identity identity, Listener listener)
    : impl_(std::make_shared<Impl>(io, mux, identity, std::move(listener))) {
    const std::weak_ptr weak = impl_;
    mux.setQuicHandler([weak](const Endpoint& from, auto bytes) {
        if (const auto self = weak.lock()) self->receive(from, bytes);
    }, [weak] {
        if (const auto self = weak.lock()) self->pump();
    });
}

QuicEndpoint::~QuicEndpoint() {
    impl_->mux.setQuicHandler({});
}

QuicEndpoint::Cancel QuicEndpoint::connect(Endpoint remote, std::string expected, Result result) {
    auto attempt = std::make_shared<Attempt>();
    if (!expected.empty()) attempt->expected = normalizeFingerprint(expected);
    attempt->result = std::move(result);
    const auto weak = std::weak_ptr(impl_);
    asio::post(impl_->io, [weak, remote, attempt] {
        if (const auto self = weak.lock()) self->start(remote, attempt);
        else if (attempt->result) attempt->result({}, "QUIC endpoint stopped");
    });
    return [weak, attempt] {
        attempt->cancelled = true;
        if (const auto self = weak.lock()) self->wake();
    };
}

} // namespace lanremote
