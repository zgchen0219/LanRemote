#include "core/ssh_tunnel_client.hpp"

#include "core/session_protocol.hpp"
#include "core/ssh_tunnel_stream.hpp"
#include "net/discovery.hpp"
#include "net/saved_devices.hpp"
#include "net/tls_context.hpp"
#include "net/transport.hpp"
#include "net/trust_store.hpp"
#include "net/wan_runtime.hpp"

#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <csignal>
#include <openssl/crypto.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace lanremote {
namespace {

using namespace std::chrono_literals;

struct ProxyDescriptors {
    int input, output;
    void close() {
        if (input >= 0) ::close(input);
        if (output >= 0 && output != input) ::close(output);
        input = output = -1;
    }
    ~ProxyDescriptors() { close(); }
};

const SavedDevice* uniqueDevice(const std::vector<SavedDevice>& devices, const auto& matches) {
    const SavedDevice* found = nullptr;
    for (const auto& device : devices) {
        if (!matches(device)) continue;
        if (found) throw std::invalid_argument("Ambiguous SSH device selector; use its saved ID or full fingerprint");
        found = &device;
    }
    return found;
}

ConnectionTarget resolveTarget(const SshProxyOptions& options) {
    ConnectionTarget target;
    target.mode = options.mode;
    const auto devices = SavedDeviceStore().load();
    const auto deviceCard = WanConfigStore::parseDeviceCard(options.device);
    const bool explicitCard = options.device.starts_with("lanremote://wan/");
    const auto* saved = uniqueDevice(devices, [&](const auto& d) { return d.id == options.device; });
    if (!saved && deviceCard && !deviceCard->fingerprint.empty()) {
        saved = uniqueDevice(devices, [&](const auto& d) { return d.fingerprint == deviceCard->fingerprint; });
    }
    if (!saved && !explicitCard && deviceCard && !deviceCard->short_id.empty() && deviceCard->fingerprint.empty()) {
        saved = uniqueDevice(devices, [&](const auto& d) { return d.short_id == deviceCard->short_id; });
    }
    if (!saved && !explicitCard) {
        saved = uniqueDevice(devices, [&](const auto& d) { return d.ssh_alias == options.device && !d.ssh_alias.empty(); });
    }
    if (!saved && !explicitCard) {
        saved = uniqueDevice(devices, [&](const auto& d) { return d.name == options.device; });
    }
    if (explicitCard) {
        if (!deviceCard || deviceCard->fingerprint.empty()) {
            throw std::invalid_argument("SSH device card requires a full SHA-256 certificate fingerprint");
        }
        target.expectedFingerprint = normalizeFingerprint(deviceCard->fingerprint);
    } else if (saved && !saved->fingerprint.empty()) {
        target.expectedFingerprint = normalizeFingerprint(saved->fingerprint);
    } else if (deviceCard && !deviceCard->fingerprint.empty()) {
        target.expectedFingerprint = normalizeFingerprint(deviceCard->fingerprint);
    } else {
        throw std::invalid_argument("SSH target requires a saved device or device card with a full SHA-256 certificate fingerprint");
    }
    target.shortId = SavedDeviceStore::deriveShortId(target.expectedFingerprint);
    if (saved && !saved->lan_host.empty()) {
        target.lan.push_back({saved->lan_host, saved->lan_port ? saved->lan_port : std::uint16_t{17890}, false});
    }
    return target;
}

void refreshLan(ConnectionTarget& target, std::stop_token stop) {
    if (target.mode == ConnectionMode::WanOnly) return;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::optional<LanCandidate> found;
    Discovery discovery;
    try {
        discovery.start([&](const DeviceInfo& info) {
            const auto prefix = std::string_view(info.fingerprint_prefix);
            if (prefix.size() < 12 || !target.expectedFingerprint.starts_with(prefix)) return;
            std::lock_guard lock(mutex);
            found = LanCandidate{info.host, info.port, true};
            changed.notify_one();
        });
        {
            std::unique_lock lock(mutex);
            // Discovery polls in 100 ms intervals, leaving time to join its worker.
            changed.wait_for(lock, stop, 300ms, [&] { return found.has_value(); });
        }
        discovery.stop();
    } catch (const std::exception&) {
        return;
    }
    if (found) {
        std::erase_if(target.lan, [&](const auto& candidate) {
            return candidate.host == found->host && candidate.port == found->port;
        });
        target.lan.insert(target.lan.begin(), std::move(*found));
    }
}

bool authenticate(IChannel& channel, const TlsContext& identity, std::string_view expected) {
    if (!constantTimeEquals(channel.getPeerFingerprintSha256(), expected)) {
        throw std::runtime_error("SSH host certificate fingerprint mismatch");
    }
    char hostName[128]{};
    if (::gethostname(hostName, sizeof(hostName) - 1) != 0) hostName[0] = '\0';
    const std::string deviceName = hostName[0] ? std::string(hostName) : std::string("LanRemote SSH");
    channel.sendPacket(makeJsonPacket(MsgType::ChannelHello, 0,
        {{"channel", "ssh_tunnel"}, {"protocol_version", 1}, {"device_name", deviceName},
         {"app_version", LANREMOTE_VERSION}, {"ssh_delivery_ack", true}}));
    const auto packet = channel.recvPacket(session::handshakeTimeout);
    if (!packet) throw std::runtime_error("SSH tunnel handshake ended before authentication");
    if (packet->header.type == MsgType::AuthResult) {
        throw std::runtime_error(decodeJson(*packet).value("reason", "SSH tunnel rejected"));
    }
    if (packet->header.type != MsgType::AuthChallenge) throw std::runtime_error("Unexpected SSH authentication message");
    const auto challenge = decodeJson(*packet);
    if (!challenge.at("nonce_hex").is_string() || !challenge.at("salt_hex").is_string()) {
        throw std::runtime_error("Invalid SSH authentication challenge");
    }
    channel.sendPacket(makeJsonPacket(MsgType::AuthResponse, 0,
        {{"client_fingerprint", identity.getCertFingerprintSha256()}, {"trusted_reconnect", true}}));
    const auto result = session::expect(channel, MsgType::AuthResult, 7s);
    if (!result.value("ok", false)) throw std::runtime_error(result.value("reason", "SSH tunnel rejected"));
    return result.value("ssh_delivery_ack", false);
}

} // namespace

void runSshProxy(const SshProxyOptions& options, int inFd, int outFd) {
    ProxyDescriptors descriptors{inFd, outFd};
    if (options.device.empty() || options.timeout < 1s || options.timeout > 60s) {
        throw std::invalid_argument("SSH proxy requires --device and a timeout between 1 and 60 seconds");
    }
    const TlsContext identity(defaultConfigDirectory());
    auto target = resolveTarget(options);
    std::stop_source deadline;
    std::jthread timeout([&](std::stop_token stop) {
        std::mutex mutex;
        std::condition_variable_any changed;
        std::unique_lock lock(mutex);
        changed.wait_for(lock, stop, options.timeout, [] { return false; });
        if (!stop.stop_requested()) deadline.request_stop();
    });

    refreshLan(target, deadline.get_token());
    std::unique_ptr<WanDialContext> wan;
    if (target.mode != ConnectionMode::LanOnly) {
        auto config = WanConfigStore().load();
        signal::Key key{};
        const bool configured = (!config.signal_host.empty() || !config.signal_ipv6_host.empty()) &&
            WanConfigStore::parsePskHex(config.psk_hex, key);
        OPENSSL_cleanse(key.data(), key.size());
        if (configured) {
            try {
                wan = std::make_unique<WanDialContext>(identity, config);
            } catch (const std::exception&) {
                OPENSSL_cleanse(config.psk_hex.data(), config.psk_hex.size());
                if (target.mode == ConnectionMode::WanOnly || target.lan.empty()) throw;
                spdlog::warn("WAN dialing unavailable; attempting LAN");
            }
        }
        OPENSSL_cleanse(config.psk_hex.data(), config.psk_hex.size());
        if (!wan && target.mode == ConnectionMode::WanOnly) throw std::runtime_error("WAN signaling is not configured");
    }
    ConnectionArbiter arbiter(identity, wan ? wan->connector() : ConnectionArbiter::WanConnect{});
    ConnectionSelection selected;
    bool deliveryAcknowledgments;
    try {
        selected = arbiter.connect(target, deadline.get_token());
        if (wan) wan->stopSignaling();
        {
            const std::stop_callback cancel(deadline.get_token(), [&] { selected.channels.cancel(); });
            if (auto tls = std::dynamic_pointer_cast<TlsConnection>(selected.channels.control)) tls->setNoDelay(true);
            deliveryAcknowledgments = authenticate(*selected.channels.control, identity, target.expectedFingerprint);
            timeout.request_stop();
            timeout.join();
        }
        if (deadline.stop_requested()) throw std::runtime_error("SSH tunnel connection timed out");
    } catch (...) {
        selected.channels.cancel();
        if (deadline.stop_requested()) throw std::runtime_error("SSH tunnel connection timed out");
        throw;
    }

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM, SIGHUP);
    std::string failure;
    ssh::TunnelStream stream(io, selected.channels.control, descriptors.input, descriptors.output, false,
                             deliveryAcknowledgments, [&](std::string error) {
                                 signals.cancel();
                                 failure = std::move(error);
                             });
    signals.async_wait([&](const asio::error_code& error, int) {
        if (!error) stream.stop();
    });
    descriptors.close();
    stream.start();
    io.run();
    if (!failure.empty()) throw std::runtime_error(failure);
}

} // namespace lanremote
