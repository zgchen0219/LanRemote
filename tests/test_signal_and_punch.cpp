#include "net/nat_puncher.hpp"
#include "net/signal_client.hpp"
#include "signal_server.hpp"

#include <asio/steady_timer.hpp>
#include <asio/ip/v6_only.hpp>
#include <gtest/gtest.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <optional>
#include <thread>
#include <vector>

namespace lanremote {
namespace {

using namespace signal;
using namespace std::chrono_literals;
using asio::ip::udp;

Endpoint endpoint(std::string_view address, std::uint16_t port) {
    return toSignalEndpoint({asio::ip::make_address(address), port});
}

Fingerprint device(unsigned id) {
    Fingerprint fingerprint{};
    fingerprint[0] = static_cast<std::uint8_t>(id);
    fingerprint[1] = static_cast<std::uint8_t>(id >> 8);
    return fingerprint;
}

TEST(SignalProtocol, RoundTripHmacReplayAndShortIdCheck) {
    Key key{};
    key[0] = 7;
    const auto id = device(913);
    const Registration registration{NatType::Symmetric, -2, 1, {endpoint("192.168.1.25", 40000)},
                                    2, {endpoint("2001:db8::25", 40000), endpoint("2001:db8::26", 40000)}};
    const auto payload = encodeRegistration(registration);
    const auto packet = encode(key, {Op::Register, 0, 0x10203040, 1000, id, payload.view()});
    ASSERT_EQ(packet.bytes[0], signalMagic);
    ASSERT_EQ(packet.bytes[4], 0x10);
    ASSERT_EQ(packet.bytes[7], 0x40);
    EXPECT_GE(packet.size, 88u);
    EXPECT_LE(packet.size, 256u);
    std::array<unsigned char, EVP_MAX_MD_SIZE> reference{};
    unsigned referenceLength{};
    ASSERT_NE(HMAC(EVP_sha256(), key.data(), key.size(), packet.bytes.data(), packet.size - tagSize,
                   reference.data(), &referenceLength), nullptr);
    ASSERT_EQ(referenceLength, 32u);
    EXPECT_TRUE(std::ranges::equal(packet.view().last(tagSize), std::span(reference).first(tagSize)));
    Message decoded;
    ASSERT_TRUE(decode(key, packet.view(), 1060, decoded));
    EXPECT_EQ(decoded.op, Op::Register);
    EXPECT_EQ(decoded.sender, id);
    EXPECT_EQ(decoded.seq, 0x10203040u);
    Registration actual;
    ASSERT_TRUE(decodeRegistration(decoded.payload, actual));
    EXPECT_EQ(actual.nat, NatType::Symmetric);
    EXPECT_EQ(actual.stride, -2);
    EXPECT_EQ(actual.privateEndpoints[0], registration.privateEndpoints[0]);
    EXPECT_EQ(actual.globalCount, 2);
    EXPECT_EQ(actual.globalEndpoints, registration.globalEndpoints);
    EXPECT_FALSE(decode(key, packet.view(), 1061, decoded));
    EXPECT_FALSE(decode(key, packet.view(), 939, decoded));
    EXPECT_FALSE(decode(Key{}, packet.view(), 1000, decoded));
    auto changed = packet;
    changed.bytes[headerSize] ^= 1;
    EXPECT_FALSE(decode(key, changed.view(), 1000, decoded));
    changed = packet;
    ++changed.size;
    EXPECT_FALSE(decode(key, changed.view(), 1000, decoded));

    const auto display = formatId(shortId(id));
    ShortId restored;
    EXPECT_TRUE(parseShortId(std::span(display).first(12), restored));
    EXPECT_EQ(restored, shortId(id));
    auto typo = display;
    typo[11] = typo[11] == '0' ? '1' : '0';
    EXPECT_FALSE(parseShortId(std::span(typo).first(12), restored));
    const Nonce nonce{1, 2, 3};
    const auto punch = encodePunch(pongMagic, nonce, id, device(1));
    EXPECT_TRUE(authenticatePunch(punch, nonce, id, device(1)));
    EXPECT_FALSE(authenticatePunch(punch, nonce, id, device(2)));
}

TEST(SignalServer, SilentDropOnBadAuthAndStaticSlotEviction) {
    Key key{};
    key[0] = 9;
    SignalServer server(key);
    const auto ipv4 = endpoint("192.0.2.1", 42000);
    const auto ipv6 = endpoint("2001:db8::1", 42000);
    constexpr std::uint64_t wall = 1000;
    const auto payload = encodeRegistration({});
    const auto request = [&](Op op, unsigned seq, const Fingerprint& fp, const Datagram& content) {
        return encode(key, {op, 0, seq, wall, fp, content.view()});
    };
    auto badAuth = request(Op::Register, 10, device(0), payload);
    badAuth.bytes[badAuth.size - 1] ^= 1;
    EXPECT_EQ(server.process(ipv4, false, badAuth.view(), wall, 100)[0].data.size, 0u);
    const auto first = request(Op::Register, 11, device(0), payload);
    EXPECT_EQ(server.process(ipv4, false, first.view(), wall, 100)[0].destination, ipv4);
    EXPECT_EQ(server.process(ipv4, false, first.view(), wall, 100)[0].data.size, 0u);
    const auto second = request(Op::Register, 12, device(0), payload);
    EXPECT_EQ(server.process(ipv6, false, second.view(), wall, 101)[0].destination, ipv6);
    EXPECT_EQ(server.peerCount(101), 1u);

    for (unsigned i = 1; i <= SignalServer::capacity; ++i) {
        const auto packet = request(Op::Register, 12 + i, device(i), payload);
        ASSERT_TRUE(server.process(ipv4, false, packet.view(), wall, (i + 1) * 100)[0].destination);
    }
    const std::uint64_t full = (SignalServer::capacity + 1) * 100;
    EXPECT_EQ(server.peerCount(full), SignalServer::capacity);
    const auto offline = encodeTarget({Target::Kind::Full, device(0), {}});
    const auto dial = request(Op::Dial, 900, device(1), offline);
    Message reply;
    const auto response = server.process(ipv4, false, dial.view(), wall, full + 1);
    ASSERT_TRUE(decode(key, response[0].data.view(), wall, reply));
    EXPECT_EQ(reply.op, Op::DialErr);
    EXPECT_EQ(reply.payload[0], static_cast<std::uint8_t>(DialError::TargetOffline));

    auto collision = device(1);
    collision.back() = 1;
    const auto registerCollision = request(Op::Register, 901, collision, payload);
    ASSERT_TRUE(server.process(ipv6, false, registerCollision.view(), wall, full + 2)[0].destination);
    // The insertion evicts device(1); restore it to exercise the ambiguous prefix.
    const auto restore = request(Op::Register, 902, device(1), payload);
    ASSERT_TRUE(server.process(ipv4, false, restore.view(), wall, full + 3)[0].destination);
    const auto ambiguous = encodeTarget({Target::Kind::Short, {}, shortId(device(1))});
    const auto ask = request(Op::Dial, 903, device(512), ambiguous);
    const auto answer = server.process(ipv4, false, ask.view(), wall, full + 4);
    ASSERT_TRUE(decode(key, answer[0].data.view(), wall, reply));
    EXPECT_EQ(reply.payload[0], static_cast<std::uint8_t>(DialError::AmbiguousId));
    EXPECT_EQ(server.peerCount(full + 61000), 0u);

    SignalServer limited(key);
    const auto probe = request(Op::NatProbe, 0, {}, {});
    for (int i = 0; i < 20; ++i) {
        EXPECT_TRUE(limited.process(ipv4, true, probe.view(), wall, 1000)[0].auxiliary);
    }
    auto differentPort = ipv4;
    ++differentPort.port;
    EXPECT_EQ(limited.process(differentPort, true, probe.view(), wall, 1049)[0].data.size, 0u);
    EXPECT_TRUE(limited.process(differentPort, true, probe.view(), wall, 1050)[0].destination);

    SignalServer global(key);
    const auto stamp = 5000;
    auto source = ipv4;
    for (int i = 0; i < 200; ++i) {
        source.address[3] = static_cast<std::uint8_t>(i);
        ASSERT_TRUE(global.process(source, true, probe.view(), wall, stamp)[0].destination);
    }
    ++source.address[3];
    EXPECT_EQ(global.process(source, true, probe.view(), wall, stamp + 4)[0].data.size, 0u);
    EXPECT_TRUE(global.process(source, true, probe.view(), wall, stamp + 5)[0].destination);

    // Exercise actual IPv4/IPv6 UDP listeners and asymmetric auxiliary ports.
    SignalServer live(key);
    ASSERT_TRUE(live.open({"127.0.0.1", "::1", 0, 0}));
    std::jthread thread([&](std::stop_token stop) {
        while (!stop.stop_requested() && live.serveOnce(20)) {}
    });
    asio::io_context io;
    WanUdpMux mux(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    WanUdpMux other(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    ASSERT_NE(mux.localPortV6(), 0);
    EXPECT_EQ(mux.localPortV4(), mux.localPortV6());
    bool forwarded{};
    const std::array<std::uint8_t, 3> reserved{0x40, 0x1d, 0xff};
    mux.setQuicHandler([&](const auto&, auto packet) { forwarded = std::ranges::equal(packet, reserved); });
    ASSERT_TRUE(other.sendV6({asio::ip::address_v6::loopback(), mux.localPortV6()}, reserved));

    SignalOptions settings{"127.0.0.1", "::1", live.port(), live.auxPort(), device(1000), key};
    SignalClient client(io, mux, settings);
    settings.fingerprint = device(2000);
    SignalClient peer(io, other, settings);
    std::optional<PunchCommand> command;
    std::optional<PunchCommand> counterpart;
    client.setCommandHandler([&](const auto& received) { command = received; });
    peer.setCommandHandler([&](const auto& received) { counterpart = received; });
    unsigned unexpected{};
    WanUdpMux rogue(io, 0, asio::ip::address_v4::loopback(), asio::ip::address_v6::loopback());
    rogue.setSignalHandler([&](const auto&, auto) { ++unexpected; });
    const auto invalid = encode(Key{}, {Op::NatProbe, 0, 81, static_cast<std::uint64_t>(std::time(nullptr)), {}, {}});
    ASSERT_TRUE(rogue.sendV4({asio::ip::address_v4::loopback(), live.port()}, invalid.view()));
    ASSERT_TRUE(rogue.sendV6({asio::ip::address_v6::loopback(), live.auxPort()}, invalid.view()));
    client.start();
    peer.start();
    io.run_for(300ms);
    const auto status = client.snapshot();
    EXPECT_TRUE(status.v4_online);
    EXPECT_TRUE(status.v6_online);
    EXPECT_NE(status.nat_type, NatType::Unknown);
    EXPECT_EQ(status.observed_v4.port, mux.localPortV4());
    EXPECT_EQ(status.observed_v6.port, mux.localPortV6());
    EXPECT_TRUE(forwarded);
    EXPECT_EQ(unexpected, 0u);
    ASSERT_TRUE(client.dial({Target::Kind::Full, device(2000), {}}));
    io.run_for(250ms);
    ASSERT_TRUE(command);
    ASSERT_TRUE(counterpart);
    EXPECT_EQ(command->nonce, counterpart->nonce);
    EXPECT_EQ(command->peer, device(2000));
    EXPECT_EQ(counterpart->peer, device(1000));
    const auto candidates = std::span(command->endpoints).first(command->count);
    EXPECT_NE(std::ranges::find(candidates, endpoint("127.0.0.1", other.localPortV4())), candidates.end());
    EXPECT_NE(std::ranges::find(candidates, endpoint("::1", other.localPortV6())), candidates.end());

    const auto advertised = device(3000);
    const Registration advertisedRoutes{NatType::Cone, 0, 0, {},
                                       2, {endpoint("2001:db8::10", 45000), endpoint("2001:db8::11", 45000)}};
    const auto routes = encodeRegistration(advertisedRoutes);
    const auto now = static_cast<std::uint64_t>(std::time(nullptr));
    const auto registrationV4 = encode(key, {Op::Register, 0, 112, now, advertised, routes.view()});
    ASSERT_TRUE(rogue.sendV4({asio::ip::address_v4::loopback(), live.port()}, registrationV4.view()));
    io.run_for(100ms);
    command.reset();
    ASSERT_TRUE(client.dial({Target::Kind::Full, advertised, {}}));
    io.run_for(100ms);
    ASSERT_TRUE(command);
    EXPECT_EQ(command->endpoints[0], advertisedRoutes.globalEndpoints[0]);
    EXPECT_EQ(command->endpoints[1], advertisedRoutes.globalEndpoints[1]);

    const auto registrationV6 = encode(key, {Op::Register, 0, 113, now, advertised, routes.view()});
    ASSERT_TRUE(rogue.sendV6({asio::ip::address_v6::loopback(), live.port()}, registrationV6.view()));
    io.run_for(100ms);
    command.reset();
    ASSERT_TRUE(client.dial({Target::Kind::Full, advertised, {}}));
    io.run_for(100ms);
    ASSERT_TRUE(command);
    EXPECT_EQ(command->endpoints[0], endpoint("::1", rogue.localPortV6()));
    EXPECT_EQ(command->endpoints[1], advertisedRoutes.globalEndpoints[0]);
}

class VirtualNat {
    struct Port {
        explicit Port(asio::io_context& io) : socket(io) {}
        udp::socket socket;
        udp::endpoint external;
        udp::endpoint source;
        std::array<std::uint8_t, maxDatagram> data{};
        std::vector<udp::endpoint> allowed;
    };

public:
    VirtualNat(asio::io_context& io, bool v6, int strideA, int strideB)
        : io_(io), address_(v6 ? asio::ip::address(asio::ip::address_v6::loopback())
                               : asio::ip::address(asio::ip::address_v4::loopback())),
          strides_{strideA, strideB} {
        for (unsigned owner = 0; owner < ports_.size(); ++owner) allocate(owner);
        for (unsigned owner = 0; owner < ports_.size(); ++owner) {
            for (auto& port : ports_[owner]) receive(owner, *port);
        }
    }

    Endpoint candidate(unsigned owner) const { return toSignalEndpoint(ports_[owner][0]->external); }
    udp::endpoint translated(unsigned owner) const { return ports_[owner].back()->external; }

    void attach(unsigned owner, std::uint16_t port) { inside_[owner] = {address_, port}; }

    void inject(unsigned owner, std::span<const std::uint8_t> packet) {
        ports_[owner].front()->socket.send_to(asio::buffer(packet.data(), packet.size()), inside_[1 - owner]);
    }

private:
    void allocate(unsigned owner) {
        auto& assigned = ports_[owner];
        const auto protocol = address_.is_v6() ? udp::v6() : udp::v4();
        for (int attempt = 0; attempt < 40; ++attempt) {
            assigned.clear();
            auto main = std::make_unique<Port>(io_);
            main->socket.open(protocol);
            main->socket.bind({address_, 0});
            main->external = main->socket.local_endpoint();
            const int base = main->external.port();
            assigned.push_back(std::move(main));
            for (int k = 1; strides_[owner] && k <= 2; ++k) {
                const int next = base + k * strides_[owner];
                if (next <= 0 || next > 65535) break;
                auto mapped = std::make_unique<Port>(io_);
                mapped->socket.open(protocol);
                asio::error_code error;
                mapped->socket.bind({address_, static_cast<std::uint16_t>(next)}, error);
                if (error) break;
                mapped->external = mapped->socket.local_endpoint();
                assigned.push_back(std::move(mapped));
            }
            if (assigned.size() == (strides_[owner] ? 3u : 1u)) return;
        }
        throw std::runtime_error("Could not allocate virtual NAT mapping ports");
    }

    void receive(unsigned owner, Port& destination) {
        destination.socket.async_receive_from(asio::buffer(destination.data), destination.source,
            [this, owner, &destination](const asio::error_code& error, std::size_t size) {
                if (error) return;
                const auto sender = 1 - owner;
                if (destination.source == inside_[sender]) {
                    // Symmetric NAT allocated its first two ports to signaling at main/aux.
                    // A new peer destination receives the next port in the sequence.
                    auto& mapping = *ports_[sender].back();
                    if (!strides_[sender] || mapping.allowed.empty()) {
                        if (std::ranges::find(mapping.allowed, destination.external) == mapping.allowed.end()) {
                            mapping.allowed.push_back(destination.external);
                        }
                    }
                    if (std::ranges::find(destination.allowed, mapping.external) != destination.allowed.end()) {
                        mapping.socket.send_to(asio::buffer(destination.data.data(), size), inside_[owner]);
                    }
                }
                receive(owner, destination);
            });
    }

    asio::io_context& io_;
    asio::ip::address address_;
    std::array<int, 2> strides_;
    std::array<std::vector<std::unique_ptr<Port>>, 2> ports_;
    std::array<udp::endpoint, 2> inside_;
};

void checkTopology(bool ipv6, int strideA, int strideB, bool forge, bool openA = false) {
    SCOPED_TRACE(testing::Message() << "ipv6=" << ipv6 << " strideA=" << strideA << " strideB=" << strideB);
    asio::io_context io;
    const auto v4 = asio::ip::address_v4::loopback();
    const auto v6 = asio::ip::address_v6::loopback();
    WanUdpMux left(io, 0, v4, v6), right(io, 0, v4, v6);
    VirtualNat router(io, ipv6, strideA, strideB);
    router.attach(0, ipv6 ? left.localPortV6() : left.localPortV4());
    router.attach(1, ipv6 ? right.localPortV6() : right.localPortV4());
    const auto a = device(1), b = device(2);
    const auto natA = openA ? NatType::Open : strideA ? NatType::Symmetric : NatType::Cone;
    const auto natB = strideB ? NatType::Symmetric : NatType::Cone;
    const Nonce nonce{9, 1, 1};
    PunchCommand cmdA{nonce, b, natB, static_cast<std::int16_t>(strideB), 1, {router.candidate(1)}};
    PunchCommand cmdB{nonce, a, natA, static_cast<std::int16_t>(strideA), 1, {router.candidate(0)}};
    NatPuncher punchA(io, left, a), punchB(io, right, b);
    std::optional<PunchResult> resultA, resultB;
    const auto receiveA = [&](PunchResult value) { resultA = std::move(value); };
    const auto receiveB = [&](PunchResult value) { resultB = std::move(value); };

    ASSERT_TRUE(punchA.start(cmdA, natA, receiveA));
    if (forge) {
        WanUdpMux attacker(io, 0, v4, v6);
        const auto valid = encodePunch(pongMagic, nonce, b, a);
        ASSERT_TRUE(attacker.sendV4({v4, left.localPortV4()}, valid));
        auto invalid = valid;
        invalid.back() ^= 42;
        router.inject(1, invalid);
        io.run_for(65ms);
        EXPECT_FALSE(resultA);
    }
    ASSERT_TRUE(punchB.start(cmdB, natB, receiveB));
    const bool blocked = strideA && strideB;
    io.run_for(blocked ? 2100ms : 500ms);
    ASSERT_TRUE(resultA);
    ASSERT_TRUE(resultB);
    EXPECT_EQ(resultA->ok, !blocked);
    EXPECT_EQ(resultB->ok, !blocked);
    if (blocked) {
        EXPECT_EQ(resultA->failure_reason, PunchFailure::SymmetricNatBlocked);
        EXPECT_EQ(resultB->failure_reason, PunchFailure::SymmetricNatBlocked);
    } else {
        EXPECT_EQ(resultA->family, ipv6 ? 6 : 4);
        EXPECT_EQ(resultB->family, ipv6 ? 6 : 4);
        EXPECT_EQ(resultA->remote_endpoint, router.translated(1));
        EXPECT_EQ(resultB->remote_endpoint, router.translated(0));
    }
}

TEST(NatPuncher, InProcessVirtualNatMatrix) {
    checkTopology(false, 0, 0, true);
    checkTopology(true, 0, 0, false);
    checkTopology(false, 0, 1, false);
    checkTopology(false, 2, 0, false);
    checkTopology(false, 1, 2, false);
    checkTopology(false, 0, 2, false, true);
}

TEST(NatPuncher, LearnsPeerReflexiveEndpointOnlyFromAuthenticatedPing) {
    asio::io_context io;
    const auto v4 = asio::ip::address_v4::loopback();
    const auto v6 = asio::ip::address_v6::loopback();
    WanUdpMux actualA(io, 0, v4, v6), actualB(io, 0, v4, v6);
    WanUdpMux advertisedA(io, 0, v4, v6), stranger(io, 0, v4, v6);
    ASSERT_NE(actualA.localPortV6(), 0u);
    const udp::endpoint routeA{v6, actualA.localPortV6()};
    const udp::endpoint routeB{v6, actualB.localPortV6()};
    const udp::endpoint staleA{v6, advertisedA.localPortV6()};
    ASSERT_NE(routeA, staleA);

    const auto a = device(9), b = device(10);
    const Nonce nonce{8, 1, 2};
    const PunchCommand forA{nonce, b, NatType::Open, 0, 1, {toSignalEndpoint(routeB)}};
    const PunchCommand forB{nonce, a, NatType::Open, 0, 1, {toSignalEndpoint(staleA)}};
    NatPuncher punchA(io, actualA, a), punchB(io, actualB, b);
    std::optional<PunchResult> resultA, resultB;
    ASSERT_TRUE(punchB.start(forB, NatType::Open, [&](PunchResult value) { resultB = std::move(value); }));

    unsigned responses{};
    stranger.setPunchHandler([&](const auto&, auto) { ++responses; });
    auto badPing = encodePunch(pingMagic, nonce, a, b);
    badPing.back() ^= 1;
    ASSERT_TRUE(stranger.sendV6(routeB, badPing));
    ASSERT_TRUE(stranger.sendV6(routeB, encodePunch(pongMagic, nonce, a, b)));
    io.run_for(70ms);
    EXPECT_EQ(responses, 0u);
    EXPECT_FALSE(resultB);

    ASSERT_TRUE(punchA.start(forA, NatType::Open, [&](PunchResult value) { resultA = std::move(value); }));
    io.run_for(300ms);
    ASSERT_TRUE(resultA);
    ASSERT_TRUE(resultB);
    EXPECT_TRUE(resultA->ok);
    EXPECT_TRUE(resultB->ok);
    EXPECT_EQ(resultA->remote_endpoint, routeB);
    EXPECT_EQ(resultB->remote_endpoint, routeA);
}

TEST(WanUdpMux, EphemeralV6FallsBackWhenMatchingPortIsOccupied) {
    asio::io_context io;
    const auto v6 = asio::ip::address_v6::loopback();
    const auto openV6 = [&](udp::socket& socket) {
        socket.open(udp::v6());
        socket.set_option(asio::ip::v6_only(true));
    };
    udp::socket occupied(io), fixed(io), ephemeral(io);
    openV6(occupied);
    openV6(fixed);
    openV6(ephemeral);
    occupied.bind({v6, 0});
    const auto preferred = occupied.local_endpoint().port();

    // Exercise the constructor's binder with a real EADDRINUSE. Waiting for
    // the kernel to assign this exact IPv4 ephemeral port would be nondeterministic.
    EXPECT_EQ(detail::bindWanIpv6(fixed, v6, preferred, false), asio::error::address_in_use);
    EXPECT_FALSE(detail::bindWanIpv6(ephemeral, v6, preferred, true));
    EXPECT_NE(ephemeral.local_endpoint().port(), preferred);
    EXPECT_NE(ephemeral.local_endpoint().port(), 0u);
    WanUdpMux mux(io, 0, asio::ip::address_v4::loopback(), v6);
    EXPECT_NE(mux.localPortV4(), 0u);
    EXPECT_NE(mux.localPortV6(), 0u);
}

TEST(SignalServer, RelaySessionAuthForwardRateLimitAndExpiry) {
    Key key{};
    key[0] = 0x5a;
    SignalServer server(key);
    ASSERT_TRUE(server.open({"127.0.0.1", "::1", 0, 0, true, 64, 1}));

    const auto a = device(101);
    const auto b = device(102);
    const auto c = device(103);
    const auto epA = endpoint("198.51.100.10", 40001);
    const auto epB = endpoint("198.51.100.20", 40002);
    const auto epC = endpoint("198.51.100.30", 40003);
    const auto regPayload = encodeRegistration({NatType::Symmetric, 0, 0, {}, 0, {}});
    ASSERT_TRUE(server.process(epA, false, encode(key, {Op::Register, 0, 1, 1000, a, regPayload.view()}).view(), 1000, 100)[0].destination);
    ASSERT_TRUE(server.process(epB, false, encode(key, {Op::Register, 0, 1, 1000, b, regPayload.view()}).view(), 1000, 100)[0].destination);
    ASSERT_TRUE(server.process(epC, false, encode(key, {Op::Register, 0, 1, 1000, c, regPayload.view()}).view(), 1000, 100)[0].destination);

    const auto targetB = encodeTarget({Target::Kind::Full, b, {}});
    const auto replies = server.process(epA, false, encode(key, {Op::RelayReq, 0, 2, 1000, a, targetB.view()}).view(), 1000, 200);
    ASSERT_EQ(replies[0].destination, epA);
    ASSERT_EQ(replies[1].destination, epB);
    EXPECT_EQ(server.relaySessionCount(200), 1u);

    Message msgA, msgB;
    ASSERT_TRUE(decode(key, replies[0].data.view(), 1000, msgA));
    ASSERT_TRUE(decode(key, replies[1].data.view(), 1000, msgB));
    ASSERT_EQ(msgA.op, Op::RelayReady);
    ASSERT_EQ(msgB.op, Op::RelayReady);
    RelayGrant grantA, grantB;
    ASSERT_TRUE(decodeRelayGrant(msgA.payload, grantA));
    ASSERT_TRUE(decodeRelayGrant(msgB.payload, grantB));
    EXPECT_EQ(grantA.peer, b);
    EXPECT_EQ(grantB.peer, a);
    EXPECT_EQ(grantA.sessionId, grantB.sessionId);
    EXPECT_NE(grantA.token, grantB.token);
    EXPECT_EQ(grantA.role, 1u);
    EXPECT_EQ(grantB.role, 2u);
    EXPECT_EQ(grantA.maxKbps, 64u);

    // Second distinct pair hits maxRelaySessions=1 -> RelayBusy.
    const auto busy = server.process(epC, false, encode(key, {Op::RelayReq, 0, 2, 1000, c, targetB.view()}).view(), 1000, 210);
    Message busyMsg;
    ASSERT_TRUE(decode(key, busy[0].data.view(), 1000, busyMsg));
    EXPECT_EQ(busyMsg.op, Op::DialErr);
    EXPECT_EQ(busyMsg.payload[0], static_cast<std::uint8_t>(DialError::RelayBusy));

    auto makeRelayPacket = [&](const RelayId& sid, const RelayToken& tok, std::uint8_t firstByte, std::size_t payloadLen) {
        std::vector<std::uint8_t> pkt(relayHeaderSize + payloadLen, 0xaa);
        pkt[0] = relayMagic;
        std::ranges::copy(sid, pkt.begin() + 1);
        std::ranges::copy(tok, pkt.begin() + 9);
        if (payloadLen > 0) pkt[relayHeaderSize] = firstByte;
        return pkt;
    };

    // Wrong token and non-QUIC payloads (< 0x40) must be dropped.
    auto badTok = grantA.token;
    badTok[0] ^= 0xff;
    EXPECT_EQ(server.processRelay(epA, makeRelayPacket(grantA.sessionId, badTok, 0xc0, 32), 220).size, 0u);
    EXPECT_EQ(server.processRelay(epA, makeRelayPacket(grantA.sessionId, grantA.token, 0x1c, 32), 220).size, 0u);

    // Empty payload bind packet updates endpoint without forwarding.
    const auto epA2 = endpoint("198.51.100.10", 51111);
    EXPECT_EQ(server.processRelay(epA2, makeRelayPacket(grantA.sessionId, grantA.token, 0, 0), 230).size, 0u);

    // Valid QUIC datagram A -> B swaps tokenA -> tokenB.
    const auto fwdAB = server.processRelay(epA2, makeRelayPacket(grantA.sessionId, grantA.token, 0xc0, 64), 240);
    ASSERT_EQ(fwdAB.destination, epB);
    ASSERT_EQ(fwdAB.size, relayHeaderSize + 64);
    EXPECT_TRUE(std::ranges::equal(fwdAB.view().subspan(9, 8), grantB.token));

    // Valid QUIC datagram B -> A goes to A's rebound endpoint epA2 with tokenA.
    const auto fwdBA = server.processRelay(epB, makeRelayPacket(grantB.sessionId, grantB.token, 0x43, 64), 250);
    ASSERT_EQ(fwdBA.destination, epA2);
    ASSERT_EQ(fwdBA.size, relayHeaderSize + 64);
    EXPECT_TRUE(std::ranges::equal(fwdBA.view().subspan(9, 8), grantA.token));

    // Bandwidth limiter (64 kbps = 8000 B/s, 64 KiB burst): drain burst then verify drop & refill.
    const auto bigPkt = makeRelayPacket(grantA.sessionId, grantA.token, 0x40, 1200);
    unsigned forwardedCount = 0;
    for (int i = 0; i < 80; ++i) {
        if (server.processRelay(epA2, bigPkt, 250).size > 0) ++forwardedCount;
    }
    EXPECT_GT(forwardedCount, 0u);
    EXPECT_LT(forwardedCount, 80u);
    // Refill after 1000ms allows forwarding again.
    EXPECT_GT(server.processRelay(epA2, bigPkt, 1250).size, 0u);

    // Idle expiry after 30 seconds drops packets and frees slot.
    EXPECT_EQ(server.relaySessionCount(31251), 0u);
    EXPECT_EQ(server.processRelay(epA2, bigPkt, 31251).size, 0u);

    // Server with relayKbps=0 returns RelayDisabled.
    SignalServer disabled(key);
    ASSERT_TRUE(disabled.open({"127.0.0.1", "::1", 0, 0, true, 0, 0}));
    ASSERT_TRUE(disabled.process(epA, false, encode(key, {Op::Register, 0, 1, 1000, a, regPayload.view()}).view(), 1000, 100)[0].destination);
    ASSERT_TRUE(disabled.process(epB, false, encode(key, {Op::Register, 0, 1, 1000, b, regPayload.view()}).view(), 1000, 100)[0].destination);
    const auto dis = disabled.process(epA, false, encode(key, {Op::RelayReq, 0, 2, 1000, a, targetB.view()}).view(), 1000, 200);
    Message disMsg;
    ASSERT_TRUE(decode(key, dis[0].data.view(), 1000, disMsg));
    EXPECT_EQ(disMsg.op, Op::DialErr);
    EXPECT_EQ(disMsg.payload[0], static_cast<std::uint8_t>(DialError::RelayDisabled));
}

TEST(SignalServer, SameDeviceStandbyKeepaliveDoesNotBlockDialOrRelayAndReusesSlot) {
    Key key{};
    key[0] = 0x6b;
    SignalServer server(key);
    ASSERT_TRUE(server.open({"127.0.0.1", "::1", 0, 0, true, 8000, 1}));

    const auto a = device(201);
    const auto b = device(202);
    const auto hostStandbyA = endpoint("198.51.100.11", 41001);
    const auto dialPortA1 = endpoint("198.51.100.11", 52001);
    const auto dialPortA2 = endpoint("198.51.100.11", 52002);
    const auto dialPortA3 = endpoint("198.51.100.11", 52003);
    const auto epB = endpoint("198.51.100.22", 42002);
    const auto regPayload = encodeRegistration({NatType::Symmetric, 0, 0, {}, 0, {}});

    // Register A's standby host port and B's host port.
    ASSERT_TRUE(server.process(hostStandbyA, false, encode(key, {Op::Register, 0, 1, 1000, a, regPayload.view()}).view(), 1000, 100)[0].destination);
    ASSERT_TRUE(server.process(epB, false, encode(key, {Op::Register, 0, 1, 1000, b, regPayload.view()}).view(), 1000, 100)[0].destination);

    // A's outbound viewer registers from dialPortA1, then A's standby host sends a keepalive from hostStandbyA.
    ASSERT_TRUE(server.process(dialPortA1, false, encode(key, {Op::Register, 0, 500, 1000, a, regPayload.view()}).view(), 1000, 120)[0].destination);
    ASSERT_TRUE(server.process(hostStandbyA, false, encode(key, {Op::Register, 0, 2, 1000, a, regPayload.view()}).view(), 1000, 140)[0].destination);

    // Dial from dialPortA1 must still succeed and advertise dialPortA1 (not hostStandbyA) to B.
    const auto targetB = encodeTarget({Target::Kind::Full, b, {}});
    const auto dialReplies = server.process(dialPortA1, false, encode(key, {Op::Dial, 0, 501, 1000, a, targetB.view()}).view(), 1000, 160);
    ASSERT_EQ(dialReplies[0].destination, dialPortA1);
    ASSERT_EQ(dialReplies[1].destination, epB);
    Message peerCmdMsg;
    ASSERT_TRUE(decode(key, dialReplies[1].data.view(), 1000, peerCmdMsg));
    ASSERT_EQ(peerCmdMsg.op, Op::PunchCmd);
    PunchCommand cmdForB;
    ASSERT_TRUE(decodeCommand(peerCmdMsg.payload, cmdForB));
    ASSERT_GE(cmdForB.count, 1u);
    EXPECT_EQ(cmdForB.endpoints[0], dialPortA1);

    // Standby keepalive during punch must NOT cause RelayReq from dialPortA1 to be dropped.
    ASSERT_TRUE(server.process(hostStandbyA, false, encode(key, {Op::Register, 0, 3, 1000, a, regPayload.view()}).view(), 1000, 180)[0].destination);
    const auto relay1 = server.process(dialPortA1, false, encode(key, {Op::RelayReq, 0, 502, 1000, a, targetB.view()}).view(), 1000, 200);
    ASSERT_EQ(relay1[0].destination, dialPortA1);
    ASSERT_EQ(relay1[1].destination, epB);
    Message grantMsg1;
    ASSERT_TRUE(decode(key, relay1[0].data.view(), 1000, grantMsg1));
    EXPECT_EQ(grantMsg1.op, Op::RelayReady);
    EXPECT_EQ(server.relaySessionCount(200), 1u);

    // Rapid reconnects between the same pair (A, B) from fresh ephemeral ports must reuse the single slot (no RelayBusy).
    const auto relay2 = server.process(dialPortA2, false, encode(key, {Op::RelayReq, 0, 601, 1000, a, targetB.view()}).view(), 1000, 220);
    ASSERT_EQ(relay2[0].destination, dialPortA2);
    Message grantMsg2;
    ASSERT_TRUE(decode(key, relay2[0].data.view(), 1000, grantMsg2));
    EXPECT_EQ(grantMsg2.op, Op::RelayReady);
    EXPECT_EQ(server.relaySessionCount(220), 1u);

    const auto relay3 = server.process(dialPortA3, false, encode(key, {Op::RelayReq, 0, 701, 1000, a, targetB.view()}).view(), 1000, 240);
    ASSERT_EQ(relay3[0].destination, dialPortA3);
    Message grantMsg3;
    ASSERT_TRUE(decode(key, relay3[0].data.view(), 1000, grantMsg3));
    EXPECT_EQ(grantMsg3.op, Op::RelayReady);
    EXPECT_EQ(server.relaySessionCount(240), 1u);
}

} // namespace
} // namespace lanremote
