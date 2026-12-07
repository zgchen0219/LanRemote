#include "net/transport.hpp"

#include <filesystem>
#include <future>
#include <gtest/gtest.h>
#include <openssl/ssl.h>

namespace lanremote {
namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() : path(std::filesystem::temp_directory_path() / ("lanremote-" + generateRandomHex(12))) {
        std::filesystem::create_directory(path);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    const std::filesystem::path path;
};

TEST(TlsLoopback, GeneratesAndReloadsPrivateP256Identity) {
    TemporaryDirectory temp;
    const TlsContext first(temp.path);
    const auto fp = first.getCertFingerprintSha256();
    ASSERT_EQ(fp.size(), 64U);
    EXPECT_EQ(fp.find_first_not_of("0123456789abcdef"), std::string::npos);
    EXPECT_EQ(TlsContext(temp.path).getCertFingerprintSha256(), fp);
    const auto ownerRw = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
    EXPECT_EQ(std::filesystem::status(temp.path / "cert.pem").permissions(), ownerRw);
    EXPECT_EQ(std::filesystem::status(temp.path / "key.pem").permissions(), ownerRw);
    auto server = first.createServerContext();
    auto client = first.createClientContext();
    EXPECT_EQ(SSL_CTX_get_min_proto_version(server.native_handle()), TLS1_3_VERSION);
    EXPECT_EQ(SSL_CTX_get_min_proto_version(client.native_handle()), TLS1_3_VERSION);
    auto* key = SSL_CTX_get0_privatekey(server.native_handle());
    ASSERT_NE(key, nullptr);
    EXPECT_EQ(EVP_PKEY_is_a(key, "EC"), 1);
    char group[32]{};
    ASSERT_EQ(EVP_PKEY_get_group_name(key, group, sizeof(group), nullptr), 1);
    EXPECT_STREQ(group, "prime256v1");
}

TEST(TlsLoopback, VerifiesBothPinsAndExchangesMultiplePackets) {
    TemporaryDirectory temp;
    TlsContext host(temp.path / "host");
    TlsContext viewer(temp.path / "viewer");
    const auto host_fp = host.getCertFingerprintSha256();
    const auto viewer_fp = viewer.getCertFingerprintSha256();
    ASSERT_NE(host_fp, viewer_fp);
    TlsServer server(host, "127.0.0.1", 0);
    const auto port = server.port();

    const auto hello = makePacket(MsgType::ChannelHello, 1, {1, 2, 3});
    const auto ping = makePacket(MsgType::Ping, 2, {0, 0, 0, 0, 0, 0, 0, 55});
    const auto pong = makePacket(MsgType::Pong, 2, ping.payload);
    const auto large = makePacket(MsgType::FileChunk, 3, std::vector<std::uint8_t>(64 * 1024, 0x5a));
    auto accepted = std::async(std::launch::async, [&] {
        auto connection = server.accept(viewer_fp);
        EXPECT_EQ(connection->getPeerFingerprintSha256(), viewer_fp);
        EXPECT_EQ(connection->protocolVersion(), "TLSv1.3");
        EXPECT_EQ(connection->recvPacket(), hello);
        EXPECT_EQ(connection->recvPacket(), ping);
        connection->sendPacket(pong);
        connection->sendPacket(large);
        EXPECT_FALSE(connection->recvPacket());
        connection->close();
    });

    auto connection = TlsClient(viewer).connect("127.0.0.1", port, host_fp);
    EXPECT_EQ(connection->getPeerFingerprintSha256(), host_fp);
    EXPECT_EQ(connection->protocolVersion(), "TLSv1.3");
    connection->sendPacket(hello);
    connection->sendPacket(ping);
    EXPECT_EQ(connection->recvPacket(), pong);
    EXPECT_EQ(connection->recvPacket(), large);
    connection->close();
    accepted.get();
}

TEST(TlsLoopback, WrongExpectedPinRejectsConnection) {
    TemporaryDirectory temp;
    const TlsContext host(temp.path / "host");
    const TlsContext viewer(temp.path / "viewer");
    TlsServer server(host, "127.0.0.1", 0);
    const auto port = server.port();
    auto stale = host.getCertFingerprintSha256();
    stale[0] = stale[0] == '0' ? '1' : '0';
    auto accepted = std::async(std::launch::async, [&] { return server.accept(viewer.getCertFingerprintSha256()); });
    EXPECT_THROW(TlsClient(viewer).connect("127.0.0.1", port, stale), std::runtime_error);
    EXPECT_NE(accepted.get(), nullptr);
}

} // namespace
} // namespace lanremote
