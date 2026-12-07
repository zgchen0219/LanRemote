#include "signal_server.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/epoll.h>
#endif
#include <openssl/crypto.h>

namespace lanremote::signal {
namespace {

constexpr auto ttlMs = 60000u;
constexpr auto globalRate = 200u;
constexpr auto sourceRate = 20u;

std::uint64_t monotonicMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000 + static_cast<unsigned>(ts.tv_nsec) / 1000000;
}

Endpoint fromSockaddr(const sockaddr_storage& source) {
    Endpoint result;
    if (source.ss_family == AF_INET) {
        const auto& address = reinterpret_cast<const sockaddr_in&>(source);
        result.family = 4;
        result.port = ntohs(address.sin_port);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&address.sin_addr);
        std::copy_n(bytes, 4, result.address.begin());
    } else if (source.ss_family == AF_INET6) {
        const auto& address = reinterpret_cast<const sockaddr_in6&>(source);
        result.family = 6;
        result.port = ntohs(address.sin6_port);
        std::ranges::copy(address.sin6_addr.s6_addr, result.address.begin());
    }
    return result;
}

void sendReply(int fd, const SignalServer::Reply& reply) {
    if (fd < 0) return;
    if (reply.destination.family == 4) {
        sockaddr_in destination{};
        destination.sin_family = AF_INET;
        destination.sin_port = htons(reply.destination.port);
        auto* bytes = reinterpret_cast<std::uint8_t*>(&destination.sin_addr);
        std::copy_n(reply.destination.address.begin(), 4, bytes);
        sendto(fd, reply.data.bytes.data(), reply.data.size, 0,
               reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
    } else {
        sockaddr_in6 destination{};
        destination.sin6_family = AF_INET6;
        destination.sin6_port = htons(reply.destination.port);
        std::ranges::copy(reply.destination.address, destination.sin6_addr.s6_addr);
        sendto(fd, reply.data.bytes.data(), reply.data.size, 0,
               reinterpret_cast<const sockaddr*>(&destination), sizeof(destination));
    }
}

int listenUdp(bool v6, const char* bindAddress, std::uint16_t& port) {
    const int family = v6 ? AF_INET6 : AF_INET;
    const int fd = socket(family, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        return -1;
    }
    int status = -1;
    if (v6) {
        constexpr int enabled = 1;
        sockaddr_in6 address{};
        address.sin6_family = AF_INET6;
        address.sin6_port = htons(port);
        if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled)) == 0 &&
            inet_pton(family, bindAddress, &address.sin6_addr) == 1) {
            status = bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }
    } else {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        if (inet_pton(family, bindAddress, &address.sin_addr) == 1) {
            status = bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
        }
    }
    if (status != 0) {
        close(fd);
        return -1;
    }
    sockaddr_storage local{};
    socklen_t size = sizeof(local);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &size) != 0) {
        close(fd);
        return -1;
    }
    port = fromSockaddr(local).port;
    return fd;
}

bool randomNonce(int fd, Nonce& nonce) {
    std::size_t filled = 0;
    while (filled < nonce.size()) {
        const auto n = read(fd, nonce.data() + filled, nonce.size() - filled);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        filled += static_cast<std::size_t>(n);
    }
    return true;
}

unsigned familyIndex(const Endpoint& address) { return address.family == 6 ? 1 : 0; }

} // namespace

SignalServer::SignalServer(const Key& key) : key_(key) {}

SignalServer::~SignalServer() {
    for (const auto fd : sockets_) {
        if (fd >= 0) close(fd);
    }
    if (poller_ >= 0) close(poller_);
    if (random_ >= 0) close(random_);
    OPENSSL_cleanse(key_.data(), key_.size());
}

bool SignalServer::open(const ServerOptions& options) {
    if (random_ >= 0 || (options.port != 0 && options.port == options.auxPort)) return false;
    random_ = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (random_ < 0) return false;
    port_ = options.port;
    auxPort_ = options.auxPort;
    sockets_[0] = listenUdp(false, options.bindV4, port_);
    sockets_[1] = listenUdp(false, options.bindV4, auxPort_);
    if (sockets_[0] < 0 || sockets_[1] < 0) return false;

    sockets_[2] = listenUdp(true, options.bindV6, port_);
    sockets_[3] = listenUdp(true, options.bindV6, auxPort_);
    if (sockets_[2] < 0 || sockets_[3] < 0) {
        if (!options.allowV4Only) return false;
        for (auto& fd : std::span(sockets_).subspan(2)) {
            if (fd >= 0) close(fd);
            fd = -1;
        }
    }
#if defined(__linux__)
    poller_ = epoll_create1(EPOLL_CLOEXEC);
    if (poller_ < 0) return false;
    for (unsigned lane = 0; lane < sockets_.size(); ++lane) {
        if (sockets_[lane] < 0) continue;
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u32 = lane;
        if (epoll_ctl(poller_, EPOLL_CTL_ADD, sockets_[lane], &event) != 0) return false;
    }
#endif
    return true;
}

bool SignalServer::serveOnce(int timeoutMs) {
#if defined(__linux__)
    std::array<epoll_event, 4> events{};
    const int ready = epoll_wait(poller_, events.data(), events.size(), timeoutMs);
    for (int i = 0; i < ready; ++i) drain(static_cast<int>(events[i].data.u32));
#else
    std::array<pollfd, 4> events{};
    for (unsigned i = 0; i < sockets_.size(); ++i) events[i] = {sockets_[i], POLLIN, 0};
    const int ready = poll(events.data(), events.size(), timeoutMs);
    if (ready > 0) {
        for (unsigned i = 0; i < events.size(); ++i) {
            if (events[i].revents & POLLIN) drain(static_cast<int>(i));
        }
    }
#endif
    return ready >= 0 || errno == EINTR;
}

void SignalServer::drain(int lane) {
    // Bound each drain so one busy input cannot starve the other sockets.
    for (unsigned i = 0; i < 32; ++i) {
        sockaddr_storage remote{};
        socklen_t remoteSize = sizeof(remote);
        std::array<std::uint8_t, maxDatagram + 1> packet{};
        const auto bytes = recvfrom(sockets_[lane], packet.data(), packet.size(), 0,
                                    reinterpret_cast<sockaddr*>(&remote), &remoteSize);
        if (bytes < 0) return;
        const auto replies = process(fromSockaddr(remote), lane % 2 != 0, std::span(packet).first(bytes),
                                     static_cast<std::uint64_t>(std::time(nullptr)), monotonicMs());
        for (const auto& reply : replies) {
            if (reply.destination) {
                sendReply(sockets_[2 * familyIndex(reply.destination) + reply.auxiliary], reply);
            }
        }
    }
}

bool SignalServer::Mapping::active(std::uint64_t now) const {
    return endpoint && now - seen < ttlMs;
}

bool SignalServer::PeerSlot::active(std::uint64_t now) const {
    return observations[0].active(now) || observations[1].active(now);
}

std::uint64_t SignalServer::PeerSlot::lastSeen() const {
    return std::max(observations[0].seen, observations[1].seen);
}

bool SignalServer::PeerSlot::acceptSequence(const Message& message) {
    for (const auto& item : recent) {
        if (item.timestamp == message.timestamp && item.sequence == message.seq) return false;
    }
    recent[next++ % recent.size()] = {message.timestamp, message.seq};
    return true;
}

void SignalServer::Bucket::refill(std::uint64_t now, unsigned rate) {
    const auto elapsed = std::min<std::uint64_t>(now - updated, 1000);
    tokens = std::min(rate * 1000, tokens + static_cast<unsigned>(elapsed) * rate);
    updated = now;
}

bool SignalServer::allow(const Endpoint& source, std::uint64_t now) {
    global_.refill(now, globalRate);
    if (global_.tokens < 1000) return false;
    auto address = source;
    address.port = 0;
    auto* replacement = &sources_.front();
    for (auto& slot : sources_) {
        if (slot.address == address) {
            slot.bucket.refill(now, sourceRate);
            if (slot.bucket.tokens < 1000) return false;
            slot.bucket.tokens -= 1000;
            global_.tokens -= 1000;
            return true;
        }
        if (replacement->address.family != 0 &&
            (slot.address.family == 0 || slot.bucket.updated < replacement->bucket.updated)) {
            replacement = &slot;
        }
    }
    *replacement = {address, {(sourceRate - 1) * 1000, now}};
    global_.tokens -= 1000;
    return true;
}

SignalServer::PeerSlot* SignalServer::find(const Fingerprint& fingerprint, std::uint64_t now) {
    const auto slot = std::ranges::find_if(peers_, [&](const auto& item) {
        return item.fingerprint == fingerprint && item.active(now);
    });
    return slot == peers_.end() ? nullptr : &*slot;
}

SignalServer::PeerSlot& SignalServer::create(const Fingerprint& fingerprint, std::uint64_t now) {
    auto slot = std::ranges::find_if(peers_, [&](const auto& item) { return !item.active(now); });
    if (slot == peers_.end()) slot = std::ranges::min_element(peers_, {}, &PeerSlot::lastSeen);
    *slot = {};
    slot->fingerprint = fingerprint;
    return *slot;
}

std::size_t SignalServer::peerCount(std::uint64_t now) const {
    return static_cast<std::size_t>(std::ranges::count_if(peers_, [&](const auto& item) { return item.active(now); }));
}

std::array<SignalServer::Reply, 2> SignalServer::process(const Endpoint& source, bool auxiliary,
        std::span<const std::uint8_t> packet, std::uint64_t now, std::uint64_t mono) {
    std::array<Reply, 2> replies{};
    Message message;
    if (!source || !allow(source, mono) || !decode(key_, packet, now, message)) return replies;
    const auto makeReply = [&](const Endpoint& destination, Op op, const Datagram& payload, bool aux = false) {
        return Reply{destination, encode(key_, {op, 0, message.seq, now, {}, payload.view()}), aux};
    };
    if (message.op == Op::NatProbe &&
        std::ranges::all_of(message.payload, [](auto byte) { return byte == 0; })) {
        replies[0] = makeReply(source, Op::NatProbeAck, encodeObserved(source), auxiliary);
        return replies;
    }
    if (auxiliary) return replies;

    auto* peer = find(message.sender, mono);
    const auto family = familyIndex(source);
    if (message.op == Op::Register) {
        Registration registration;
        if (!decodeRegistration(message.payload, registration)) return replies;
        if (!peer) peer = &create(message.sender, mono);
        if (!peer->acceptSequence(message)) return replies;
        peer->observations[family] = {source, mono};
        peer->registration = registration;
        replies[0] = makeReply(source, Op::RegisterAck, encodeObserved(source));
        return replies;
    }

    Target target;
    if (message.op != Op::Dial || !peer || !peer->observations[family].active(mono) ||
        peer->observations[family].endpoint != source || !decodeTarget(message.payload, target) ||
        !peer->acceptSequence(message)) return replies;
    PeerSlot* opponent = nullptr;
    if (target.kind == Target::Kind::Full) {
        opponent = find(target.fingerprint, mono);
    } else {
        for (auto& slot : peers_) {
            if (!slot.active(mono) || shortId(slot.fingerprint) != target.shortId) continue;
            if (opponent) {
                const Datagram reason{{static_cast<std::uint8_t>(DialError::AmbiguousId)}, 1};
                replies[0] = makeReply(source, Op::DialErr, reason);
                return replies;
            }
            opponent = &slot;
        }
    }
    if (!opponent || opponent == peer) {
        const Datagram reason{{static_cast<std::uint8_t>(DialError::TargetOffline)}, 1};
        replies[0] = makeReply(source, Op::DialErr, reason);
        return replies;
    }
    Nonce nonce;
    if (!randomNonce(random_, nonce)) return replies;
    const auto commandFor = [&](const PeerSlot& partner) {
        PunchCommand command{nonce, partner.fingerprint, partner.registration.nat, partner.registration.stride};
        const auto add = [&](const Endpoint& candidate) {
            const auto current = std::span(command.endpoints).first(command.count);
            if (std::ranges::find(current, candidate) == current.end()) {
                command.endpoints[command.count++] = candidate;
            }
        };
        const auto& measuredV6 = partner.observations[1];
        if (measuredV6.active(mono)) add(measuredV6.endpoint);
        for (const auto& candidate : std::span(partner.registration.globalEndpoints).first(partner.registration.globalCount)) {
            add(candidate);
        }
        const auto& measuredV4 = partner.observations[0];
        if (measuredV4.active(mono)) add(measuredV4.endpoint);
        for (const auto& candidate : std::span(partner.registration.privateEndpoints).first(partner.registration.count)) {
            add(candidate);
        }
        return encodeCommand(command);
    };
    const auto& other = opponent->observations[family].active(mono) ? opponent->observations[family]
                                                                   : opponent->observations[1 - family];
    replies[0] = makeReply(source, Op::PunchCmd, commandFor(*opponent));
    replies[1] = makeReply(other.endpoint, Op::PunchCmd, commandFor(*peer));
    return replies;
}

} // namespace lanremote::signal
