#include "net/wan_udp_mux.hpp"

#include "net/network_utils.hpp"

#include <asio/ip/v6_only.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <net/if.h>
#include <sys/socket.h>
#include <utility>

#include <spdlog/spdlog.h>

namespace lanremote {
using asio::ip::udp;

namespace {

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
        if (!targetIf.empty() && bindSocketToInterface(v4.socket.native_handle(), false, targetIf)) {
            boundIfV4 = targetIf;
        }
        v4.socket.bind({options.bind_v4, options.port});
        v4.socket.non_blocking(true);
        v4.port = v4.socket.local_endpoint().port();

        asio::error_code error;
        v6.socket.open(udp::v6(), error);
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
        lane.socket.async_receive_from(asio::buffer(lane.buffer), lane.source,
            [self = shared_from_this(), &lane](const asio::error_code& error, std::size_t size) {
                if (!lane.socket.is_open()) return;
                if (!error && size) {
                    const auto bytes = std::span(lane.buffer).first(size);
                    const auto magic = bytes.front();
                    Handler handler;
                    if (magic == signal::signalMagic) handler = self->signalHandler;
                    else if (magic == signal::pingMagic || magic == signal::pongMagic) handler = self->punchHandler;
                    else if (magic >= 0x40) handler = self->quicHandler;
                    if (handler) handler(lane.source, bytes);
                }
                if (lane.socket.is_open()) self->receive(lane);
            });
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
    return peer.address().is_v4() ? sendV4(peer, packet) : sendV6(peer, packet);
}

void WanUdpMux::setSignalHandler(Handler handler) { impl_->signalHandler = std::move(handler); }
void WanUdpMux::setPunchHandler(Handler handler) { impl_->punchHandler = std::move(handler); }
void WanUdpMux::setQuicHandler(Handler handler) { impl_->quicHandler = std::move(handler); }

} // namespace lanremote
