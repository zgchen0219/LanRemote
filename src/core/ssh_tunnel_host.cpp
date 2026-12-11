#include "core/ssh_tunnel_host.hpp"

#include "core/session_protocol.hpp"
#include "core/ssh_tunnel_stream.hpp"
#include "net/transport.hpp"

#include <asio/executor_work_guard.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <spdlog/spdlog.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace lanremote {
namespace {

using asio::ip::tcp;
using namespace std::chrono_literals;

struct LocalConnection : std::enable_shared_from_this<LocalConnection> {
    explicit LocalConnection(asio::io_context& io) : socket(io), deadline(io) {}

    std::future<bool> start(std::uint16_t port, std::chrono::milliseconds timeout) {
        auto result = ready.get_future();
        asio::post(socket.get_executor(), [self = shared_from_this(), port, timeout] {
            self->deadline.expires_after(timeout);
            self->deadline.async_wait([self](auto error) {
                if (!error) {
                    asio::error_code ignored;
                    self->socket.close(ignored);
                }
            });
            self->socket.async_connect(tcp::endpoint(asio::ip::address_v4::loopback(), port), [self](auto error) {
                self->deadline.cancel();
                self->ready.set_value(!error && self->socket.is_open());
            });
        });
        return result;
    }

    tcp::socket socket;
    asio::steady_timer deadline;
    std::promise<bool> ready;
};

} // namespace

struct SshTunnelManager::Impl {
    using Work = asio::executor_work_guard<asio::io_context::executor_type>;

    asio::io_context io;
    std::optional<Work> work;
    std::jthread thread;
    std::map<std::size_t, std::unique_ptr<ssh::TunnelStream>> active;
    std::size_t nextId{};
    std::atomic<std::size_t> activeCount{};
    std::atomic<std::size_t> reserved{};
    mutable std::mutex settings;
    SshTunnelConfig config;
};

SshTunnelManager::SshTunnelManager() : impl_(std::make_unique<Impl>()) {}
SshTunnelManager::~SshTunnelManager() { stop(); }

void SshTunnelManager::start() {
    if (impl_->thread.joinable()) return;
    impl_->io.restart();
    impl_->work.emplace(asio::make_work_guard(impl_->io));
    try {
        impl_->thread = std::jthread([state = impl_.get()] { state->io.run(); });
    } catch (...) {
        impl_->work.reset();
        throw;
    }
}

void SshTunnelManager::stop() {
    if (!impl_->thread.joinable()) return;
    asio::post(impl_->io, [state = impl_.get()] {
        while (!state->active.empty()) state->active.begin()->second->stop();
    });
    impl_->work.reset();
    impl_->thread.join();
    impl_->io.stop();
}

void SshTunnelManager::setConfig(SshTunnelConfig config) {
    if (!config.local_port) config.local_port = 22;
    std::lock_guard lock(impl_->settings);
    impl_->config = config;
}

SshTunnelConfig SshTunnelManager::config() const {
    std::lock_guard lock(impl_->settings);
    return impl_->config;
}

std::size_t SshTunnelManager::activeCount() const { return impl_->activeCount; }

bool SshTunnelManager::probeLocalSsh(std::uint16_t port, std::chrono::milliseconds timeout) {
    asio::io_context io;
    auto connection = std::make_shared<LocalConnection>(io);
    auto result = connection->start(port, timeout);
    io.run();
    return result.get();
}

std::string SshTunnelManager::admit(std::shared_ptr<IChannel> channel, std::string name,
                                    bool deliveryAcknowledgments, const std::function<bool()>& stillTrusted) {
    auto& state = *impl_;
    SshTunnelConfig settings;
    {
        std::lock_guard lock(state.settings);
        settings = state.config;
        if (!settings.enabled) return "SSH tunneling is disabled";
        if (state.reserved >= settings.max_tunnels) return "Host SSH tunnel capacity exceeded";
        ++state.reserved;
    }
    struct Reservation {
        std::atomic<std::size_t>* count;
        ~Reservation() { if (count) --*count; }
    } reservation{&state.reserved};
    auto local = std::make_shared<LocalConnection>(state.io);
    if (!local->start(settings.local_port, 3s).get()) {
        return "Host SSH service is not reachable on 127.0.0.1:" + std::to_string(settings.local_port);
    }
    if (!config().enabled) return "SSH tunneling is disabled";
    if (!stillTrusted()) return "SSH tunneling requires a trusted device";
    for (auto& ch : name) {
        if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = '?';
    }

    local->socket.set_option(tcp::no_delay(true));
    local->socket.set_option(asio::socket_base::keep_alive(true));
    if (auto tls = std::dynamic_pointer_cast<TlsConnection>(channel)) tls->setNoDelay(true);
    const auto kind = session::transportName(channel->transportKind());
    const auto fp = channel->getPeerFingerprintSha256().substr(0, 12);
    channel->sendPacket(makeJsonPacket(MsgType::AuthResult, 0,
        {{"ok", true}, {"transport_mode", kind}, {"ssh_port", settings.local_port},
         {"app_version", LANREMOTE_VERSION}, {"ssh_delivery_ack", deliveryAcknowledgments}}));
    asio::post(state.io, [&state, channel = std::move(channel), local = std::move(local),
                          name = std::move(name), kind, fp, deliveryAcknowledgments] {
        const auto id = ++state.nextId;
        bool registered = false;
        try {
            auto stream = std::make_unique<ssh::TunnelStream>(state.io, channel,
                local->socket.native_handle(), local->socket.native_handle(), true, deliveryAcknowledgments,
                [&state, id, name, fp, kind](std::string error) {
                    if (!error.empty()) spdlog::debug("[SSH Tunnel] fp={} transport={} error={}", fp, kind, error);
                    --state.reserved;
                    const auto remaining = --state.activeCount;
                    spdlog::info("[SSH Tunnel] closed peer={} fp={} transport={} active={}", name, fp, kind, remaining);
                    state.active.erase(id);
                });
            auto it = state.active.emplace(id, std::move(stream)).first;
            registered = true;
            const auto count = ++state.activeCount;
            spdlog::info("[SSH Tunnel] opened peer={} fp={} transport={} active={}", name, fp, kind, count);
            it->second->start();
        } catch (const std::exception&) {
            // Once registered, start() releases the slot on failure.
            if (!registered) --state.reserved;
            channel->cancel();
        }
    });
    reservation.count = nullptr;
    return {};
}

} // namespace lanremote
