#include "net/nat_puncher.hpp"

#include "net/network_utils.hpp"

#include <asio/steady_timer.hpp>
#include <algorithm>
#include <chrono>
#include <utility>

namespace lanremote {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using namespace signal;

constexpr auto punchDuration = 2s;
constexpr auto roundInterval = 50ms;
constexpr auto predictionInterval = 5ms;
constexpr unsigned maxPredictions = 16;
constexpr unsigned maxPeerReflexive = 4;
} // namespace

struct NatPuncher::Impl : std::enable_shared_from_this<Impl> {
    struct Candidate {
        WanUdpMux::Endpoint endpoint;
        Clock::time_point firstSent;
    };

    Impl(asio::io_context& io, WanUdpMux& transport, Fingerprint identity)
        : mux(transport), timer(io), fingerprint(identity) {}

    bool usable(const WanUdpMux::Endpoint& endpoint) const {
        const auto address = endpoint.address();
        return endpoint.port() && !address.is_unspecified() && !address.is_multicast() &&
            (address.is_v4() || (mux.localPortV6() && !address.to_v6().is_v4_mapped()));
    }

    void addCandidate(const Endpoint& address) {
        const auto endpoint = toUdpEndpoint(address);
        const auto active = std::span(candidates).first(count);
        if (std::ranges::find(active, endpoint, &Candidate::endpoint) == active.end()) {
            candidates[count++] = {endpoint, {}};
        }
    }

    bool start(const PunchCommand& requested, NatType localNat, ResultHandler callback) {
        const auto now = Clock::now();
        const auto remembered = std::span(recentNonces).first(std::min(recentCursor, recentNonces.size()));
        if (now < deadline || std::ranges::find(remembered, requested.nonce) != remembered.end() ||
            requested.count > requested.endpoints.size() || !callback) return false;
        recentNonces[recentCursor++ % recentNonces.size()] = requested.nonce;
        command = requested;
        count = 0;
        Endpoint publicV4;
        for (const auto& candidate : std::span(command.endpoints).first(command.count)) {
            if (!candidate) continue;
            const auto endpoint = toUdpEndpoint(candidate);
            if (!usable(endpoint)) continue;
            if (isPrivateV4(candidate) && !isLocalLanPeer(endpoint.address().to_string())) continue;
            addCandidate(candidate);
            if (candidate.family == 4 && !isPrivateV4(candidate) && !publicV4) publicV4 = candidate;
        }
        directCount = count;
        if ((localNat == NatType::Cone || localNat == NatType::Open) &&
            command.nat == NatType::Symmetric && command.stride && publicV4) {
            for (unsigned k = 1; k <= maxPredictions; ++k) {
                const int guess = publicV4.port + static_cast<int>(k) * command.stride;
                if (guess <= 0 || guess > 65535) break;
                auto predicted = publicV4;
                predicted.port = static_cast<std::uint16_t>(guess);
                addCandidate(predicted);
            }
        }
        predictionEnd = count;
        symmetricPair = localNat == NatType::Symmetric && command.nat == NatType::Symmetric;
        ping = encodePunch(pingMagic, command.nonce, fingerprint, command.peer);
        pong = encodePunch(pongMagic, command.nonce, fingerprint, command.peer);
        result = std::move(callback);
        deadline = now + punchDuration;
        nextRound = now;
        nextPrediction = directCount < predictionEnd ? now : Clock::time_point::max();
        prediction = directCount;
        tick();
        return true;
    }

    void sendProbe(Candidate& candidate, Clock::time_point now) {
        if (mux.send(candidate.endpoint, ping) && candidate.firstSent == Clock::time_point{}) {
            candidate.firstSent = now;
        }
    }

    void tick() {
        const auto now = Clock::now();
        if (now >= deadline) {
            if (result) finish({false, 0, {}, 0, symmetricPair ? PunchFailure::SymmetricNatBlocked : PunchFailure::Timeout});
            return;
        }
        if (now >= nextRound) {
            const auto active = std::span(candidates).first(count);
            for (auto& candidate : active.first(directCount)) sendProbe(candidate, now);
            for (auto& candidate : active.subspan(predictionEnd)) sendProbe(candidate, now);
            nextRound = now + roundInterval;
        }
        if (now >= nextPrediction) {
            sendProbe(candidates[prediction++], now);
            if (prediction == predictionEnd) {
                prediction = directCount;
                nextPrediction = now + roundInterval;
            } else {
                nextPrediction = now + predictionInterval;
            }
        }
        timer.expires_at(std::min({deadline, nextRound, nextPrediction}));
        timer.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            if (!error) {
                if (const auto self = weak.lock()) self->tick();
            }
        });
    }

    void receive(const WanUdpMux::Endpoint& source, std::span<const std::uint8_t> packet) {
        const auto now = Clock::now();
        if (now >= deadline || !authenticatePunch(packet, command.nonce, command.peer, fingerprint)) return;
        const auto active = std::span(candidates).first(count);
        const auto match = std::ranges::find(active, source, &Candidate::endpoint);
        if (packet[0] == pingMagic) {
            if (match == active.end()) {
                if (!usable(source) || count - predictionEnd == maxPeerReflexive) return;
                auto& learned = candidates[count++];
                learned = {source, {}};
                mux.send(source, pong);
                sendProbe(learned, now);
                return;
            }
            mux.send(source, pong);
        } else if (result && match != active.end() && match->firstSent != Clock::time_point{}) {
            const auto rtt = std::chrono::duration<double, std::milli>(now - match->firstSent).count();
            // Continue answering the peer's pings, but end our probing once selected.
            timer.cancel();
            finish({true, static_cast<std::uint8_t>(source.address().is_v6() ? 6 : 4), source, rtt, PunchFailure::None});
        }
    }

    void finish(PunchResult outcome) {
        auto callback = std::exchange(result, {});
        if (callback) callback(std::move(outcome));
    }

    WanUdpMux& mux;
    asio::steady_timer timer;
    Fingerprint fingerprint;
    std::array<Nonce, 8> recentNonces{};
    std::size_t recentCursor{};
    PunchCommand command{};
    PunchPacket ping{};
    PunchPacket pong{};
    std::array<Candidate, PunchCommand{}.endpoints.size() + maxPredictions + maxPeerReflexive> candidates{};
    unsigned count{};
    unsigned directCount{};
    unsigned prediction{};
    unsigned predictionEnd{};
    bool symmetricPair{};
    Clock::time_point deadline{};
    Clock::time_point nextRound{};
    Clock::time_point nextPrediction{};
    ResultHandler result;
};

NatPuncher::NatPuncher(asio::io_context& io, WanUdpMux& mux, Fingerprint fingerprint)
    : impl_(std::make_shared<Impl>(io, mux, fingerprint)) {
    mux.setPunchHandler([weak = std::weak_ptr(impl_)](const auto& source, auto packet) {
        if (const auto self = weak.lock()) self->receive(source, packet);
    });
}

NatPuncher::~NatPuncher() = default;

bool NatPuncher::start(const signal::PunchCommand& command, signal::NatType localNat, ResultHandler handler) {
    return impl_->start(command, localNat, std::move(handler));
}

void NatPuncher::cancel() {
    impl_->timer.cancel();
    impl_->deadline = {};
    impl_->finish({false, 0, {}, 0, PunchFailure::Cancelled});
}

PunchFailure NatPuncher::dialFailure(signal::DialError error) {
    switch (error) {
    case signal::DialError::TargetOffline: return PunchFailure::TargetOffline;
    case signal::DialError::AmbiguousId: return PunchFailure::AmbiguousId;
    case signal::DialError::RelayDisabled: return PunchFailure::RelayDisabled;
    case signal::DialError::RelayBusy: return PunchFailure::RelayBusy;
    }
    return PunchFailure::TargetOffline;
}

const char* NatPuncher::failureName(PunchFailure failure) {
    switch (failure) {
    case PunchFailure::None: return "None";
    case PunchFailure::TargetOffline: return "TargetOffline";
    case PunchFailure::SignalUnreachable: return "SignalUnreachable";
    case PunchFailure::SymmetricNatBlocked: return "SymmetricNatBlocked";
    case PunchFailure::Timeout: return "Timeout";
    case PunchFailure::Cancelled: return "Cancelled";
    case PunchFailure::AmbiguousId: return "AmbiguousId";
    case PunchFailure::RelayDisabled: return "RelayDisabled";
    case PunchFailure::RelayBusy: return "RelayBusy";
    }
    return "Unknown";
}
} // namespace lanremote
