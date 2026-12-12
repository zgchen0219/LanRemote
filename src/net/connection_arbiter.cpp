#include "net/connection_arbiter.hpp"

#include "core/session_viewer.hpp"
#include "net/nat_puncher.hpp"
#include "net/network_utils.hpp"
#include "net/quic_transport.hpp"
#include "net/signal_client.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"

#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

std::string fingerprintHex(const signal::Fingerprint& fingerprint) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(64);
    for (const auto byte : fingerprint) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 15]);
    }
    return result;
}

class WanAttempt : public std::enable_shared_from_this<WanAttempt> {
public:
    WanAttempt(asio::io_context& io, SignalClient& signal, NatPuncher& puncher, QuicEndpoint& endpoint,
               const ConnectionTarget& target, std::stop_token stop)
        : timer_(io), client_(signal), puncher_(puncher), endpoint_(endpoint), stop_(stop) {
        if (!target.expectedFingerprint.empty()) {
            const auto expected = normalizeFingerprint(target.expectedFingerprint);
            if (!signal::parseFingerprint(expected, target_.fingerprint)) throw std::invalid_argument("Invalid WAN fingerprint");
            target_.kind = signal::Target::Kind::Full;
        } else {
            if (!signal::parseShortId(target.shortId, target_.shortId)) throw std::invalid_argument("Invalid WAN device ID");
            target_.kind = signal::Target::Kind::Short;
        }
    }

    void start() {
        if (expired()) return;
        started_ = true;
        client_.setCommandHandler([weak = weak_from_this()](const auto& command) {
            if (const auto self = weak.lock()) self->command(command);
        });
        client_.setRelayHandler([weak = weak_from_this()](const auto& server, const auto& grant) {
            if (const auto self = weak.lock()) self->relayReady(server, grant);
        });
        client_.setDialErrorHandler([weak = weak_from_this()](auto, auto reason) {
            if (const auto self = weak.lock()) self->finish({}, NatPuncher::failureName(NatPuncher::dialFailure(reason)));
        });
        client_.start();
        dial();
    }

    void release(bool cancelled) {
        if (!started_) return;
        timer_.cancel();
        client_.setCommandHandler({});
        client_.setRelayHandler({});
        client_.setDialErrorHandler({});
        if (cancelled) {
            if (cancelQuic_) cancelQuic_();
            if (ownsPunch_) puncher_.cancel();
            if (relayVirtualPeer_) {
                client_.mux().unregisterRelayRoute(*relayVirtualPeer_);
                relayVirtualPeer_.reset();
            }
        }
    }

    PreboundChannels wait(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_until(lock, stop, startedAt_ + 12s, [&] { return done_; }) || stop.stop_requested()) {
            result_.cancel();
            done_ = true;
            throw std::runtime_error(stop.stop_requested() ? "WAN attempt cancelled" : "WAN handshake timed out");
        }
        if (!result_.control) throw std::runtime_error(failure_);
        return std::move(result_);
    }

private:
    bool expired() const {
        return stop_.stop_requested() || Clock::now() - startedAt_ >= 12s;
    }

    void scheduleDial(std::chrono::milliseconds delay) {
        timer_.expires_after(delay);
        timer_.async_wait([weak = weak_from_this()](const asio::error_code& error) {
            if (!error) {
                if (const auto self = weak.lock()) self->dial();
            }
        });
    }

    void dial() {
        if (expired() || ownsPunch_) return;
        if (awaitingReply_) {
            awaitingReply_ = false;
            retried_ = true;
            client_.refresh();
        }
        const auto status = client_.snapshot();
        const auto elapsed = Clock::now() - startedAt_;
        if ((status.v4_online || status.v6_online) &&
            (status.nat_registered || elapsed >= 800ms) && client_.dial(target_)) {
            if (!retried_) {
                awaitingReply_ = true;
                scheduleDial(2s);
            }
            return;
        }
        if (status.suspected_proxy_interference) {
            finish({}, "ProxyInterference");
            return;
        }
        if (!retried_ && elapsed >= 4s && !status.v4_online && !status.v6_online) {
            finish({}, NatPuncher::failureName(PunchFailure::SignalUnreachable));
            return;
        }
        scheduleDial(50ms);
    }

    void scheduleRelayTimeout(std::chrono::milliseconds delay, bool finalAttempt) {
        timer_.expires_after(delay);
        timer_.async_wait([weak = weak_from_this(), finalAttempt](const asio::error_code& error) {
            if (!error) {
                if (const auto self = weak.lock()) {
                    if (!self->relayRequested_ || self->relayConnecting_) return;
                    if (!finalAttempt && !self->expired()) {
                        self->client_.reannounce();
                        self->client_.requestRelay(self->target_);
                        self->scheduleRelayTimeout(1700ms, true);
                        return;
                    }
                    self->finish({}, self->p2pFailure_);
                }
            }
        });
    }

    void startRelayFallback(std::string p2pReason) {
        if (expired() || relayRequested_) {
            finish({}, std::move(p2pReason));
            return;
        }
        relayRequested_ = true;
        p2pFailure_ = std::move(p2pReason);
        // Re-announce the dialing socket right before RelayReq so older servers
        // also accept the request even if a co-located host runtime sent a keepalive.
        client_.reannounce();
        if (!client_.requestRelay(target_)) {
            finish({}, p2pFailure_);
            return;
        }
        // Retry once against transient UDP loss, then preserve original P2P error against older servers.
        scheduleRelayTimeout(800ms, false);
    }

    void relayReady(const WanUdpMux::Endpoint& server, const signal::RelayGrant& grant) {
        if (expired() || !relayRequested_ || relayConnecting_ || grant.role != 1) return;
        if ((target_.kind == signal::Target::Kind::Full && target_.fingerprint != grant.peer) ||
            (target_.kind == signal::Target::Kind::Short && target_.shortId != signal::shortId(grant.peer))) return;
        timer_.cancel();
        relayConnecting_ = true;
        relayVirtualPeer_ = client_.mux().registerRelayRoute(server, grant.sessionId, grant.token, grant.maxKbps);
        client_.mux().sendRelayBind(*relayVirtualPeer_);
        const auto fingerprint = fingerprintHex(grant.peer);
        cancelQuic_ = endpoint_.connect(*relayVirtualPeer_, fingerprint,
            [weak = weak_from_this()](PreboundChannels channels, std::string error) {
                if (const auto attempt = weak.lock()) attempt->finish(std::move(channels), std::move(error));
                else channels.cancel();
            });
    }

    void command(const signal::PunchCommand& command) {
        if (expired() || ownsPunch_) return;
        if ((target_.kind == signal::Target::Kind::Full && target_.fingerprint != command.peer) ||
            (target_.kind == signal::Target::Kind::Short && target_.shortId != signal::shortId(command.peer))) return;
        timer_.cancel();
        const auto fingerprint = fingerprintHex(command.peer);
        ownsPunch_ = puncher_.start(command, client_.snapshot().nat_type,
            [weak = weak_from_this(), fingerprint](PunchResult result) {
                if (const auto self = weak.lock()) {
                    if (!result.ok) {
                        std::string reason = result.failure_reason == PunchFailure::Timeout
                            ? "WanPunchTimeout" : NatPuncher::failureName(result.failure_reason);
                        if (result.failure_reason == PunchFailure::SymmetricNatBlocked ||
                            result.failure_reason == PunchFailure::Timeout) {
                            self->startRelayFallback(std::move(reason));
                            return;
                        }
                        self->finish({}, std::move(reason));
                        return;
                    }
                    self->cancelQuic_ = self->endpoint_.connect(result.remote_endpoint, fingerprint,
                        [weak](PreboundChannels channels, std::string error) {
                            if (const auto attempt = weak.lock()) {
                                if (!channels.control && !attempt->relayRequested_ && !attempt->expired() &&
                                    error.find("authentication") == std::string::npos &&
                                    error.find("fingerprint") == std::string::npos) {
                                    attempt->startRelayFallback(std::move(error));
                                    return;
                                }
                                attempt->finish(std::move(channels), std::move(error));
                            } else {
                                channels.cancel();
                            }
                        });
                }
            });
        if (!ownsPunch_) finish({}, "WAN puncher is already busy");
    }

    void finish(PreboundChannels channels, std::string failure) {
        timer_.cancel();
        {
            std::lock_guard lock(mutex_);
            if (done_) {
                channels.cancel();
                return;
            }
            result_ = std::move(channels);
            failure_ = std::move(failure);
            done_ = true;
        }
        changed_.notify_all();
    }

    asio::steady_timer timer_;
    SignalClient& client_;
    NatPuncher& puncher_;
    QuicEndpoint& endpoint_;
    std::stop_token stop_;
    Clock::time_point startedAt_{Clock::now()};
    signal::Target target_{};
    QuicEndpoint::Cancel cancelQuic_;
    bool ownsPunch_{};
    bool started_{};
    bool awaitingReply_{};
    bool retried_{};
    bool relayRequested_{};
    bool relayConnecting_{};
    std::string p2pFailure_;
    std::optional<WanUdpMux::Endpoint> relayVirtualPeer_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    bool done_{};
    PreboundChannels result_;
    std::string failure_;
};

} // namespace

ConnectionArbiter::ConnectionArbiter(const TlsContext& identity, WanConnect wan)
    : identity_(identity), wan_(std::move(wan)) {}

ConnectionSelection ConnectionArbiter::connect(const ConnectionTarget& target, std::stop_token stop) const {
    const bool useWan = wan_ && target.allowWan && target.mode != ConnectionMode::LanOnly;
    std::vector<LanCandidate> lan;
    if (target.mode != ConnectionMode::WanOnly) {
        std::ranges::copy_if(target.lan, std::back_inserter(lan), [&](const auto& address) {
            return address.port && !address.host.empty() &&
                (!useWan || address.discovered || isLocalLanPeer(address.host));
        });
    }
    if (lan.empty() && !useWan) throw std::invalid_argument("No eligible LAN or WAN path");

    std::mutex mutex;
    std::condition_variable_any changed;
    std::atomic<bool> winnerClaimed{};
    std::stop_source cancelLan, cancelWan;
    ConnectionSelection winner;
    std::string lanFailure, wanFailure;
    unsigned pending = static_cast<unsigned>(!lan.empty()) + static_cast<unsigned>(useWan);
    const std::stop_callback cancel(stop, [&] {
        cancelLan.request_stop();
        cancelWan.request_stop();
        changed.notify_all();
    });

    const auto complete = [&](ConnectionSelection selection, std::string error,
                              std::string& failure, std::stop_source& loser) {
        bool unclaimed = false;
        if (selection.channels.control && !stop.stop_requested() &&
            winnerClaimed.compare_exchange_strong(unclaimed, true)) {
            loser.request_stop();
            std::lock_guard lock(mutex);
            winner = std::move(selection);
            --pending;
        } else {
            selection.channels.cancel();
            std::lock_guard lock(mutex);
            if (!error.empty()) failure = std::move(error);
            --pending;
        }
        changed.notify_all();
    };

    std::jthread lanWorker;
    std::jthread wanWorker;
    try {
        if (!lan.empty()) {
            lanWorker = std::jthread([&] {
                const auto token = cancelLan.get_token();
                std::string error;
                for (const auto& candidate : lan) {
                    if (token.stop_requested()) break;
                    try {
                        TlsClient client(identity_);
                        std::shared_ptr<IChannel> channel = client.connect(candidate.host, candidate.port,
                                                                           target.expectedFingerprint, token);
                        complete({{std::move(channel), {}, {}}, candidate}, {}, lanFailure, cancelWan);
                        return;
                    } catch (const std::exception& problem) {
                        error = problem.what();
                    }
                }
                complete({}, std::move(error), lanFailure, cancelWan);
            });
        }
        if (useWan) {
            wanWorker = std::jthread([&] {
                const auto token = cancelWan.get_token();
                if (!lan.empty()) {
                    std::unique_lock lock(mutex);
                    changed.wait_for(lock, token, 200ms, [&] { return winnerClaimed.load(); });
                }
                if (token.stop_requested()) {
                    complete({}, {}, wanFailure, cancelLan);
                    return;
                }
                try {
                    complete({wan_(target, token), {}}, {}, wanFailure, cancelLan);
                } catch (const std::exception& problem) {
                    complete({}, problem.what(), wanFailure, cancelLan);
                }
            });
        }
    } catch (...) {
        cancelLan.request_stop();
        cancelWan.request_stop();
        throw;
    }

    {
        std::unique_lock lock(mutex);
        changed.wait(lock, stop, [&] { return winner.channels.control || pending == 0; });
    }
    cancelLan.request_stop();
    cancelWan.request_stop();
    if (lanWorker.joinable()) lanWorker.join();
    if (wanWorker.joinable()) wanWorker.join();
    if (stop.stop_requested()) {
        winner.channels.cancel();
        throw std::runtime_error("Connection race cancelled");
    }
    if (!winner.channels.control) {
        const auto& failure = useWan && !wanFailure.empty() ? wanFailure : lanFailure;
        throw std::runtime_error(failure.empty() ? "No transport connected" : failure);
    }
    return winner;
}

void ConnectionArbiter::connectViewer(SessionViewer& viewer, ViewerOptions options, const ConnectionTarget& target,
                                      std::stop_token stop) const {
    auto selected = connect(target, stop);
    if (selected.channels.control->transportKind() == TransportKind::LanTls) {
        options.host = selected.lan.host;
        options.port = selected.lan.port;
    } else if (options.host.empty()) {
        options.host = selected.channels.control->remoteEndpoint();
    }
    options.expected_fingerprint = target.expectedFingerprint;
    viewer.connect(std::move(options), std::move(selected.channels));
}

ConnectionArbiter::WanConnect ConnectionArbiter::signaledQuic(asio::io_context& io, SignalClient& client,
                                                              NatPuncher& puncher, QuicEndpoint& quic) {
    return [&io, &client, &puncher, &quic](const ConnectionTarget& target, std::stop_token stop) {
        if (io.get_executor().running_in_this_thread()) throw std::logic_error("WAN dial on the event thread");
        auto attempt = std::make_shared<WanAttempt>(io, client, puncher, quic, target, stop);
        asio::post(io, [attempt] { attempt->start(); });
        try {
            auto result = attempt->wait(stop);
            asio::post(io, [attempt] { attempt->release(false); });
            return result;
        } catch (...) {
            asio::post(io, [attempt] { attempt->release(true); });
            throw;
        }
    };
}

} // namespace lanremote
