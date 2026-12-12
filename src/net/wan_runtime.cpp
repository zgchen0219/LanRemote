#include "net/wan_runtime.hpp"

#include "core/session_host.hpp"
#include "net/nat_puncher.hpp"
#include "net/network_utils.hpp"
#include "net/quic_transport.hpp"
#include "net/tls_context.hpp"
#include "net/wan_udp_mux.hpp"

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <openssl/crypto.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace lanremote {
namespace {

using namespace std::chrono_literals;

SignalOptions makeSignalOptions(const TlsContext& identity, const WanConfig& config) {
    if (config.signal_host.empty() && config.signal_ipv6_host.empty()) {
        throw std::invalid_argument("Signal server address is not configured");
    }
    SignalOptions options;
    options.server = config.signal_host;
    options.serverV6 = config.signal_ipv6_host;
    options.port = config.signal_port ? config.signal_port : signal::mainPort;
    options.auxPort = config.signal_aux_port ? config.signal_aux_port : signal::auxiliaryPort;
    const auto& fp = identity.getCertFingerprintSha256();
    if (!signal::parseFingerprint(std::span(fp.data(), fp.size()), options.fingerprint)) {
        throw std::runtime_error("Invalid local certificate fingerprint");
    }
    if (!WanConfigStore::parsePskHex(config.psk_hex, options.key)) {
        throw std::invalid_argument("Invalid signaling PSK (expected 64 hex characters)");
    }
    return options;
}

} // namespace

struct WanHostRuntime::Impl {
    Impl(const TlsContext& tls, SessionHost& sessionHost)
        : identity(tls), host(sessionHost) {}

    ~Impl() { stop(); }

    void start(const WanConfig& config) {
        stop();
        SignalOptions options = makeSignalOptions(identity, config);
        {
            std::lock_guard lock(mutex);
            activeConfig = config;
            lastError.clear();
        }
        try {
            io = std::make_unique<asio::io_context>();
            work.emplace(asio::make_work_guard(*io));
            buildStackLocked(options, config.bypass_tun_proxy);
            OPENSSL_cleanse(options.key.data(), options.key.size());
            startMonitorTimer();
            thread = std::jthread([this] {
                try {
                    io->run();
                } catch (const std::exception& error) {
                    spdlog::warn("WAN host runtime loop exited: {}", error.what());
                }
            });
            std::lock_guard lock(mutex);
            running = true;
        } catch (...) {
            OPENSSL_cleanse(options.key.data(), options.key.size());
            stop();
            throw;
        }
    }

    void stop() {
        if (monitor) {
            asio::post(*io, [this] {
                if (monitor) monitor->cancel();
            });
        }
        work.reset();
        if (io) {
            io->stop();
        }
        if (thread.joinable()) {
            thread.join();
        }
        monitor.reset();
        quic.reset();
        puncher.reset();
        signal.reset();
        mux.reset();
        io.reset();
        std::lock_guard lock(mutex);
        running = false;
        cachedStatus = {};
        cachedBoundIf.clear();
    }

    void refresh() {
        if (!io) return;
        asio::post(*io, [this] {
            if (signal) signal->refresh();
        });
    }

    WanStandbyStatus status() const {
        std::lock_guard lock(mutex);
        return {running, cachedStatus, cachedBoundIf, cachedProxyRisk, lastError};
    }

private:
    void buildStackLocked(const SignalOptions& options, bool bypassTun) {
        quic.reset();
        puncher.reset();
        signal.reset();
        mux.reset();

        WanUdpMuxOptions muxOpts;
        muxOpts.bypass_tun_proxy = bypassTun;
        mux = std::make_unique<WanUdpMux>(*io, muxOpts);
        signal = std::make_unique<SignalClient>(*io, *mux, options);
        puncher = std::make_unique<NatPuncher>(*io, *mux, options.fingerprint);
        quic = std::make_unique<QuicEndpoint>(*io, *mux, identity, QuicEndpoint::Listener{
            [this](PreboundChannels channels) {
                host.acceptPreboundSession(std::move(channels));
            },
            [](const QuicEndpoint::Endpoint&) {
                return std::optional<std::string>{""};
            }
        });

        signal->setCommandHandler([this](const signal::PunchCommand& command) {
            if (!puncher || !signal) return;
            const auto nat = signal->snapshot().nat_type;
            puncher->start(command, nat, [](const PunchResult& result) {
                if (!result.ok) {
                    spdlog::debug("WAN Host punch ended: {}", NatPuncher::failureName(result.failure_reason));
                }
            });
        });
        signal->setRelayHandler([this](const WanUdpMux::Endpoint& server, const signal::RelayGrant& grant) {
            if (!mux || grant.role != 2) return;
            const auto virtualPeer = mux->registerRelayRoute(server, grant.sessionId, grant.token, grant.maxKbps);
            mux->sendRelayBind(virtualPeer);
        });
        signal->start();

        {
            std::lock_guard lock(mutex);
            cachedBoundIf = mux->boundInterface();
            cachedProxyRisk = detectTunnelProxyRisk().suspected_tun_proxy;
            cachedStatus = signal->snapshot();
        }
    }

    void startMonitorTimer() {
        monitor = std::make_unique<asio::steady_timer>(*io);
        scheduleMonitor();
    }

    void scheduleMonitor() {
        if (!monitor) return;
        monitor->expires_after(2s);
        monitor->async_wait([this](const asio::error_code& error) {
            if (error) return;
            const bool proxyRisk = detectTunnelProxyRisk().suspected_tun_proxy;
            bool needRebuild = false;
            WanConfig cfgCopy;
            {
                std::lock_guard lock(mutex);
                cfgCopy = activeConfig;
                cachedProxyRisk = proxyRisk;
                if (signal) cachedStatus = signal->snapshot();
                if (mux) cachedBoundIf = mux->boundInterface();
                if (cfgCopy.bypass_tun_proxy && mux) {
                    const auto currentPrimary = primaryPhysicalInterfaceName();
                    if (!currentPrimary.empty() && currentPrimary != mux->boundInterface()) {
                        needRebuild = true;
                    }
                }
            }
            if (needRebuild) {
                try {
                    SignalOptions options = makeSignalOptions(identity, cfgCopy);
                    spdlog::info("WAN Host detected physical interface change; rebuilding WanUdpMux");
                    buildStackLocked(options, cfgCopy.bypass_tun_proxy);
                    OPENSSL_cleanse(options.key.data(), options.key.size());
                } catch (const std::exception& problem) {
                    std::lock_guard lock(mutex);
                    lastError = problem.what();
                }
            }
            scheduleMonitor();
        });
    }

    const TlsContext& identity;
    SessionHost& host;
    mutable std::mutex mutex;
    WanConfig activeConfig;
    bool running{false};
    SignalStatus cachedStatus{};
    std::string cachedBoundIf;
    bool cachedProxyRisk{false};
    std::string lastError;
    std::unique_ptr<asio::io_context> io;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work;
    std::unique_ptr<WanUdpMux> mux;
    std::unique_ptr<SignalClient> signal;
    std::unique_ptr<NatPuncher> puncher;
    std::unique_ptr<QuicEndpoint> quic;
    std::unique_ptr<asio::steady_timer> monitor;
    std::jthread thread;
};

WanHostRuntime::WanHostRuntime(const TlsContext& identity, SessionHost& host)
    : impl_(std::make_unique<Impl>(identity, host)) {}
WanHostRuntime::~WanHostRuntime() = default;

void WanHostRuntime::start(const WanConfig& config) { impl_->start(config); }
void WanHostRuntime::stop() { impl_->stop(); }
void WanHostRuntime::refresh() { impl_->refresh(); }
WanStandbyStatus WanHostRuntime::status() const { return impl_->status(); }

struct WanDialContext::Impl {
    Impl(const TlsContext& identity, const WanConfig& config)
        : work(asio::make_work_guard(io)) {
        SignalOptions options = makeSignalOptions(identity, config);
        try {
            WanUdpMuxOptions muxOpts;
            muxOpts.bypass_tun_proxy = config.bypass_tun_proxy;
            mux = std::make_unique<WanUdpMux>(io, muxOpts);
            signal = std::make_unique<SignalClient>(io, *mux, options);
            puncher = std::make_unique<NatPuncher>(io, *mux, options.fingerprint);
            quic = std::make_unique<QuicEndpoint>(io, *mux, identity);
            OPENSSL_cleanse(options.key.data(), options.key.size());
            thread = std::jthread([this] {
                try {
                    io.run();
                } catch (const std::exception& error) {
                    spdlog::warn("WAN dial loop exited: {}", error.what());
                }
            });
        } catch (...) {
            OPENSSL_cleanse(options.key.data(), options.key.size());
            shutdown();
            throw;
        }
    }

    ~Impl() { shutdown(); }

    void shutdown() {
        work.reset();
        io.stop();
        if (thread.joinable()) {
            thread.join();
        }
        quic.reset();
        puncher.reset();
        signal.reset();
        mux.reset();
    }

    asio::io_context io;
    std::optional<asio::executor_work_guard<asio::io_context::executor_type>> work;
    std::unique_ptr<WanUdpMux> mux;
    std::unique_ptr<SignalClient> signal;
    std::unique_ptr<NatPuncher> puncher;
    std::unique_ptr<QuicEndpoint> quic;
    std::jthread thread;
};

WanDialContext::WanDialContext(const TlsContext& identity, const WanConfig& config)
    : impl_(std::make_unique<Impl>(identity, config)) {}
WanDialContext::~WanDialContext() = default;

ConnectionArbiter::WanConnect WanDialContext::connector() {
    return ConnectionArbiter::signaledQuic(impl_->io, *impl_->signal, *impl_->puncher, *impl_->quic);
}

void WanDialContext::stopSignaling() {
    impl_->signal->stop();
}

std::string WanDialContext::boundInterface() const {
    return impl_->mux ? impl_->mux->boundInterface() : std::string{};
}

} // namespace lanremote
