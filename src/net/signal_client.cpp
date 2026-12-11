#include "net/signal_client.hpp"

#include "net/network_utils.hpp"

#include <asio/dispatch.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <array>
#include <ctime>
#include <openssl/crypto.h>
#include <random>
#include <stdexcept>
#include <utility>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using asio::ip::udp;
using namespace signal;

constexpr auto freshness = 45s;
constexpr auto requestTimeout = 5s;

std::array<udp::endpoint, 2> resolve(asio::io_context& io, const SignalOptions& options) {
    std::array<udp::endpoint, 2> addresses{};
    if (!options.server.empty()) {
        // Parse IP literals directly without triggering any system DNS query
        // (critical when TUN proxies intercept DNS with Fake-IP).
        asio::error_code literalError;
        const auto literal = asio::ip::make_address(options.server, literalError);
        if (!literalError) {
            if (literal.is_v6() && literal.to_v6().is_v4_mapped()) {
                addresses[0] = {asio::ip::make_address_v4(asio::ip::v4_mapped, literal.to_v6()), options.port};
            } else {
                addresses[literal.is_v6()] = {literal, options.port};
            }
        } else {
            udp::resolver resolver(io);
            asio::error_code error;
            const auto results = resolver.resolve(options.server, std::to_string(options.port), error);
            for (const auto& entry : results) {
                const auto address = entry.endpoint();
                auto& slot = addresses[address.address().is_v6()];
                if (!slot.port()) slot = address;
            }
        }
    }
    if (!options.serverV6.empty()) {
        const auto address = asio::ip::make_address_v6(options.serverV6);
        if (address.is_v4_mapped()) throw std::invalid_argument("Expected a native IPv6 signaling address");
        addresses[1] = {address, options.port};
    }
    if (!addresses[0].port() && !addresses[1].port()) {
        throw std::runtime_error("No signaling server address could be resolved");
    }
    return addresses;
}

} // namespace

struct SignalClient::Impl : std::enable_shared_from_this<Impl> {
    struct Probe {
        std::uint32_t seq{};
        Endpoint endpoint{};
        Clock::time_point sent{};
        bool waiting{};
    };

    struct Lane {
        udp::endpoint server;
        Probe registration;
        std::array<Probe, 2> probes{};
        Clock::time_point seen{};
    };

    Impl(asio::io_context& io, WanUdpMux& transport, SignalOptions config)
        : mux(transport), options(std::move(config)), keepalive(io), random(std::random_device{}()), seq(random()) {
        const auto addresses = resolve(io, options);
        for (unsigned i = 0; i < lanes.size(); ++i) lanes[i].server = addresses[i];
        proxy = detectTunnelProxyRisk().suspected_tun_proxy;
    }

    void updateLocalCandidates() {
        registration.count = 0;
        registration.globalCount = 0;
        for (const auto& endpoint : localLanInterfaces(false)) {
            const auto ip = asio::ip::make_address_v4(endpoint.address);
            const auto candidate = toSignalEndpoint({ip, mux.localPortV4()});
            if (isPrivateV4(candidate) && isLocalLanPeer(endpoint.address)) {
                registration.privateEndpoints[registration.count++] = candidate;
                if (registration.count == registration.privateEndpoints.size()) break;
            }
        }
        if (mux.localPortV6()) {
            for (const auto& interface : localGlobalIpv6Interfaces()) {
                const auto ip = asio::ip::make_address_v6(interface.address);
                registration.globalEndpoints[registration.globalCount++] = toSignalEndpoint({ip, mux.localPortV6()});
                if (registration.globalCount == registration.globalEndpoints.size()) break;
            }
        }
    }

    ~Impl() { OPENSSL_cleanse(options.key.data(), options.key.size()); }

    static unsigned family(const udp::endpoint& address) { return address.address().is_v6(); }

    Clock::time_point nextKeepalive() {
        const auto delay = std::uniform_int_distribution<int>(13500, 16500)(random);
        return Clock::now() + std::chrono::milliseconds(delay);
    }

    void schedule() {
        keepalive.expires_at(nextKeepalive());
        keepalive.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            if (error) return;
            if (const auto self = weak.lock(); self && self->started) {
                self->announce();
                self->schedule();
            }
        });
    }

    bool send(const udp::endpoint& endpoint, Op op, std::span<const std::uint8_t> payload, Probe& request) {
        if (!endpoint.port()) return false;
        request = {++seq, {}, Clock::now(), false};
        const auto packet = encode(options.key,
            {op, 0, seq, static_cast<std::uint64_t>(std::time(nullptr)), options.fingerprint, payload});
        request.waiting = mux.send(endpoint, packet.view());
        return request.waiting;
    }

    void announce() {
        updateLocalCandidates();
        const auto payload = encodeRegistration(registration);
        for (auto& lane : lanes) send(lane.server, Op::Register, payload.view(), lane.registration);
    }

    void refresh() {
        // A new dial must wait for the server to acknowledge this source port.
        for (auto& lane : lanes) lane.seen = {};
        preClassificationRegister = {};
        announce();
        if (registration.nat != NatType::Unknown) return;
        for (auto& lane : lanes) {
            auto aux = lane.server;
            // Preserve a partially completed probe pair across refreshes.
            if (!aux.port() || (lane.probes[0].sent != Clock::time_point{} &&
                                Clock::now() - lane.probes[0].sent <= requestTimeout)) continue;
            aux.port(options.auxPort);
            send(lane.server, Op::NatProbe, {}, lane.probes[0]);
            send(aux, Op::NatProbe, {}, lane.probes[1]);
        }
    }

    bool online(const Lane& lane) const {
        return lane.seen != Clock::time_point{} && Clock::now() - lane.seen < freshness;
    }

    void classifyNat() {
        const auto& a = lanes[0].probes[0].endpoint;
        const auto& b = lanes[0].probes[1].endpoint;
        if (!a || !b) return;
        if (a != b) {
            registration.nat = NatType::Symmetric;
            int difference = static_cast<int>(b.port) - a.port;
            if (difference > 32767) difference -= 65536;
            if (difference < -32768) difference += 65536;
            const auto& announced = observed[0];
            const bool stableMain = !announced || announced == a;
            registration.stride = stableMain && a.address == b.address ? static_cast<std::int16_t>(difference) : 0;
        } else {
            const auto address = toUdpEndpoint(a).address().to_string();
            const auto local = localLanInterfaces(false);
            const bool directlyAttached = std::ranges::any_of(local, [&](const auto& item) {
                return item.address == address;
            });
            registration.nat = a.port == mux.localPortV4() && directlyAttached ? NatType::Open : NatType::Cone;
            registration.stride = 0;
        }
        // An initial ACK can arrive after the probe replies. It can establish
        // reachability for the fallback, but cannot confirm the classification.
        preClassificationRegister = lanes[0].registration;
        announce();
    }

    bool acknowledge(Probe& request, const Message& response, unsigned index) {
        if (!request.waiting || request.seq != response.seq ||
            Clock::now() - request.sent > requestTimeout) return false;
        Endpoint observed;
        if (!decodeObserved(response.payload, observed) || observed.family != (index ? 6 : 4)) return false;
        request.endpoint = observed;
        request.waiting = false;
        rtt = std::chrono::duration<double, std::milli>(Clock::now() - request.sent).count();
        return true;
    }

    void receive(const udp::endpoint& source, std::span<const std::uint8_t> bytes) {
        const auto index = family(source);
        auto& lane = lanes[index];
        if (!lane.server.port() || source.address() != lane.server.address() ||
            (source.port() != lane.server.port() && source.port() != options.auxPort)) return;
        Message response;
        if (!decode(options.key, bytes, static_cast<std::uint64_t>(std::time(nullptr)), response)) return;
        if (response.op == Op::NatProbeAck) {
            if (acknowledge(lane.probes[source.port() == options.auxPort], response, index) && !index) classifyNat();
            return;
        }
        if (source.port() != lane.server.port()) return;
        if (response.op == Op::RegisterAck) {
            if (acknowledge(lane.registration, response, index)) {
                lane.seen = Clock::now();
                observed[index] = lane.registration.endpoint;
                if (!index && registration.nat != NatType::Unknown) natAcknowledged = true;
            } else if (!index && !online(lane) && acknowledge(preClassificationRegister, response, index)) {
                lane.seen = Clock::now();
                observed[index] = preClassificationRegister.endpoint;
            }
        } else if (response.op == Op::DialErr && dialRequest.waiting && dialRequest.seq == response.seq &&
                   response.payload[0] >= 1 && response.payload[0] <= 4) {
            dialRequest.waiting = false;
            if (dialError) dialError(response.seq, static_cast<DialError>(response.payload[0]));
        } else if (response.op == Op::PunchCmd) {
            PunchCommand command;
            if (!decodeCommand(response.payload, command) || command.peer == options.fingerprint) return;
            if (dialRequest.seq == response.seq) dialRequest.waiting = false;
            if (onCommand) onCommand(command);
        } else if (response.op == Op::RelayReady) {
            RelayGrant grant;
            if (!decodeRelayGrant(response.payload, grant) || grant.peer == options.fingerprint) return;
            if (dialRequest.seq == response.seq) dialRequest.waiting = false;
            if (onRelay) onRelay(source, grant);
        }
    }

    SignalStatus snapshot() const {
        const bool v4 = online(lanes[0]);
        const bool v6 = online(lanes[1]);
        const bool missed = (lanes[0].server.port() && Clock::now() - lanes[0].registration.sent > 3s && !v4) ||
            (lanes[1].server.port() && mux.localPortV6() && Clock::now() - lanes[1].registration.sent > 3s && !v6);
        return {v4, v6, v4 ? observed[0] : Endpoint{}, v6 ? observed[1] : Endpoint{},
                registration.nat, registration.stride, rtt, !mux.isBoundToPhysicalInterface() && proxy && missed,
                lanes[0].server.port() ? v4 && natAcknowledged : v6};
    }

    WanUdpMux& mux;
    SignalOptions options;
    asio::steady_timer keepalive;
    std::mt19937 random;
    std::uint32_t seq;
    std::array<Lane, 2> lanes{};
    std::array<Endpoint, 2> observed{};
    Registration registration{};
    Probe preClassificationRegister{};
    Probe dialRequest{};
    CommandHandler onCommand;
    RelayHandler onRelay;
    DialHandler dialError;
    double rtt{};
    bool proxy{};
    bool started{};
    bool natAcknowledged{};
};

SignalClient::SignalClient(asio::io_context& io, WanUdpMux& mux, SignalOptions options)
    : impl_(std::make_shared<Impl>(io, mux, std::move(options))) {}
SignalClient::~SignalClient() = default;

void SignalClient::start() {
    if (impl_->started) return;
    impl_->started = true;
    impl_->mux.setSignalHandler([weak = std::weak_ptr(impl_)](const auto& source, auto bytes) {
        if (const auto self = weak.lock()) self->receive(source, bytes);
    });
    impl_->refresh();
    impl_->schedule();
}

void SignalClient::stop() {
    auto weak = std::weak_ptr(impl_);
    asio::dispatch(impl_->keepalive.get_executor(), [weak] {
        if (const auto self = weak.lock(); self && self->started) {
            self->started = false;
            self->keepalive.cancel();
            self->onCommand = {};
            self->onRelay = {};
            self->dialError = {};
            self->mux.setSignalHandler({});
        }
    });
}

void SignalClient::refresh() { if (impl_->started) impl_->refresh(); }
void SignalClient::reannounce() { if (impl_->started) impl_->announce(); }

bool SignalClient::dial(const signal::Target& target) {
    if (!impl_->started) return false;
    const auto& v4 = impl_->lanes[0];
    const auto& v6 = impl_->lanes[1];
    const auto payload = signal::encodeTarget(target);
    if (!payload.size) return false;
    if (impl_->online(v4)) return impl_->send(v4.server, signal::Op::Dial, payload.view(), impl_->dialRequest);
    if (impl_->online(v6)) return impl_->send(v6.server, signal::Op::Dial, payload.view(), impl_->dialRequest);
    return false;
}

bool SignalClient::requestRelay(const signal::Target& target) {
    if (!impl_->started) return false;
    const auto& v4 = impl_->lanes[0];
    const auto& v6 = impl_->lanes[1];
    const auto payload = signal::encodeTarget(target);
    if (!payload.size) return false;
    if (impl_->online(v4)) return impl_->send(v4.server, signal::Op::RelayReq, payload.view(), impl_->dialRequest);
    if (impl_->online(v6)) return impl_->send(v6.server, signal::Op::RelayReq, payload.view(), impl_->dialRequest);
    return false;
}

SignalStatus SignalClient::snapshot() const { return impl_->snapshot(); }
WanUdpMux& SignalClient::mux() const { return impl_->mux; }
void SignalClient::setCommandHandler(CommandHandler callback) { impl_->onCommand = std::move(callback); }
void SignalClient::setRelayHandler(RelayHandler callback) { impl_->onRelay = std::move(callback); }
void SignalClient::setDialErrorHandler(DialHandler callback) { impl_->dialError = std::move(callback); }

} // namespace lanremote
