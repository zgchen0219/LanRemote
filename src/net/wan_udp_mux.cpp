#include "net/wan_udp_mux.hpp"

#include "net/network_utils.hpp"

#include <asio/ip/v6_only.hpp>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <net/if.h>
#include <openssl/crypto.h>
#include <sys/socket.h>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>

namespace lanremote {
using asio::ip::udp;

namespace {

void setUdpBufferSizes(udp::socket& socket) {
    constexpr int bytes = 2 * 1024 * 1024;
    asio::error_code ignored;
    socket.set_option(asio::socket_base::receive_buffer_size(bytes), ignored);
    socket.set_option(asio::socket_base::send_buffer_size(bytes), ignored);
}

bool bindSocketToInterface(int fd, bool ipv6, const std::string& ifname) {
    if (ifname.empty()) return false;
#if defined(__APPLE__)
    const unsigned int ifindex = ::if_nametoindex(ifname.c_str());
    if (ifindex == 0) {
        spdlog::debug("WanUdpMux: physical interface '{}' not found for {} bind; falling back to unbound socket",
                      ifname, ipv6 ? "IPv6" : "IPv4");
        return false;
    }
    const int level = ipv6 ? IPPROTO_IPV6 : IPPROTO_IP;
    const int opt = ipv6 ? IPV6_BOUND_IF : IP_BOUND_IF;
    if (::setsockopt(fd, level, opt, &ifindex, sizeof(ifindex)) != 0) {
        spdlog::debug("WanUdpMux: {} direct-bind to '{}' failed (errno={}); falling back to unbound socket",
                      ipv6 ? "IPv6" : "IPv4", ifname, errno);
        return false;
    }
    return true;
#elif defined(__linux__)
    if (ifname.size() >= IFNAMSIZ) {
        spdlog::debug("WanUdpMux: interface name '{}' exceeds IFNAMSIZ; falling back to unbound socket", ifname);
        return false;
    }
    if (::setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, ifname.c_str(),
                     static_cast<socklen_t>(ifname.size() + 1)) != 0) {
        spdlog::debug("WanUdpMux: SO_BINDTODEVICE '{}' failed for {} (errno={}); falling back to unbound socket",
                      ifname, ipv6 ? "IPv6" : "IPv4", errno);
        return false;
    }
    return true;
#else
    (void)fd;
    (void)ipv6;
    return false;
#endif
}

} // namespace

signal::Endpoint toSignalEndpoint(const udp::endpoint& endpoint) {
    signal::Endpoint result;
    if (endpoint.address().is_v4()) {
        result.family = 4;
        std::ranges::copy(endpoint.address().to_v4().to_bytes(), result.address.begin());
    } else {
        result.family = 6;
        result.address = endpoint.address().to_v6().to_bytes();
    }
    result.port = endpoint.port();
    return result;
}

udp::endpoint toUdpEndpoint(const signal::Endpoint& endpoint) {
    if (endpoint.family == 6) {
        return {asio::ip::address_v6(endpoint.address), endpoint.port};
    }
    asio::ip::address_v4::bytes_type bytes;
    std::copy_n(endpoint.address.begin(), bytes.size(), bytes.begin());
    return {asio::ip::address_v4(bytes), endpoint.port};
}

asio::error_code detail::bindWanIpv6(udp::socket& socket, asio::ip::address_v6 address,
                                   std::uint16_t preferredPort, bool ephemeral) {
    asio::error_code error;
    socket.bind({address, preferredPort}, error);
    if (ephemeral && error == asio::error::address_in_use) {
        socket.bind({address, 0}, error);
    }
    return error;
}

struct WanUdpMux::Impl : std::enable_shared_from_this<Impl> {
    struct Lane {
        explicit Lane(asio::io_context& io) : socket(io) {}
        udp::socket socket;
        std::array<std::uint8_t, 65536> buffer{};
        Endpoint source;
        std::uint16_t port{};
    };

    Impl(asio::io_context& io, const WanUdpMuxOptions& options)
        : v4(io), v6(io) {
        std::string targetIf;
        if (options.bypass_tun_proxy && !options.bind_v4.is_loopback() && !options.bind_v6.is_loopback()) {
            targetIf = options.bind_interface.empty() ? primaryPhysicalInterfaceName() : options.bind_interface;
        }

        v4.socket.open(udp::v4());
        setUdpBufferSizes(v4.socket);
        if (!targetIf.empty() && bindSocketToInterface(v4.socket.native_handle(), false, targetIf)) {
            boundIfV4 = targetIf;
        }
        v4.socket.bind({options.bind_v4, options.port});
        v4.socket.non_blocking(true);
        v4.port = v4.socket.local_endpoint().port();

        asio::error_code error;
        v6.socket.open(udp::v6(), error);
        if (!error) setUdpBufferSizes(v6.socket);
        if (!error) v6.socket.set_option(asio::ip::v6_only(true), error);
        if (!error && !targetIf.empty() && bindSocketToInterface(v6.socket.native_handle(), true, targetIf)) {
            boundIfV6 = targetIf;
        }
        if (!error) error = detail::bindWanIpv6(v6.socket, options.bind_v6, v4.port, options.port == 0);
        if (!error) v6.socket.non_blocking(true, error);
        if (!error) v6.port = v6.socket.local_endpoint(error).port();
        if (error) {
            if (error != asio::error::address_family_not_supported &&
                error != asio::error::operation_not_supported && error.value() != EADDRNOTAVAIL) {
                throw asio::system_error(error, "Bind IPv6 WAN socket");
            }
            v6.socket.close(error);
            v6.port = 0;
            boundIfV6.clear();
        }
    }

    void receive(Lane& lane) {
        lane.socket.async_wait(udp::socket::wait_read,
            [self = shared_from_this(), &lane](asio::error_code error) {
                if (error == asio::error::operation_aborted || !lane.socket.is_open()) return;
                bool receivedQuic = false;
                for (unsigned i = 0; i < 64 && !error && lane.socket.is_open(); ++i) {
                    const auto size = lane.socket.receive_from(asio::buffer(lane.buffer), lane.source, 0, error);
                    if (error) break;
                    if (!size) continue;
                    const auto bytes = std::span(lane.buffer).first(size);
                    const auto magic = bytes.front();
                    if (magic == signal::relayMagic) {
                        receivedQuic |= self->receiveRelay(lane.source, bytes);
                    } else {
                        Handler handler;
                        if (magic == signal::signalMagic) handler = self->signalHandler;
                        else if (magic == signal::pingMagic || magic == signal::pongMagic) handler = self->punchHandler;
                        else if (magic >= 0x40) {
                            handler = self->quicHandler;
                            receivedQuic |= static_cast<bool>(handler);
                        }
                        if (handler) handler(lane.source, bytes);
                    }
                }
                if (receivedQuic && self->batchComplete) self->batchComplete();
                if (lane.socket.is_open()) self->receive(lane);
            });
    }

    struct RelayRoute {
        Endpoint virtualPeer;
        Endpoint server;
        signal::RelayId sessionId{};
        signal::RelayToken token{};
        std::uint32_t maxKbps{};
        std::chrono::steady_clock::time_point lastUsed{};
    };

    void pruneRelays() {
        const auto now = std::chrono::steady_clock::now();
        std::erase_if(relayRoutes, [&](const RelayRoute& route) {
            return now - route.lastUsed > std::chrono::seconds(60);
        });
    }

    RelayRoute* findRelayByVirtual(const Endpoint& peer) {
        const auto found = std::ranges::find(relayRoutes, peer, &RelayRoute::virtualPeer);
        return found == relayRoutes.end() ? nullptr : &*found;
    }

    const RelayRoute* findRelayByVirtual(const Endpoint& peer) const {
        const auto found = std::ranges::find(relayRoutes, peer, &RelayRoute::virtualPeer);
        return found == relayRoutes.end() ? nullptr : &*found;
    }

    Endpoint registerRelay(const Endpoint& serverEndpoint, const signal::RelayId& sessionId,
                           const signal::RelayToken& token, std::uint32_t maxKbps) {
        pruneRelays();
        const auto now = std::chrono::steady_clock::now();
        for (auto& route : relayRoutes) {
            if (CRYPTO_memcmp(route.sessionId.data(), sessionId.data(), sessionId.size()) == 0) {
                route.server = serverEndpoint;
                route.token = token;
                route.maxKbps = maxKbps;
                route.lastUsed = now;
                return route.virtualPeer;
            }
        }
        if (relayRoutes.size() >= 16) {
            const auto oldest = std::ranges::min_element(relayRoutes, {}, &RelayRoute::lastUsed);
            if (oldest != relayRoutes.end()) relayRoutes.erase(oldest);
        }
        Endpoint virtualPeer;
        for (unsigned attempt = 0; attempt < 64; ++attempt) {
            const auto slot = nextRelaySlot++;
            if (nextRelaySlot > 60000) nextRelaySlot = 1;
            const auto octet = static_cast<unsigned char>(1 + (slot % 250));
            const auto port = static_cast<std::uint16_t>(10000 + (slot % 50000));
            const asio::ip::address_v4::bytes_type ip{192, 0, 2, octet};
            Endpoint candidate{asio::ip::address_v4(ip), port};
            if (!findRelayByVirtual(candidate)) {
                virtualPeer = candidate;
                break;
            }
        }
        relayRoutes.push_back({virtualPeer, serverEndpoint, sessionId, token, maxKbps, now});
        return virtualPeer;
    }

    bool receiveRelay(const Endpoint& source, std::span<const std::uint8_t> bytes) {
        if (!quicHandler || bytes.size() <= signal::relayHeaderSize ||
            bytes.size() > signal::maxRelayDatagram || bytes[signal::relayHeaderSize] < 0x40) {
            return false;
        }
        const auto id = bytes.subspan(1, 8);
        const auto token = bytes.subspan(9, 8);
        for (auto& route : relayRoutes) {
            if (route.server == source &&
                CRYPTO_memcmp(route.sessionId.data(), id.data(), route.sessionId.size()) == 0 &&
                CRYPTO_memcmp(route.token.data(), token.data(), route.token.size()) == 0) {
                route.lastUsed = std::chrono::steady_clock::now();
                quicHandler(route.virtualPeer, bytes.subspan(signal::relayHeaderSize));
                return true;
            }
        }
        return false;
    }

    bool sendViaRelay(RelayRoute& route, std::span<const std::uint8_t> payload) {
        if (payload.size() + signal::relayHeaderSize > signal::maxRelayDatagram) return false;
        std::array<std::uint8_t, signal::maxRelayDatagram> wrapped{};
        wrapped[0] = signal::relayMagic;
        std::ranges::copy(route.sessionId, wrapped.begin() + 1);
        std::ranges::copy(route.token, wrapped.begin() + 9);
        if (!payload.empty()) {
            std::copy_n(payload.begin(), payload.size(), wrapped.begin() + signal::relayHeaderSize);
        }
        route.lastUsed = std::chrono::steady_clock::now();
        const auto view = std::span(wrapped).first(signal::relayHeaderSize + payload.size());
        return route.server.address().is_v4() ? send(v4, route.server, view) : send(v6, route.server, view);
    }

    static bool send(Lane& lane, const Endpoint& peer, std::span<const std::uint8_t> packet) {
        if (!lane.socket.is_open() || !peer.port() || packet.empty()) return false;
        asio::error_code error;
        const auto sent = lane.socket.send_to(asio::buffer(packet.data(), packet.size()), peer, 0, error);
        if (error) {
            spdlog::debug("WanUdpMux: send_to {}:{} failed: {} ({})",
                          peer.address().to_string(), peer.port(), error.message(), error.value());
        }
        return !error && sent == packet.size();
    }

    Lane v4;
    Lane v6;
    std::string boundIfV4;
    std::string boundIfV6;
    Handler signalHandler;
    Handler punchHandler;
    Handler quicHandler;
    std::function<void()> batchComplete;
    std::vector<RelayRoute> relayRoutes;
    std::uint16_t nextRelaySlot{1};
};

WanUdpMux::WanUdpMux(asio::io_context& io, Options options)
    : impl_(std::make_shared<Impl>(io, options)) {
    impl_->receive(impl_->v4);
    if (impl_->v6.port) impl_->receive(impl_->v6);
}

WanUdpMux::WanUdpMux(asio::io_context& io, std::uint16_t port, asio::ip::address_v4 bindV4, asio::ip::address_v6 bindV6)
    : WanUdpMux(io, Options{port, bindV4, bindV6, false, {}}) {}

WanUdpMux::~WanUdpMux() {
    asio::error_code error;
    impl_->v4.socket.close(error);
    impl_->v6.socket.close(error);
    impl_->signalHandler = {};
    impl_->punchHandler = {};
    impl_->quicHandler = {};
}

std::uint16_t WanUdpMux::localPortV4() const { return impl_->v4.port; }
std::uint16_t WanUdpMux::localPortV6() const { return impl_->v6.port; }
std::string WanUdpMux::boundInterface() const {
    return !impl_->boundIfV4.empty() ? impl_->boundIfV4 : impl_->boundIfV6;
}
bool WanUdpMux::isBoundToPhysicalInterface() const {
    return !impl_->boundIfV4.empty() || !impl_->boundIfV6.empty();
}

bool WanUdpMux::sendV4(const Endpoint& peer, std::span<const std::uint8_t> packet) {
    return peer.address().is_v4() && Impl::send(impl_->v4, peer, packet);
}
bool WanUdpMux::sendV6(const Endpoint& peer, std::span<const std::uint8_t> packet) {
    return peer.address().is_v6() && !peer.address().to_v6().is_v4_mapped() && Impl::send(impl_->v6, peer, packet);
}
bool WanUdpMux::send(const Endpoint& peer, std::span<const std::uint8_t> packet) {
    if (auto* route = impl_->findRelayByVirtual(peer)) {
        return impl_->sendViaRelay(*route, packet);
    }
    return peer.address().is_v4() ? sendV4(peer, packet) : sendV6(peer, packet);
}

WanUdpMux::Endpoint WanUdpMux::registerRelayRoute(const Endpoint& serverEndpoint,
                                                  const signal::RelayId& sessionId,
                                                  const signal::RelayToken& token, std::uint32_t maxKbps) {
    return impl_->registerRelay(serverEndpoint, sessionId, token, maxKbps);
}

std::uint32_t WanUdpMux::relayMaxKbps(const Endpoint& peer) const {
    const auto* route = impl_->findRelayByVirtual(peer);
    return route ? route->maxKbps : 0;
}

void WanUdpMux::unregisterRelayRoute(const Endpoint& virtualEndpoint) {
    std::erase_if(impl_->relayRoutes, [&](const auto& route) {
        return route.virtualPeer == virtualEndpoint;
    });
}

bool WanUdpMux::isRelayEndpoint(const Endpoint& peer) const {
    return impl_->findRelayByVirtual(peer) != nullptr;
}

bool WanUdpMux::sendRelayBind(const Endpoint& virtualEndpoint) {
    if (auto* route = impl_->findRelayByVirtual(virtualEndpoint)) {
        return impl_->sendViaRelay(*route, {});
    }
    return false;
}

void WanUdpMux::setSignalHandler(Handler handler) { impl_->signalHandler = std::move(handler); }
void WanUdpMux::setPunchHandler(Handler handler) { impl_->punchHandler = std::move(handler); }
void WanUdpMux::setQuicHandler(Handler handler, std::function<void()> batchComplete) {
    impl_->quicHandler = std::move(handler);
    impl_->batchComplete = std::move(batchComplete);
}

} // namespace lanremote
