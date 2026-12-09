#include "net/discovery.hpp"
#include "net/nat_puncher.hpp"
#include "net/signal_client.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_config.hpp"
#include "net/wan_runtime.hpp"

#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>
#include <charconv>
#include <openssl/crypto.h>

#include <chrono>
#include <csignal>
#include <iostream>
#include <string_view>
#include <thread>
#include <unistd.h>

#ifdef LANREMOTE_HAS_GUI
#include "core/session_host.hpp"
#include "platform/factory.hpp"
#include "ui/main_window.hpp"
#include "ui/ui_theme.hpp"

#include <QApplication>
#include <QSurfaceFormat>
#include <unistd.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif
#endif

namespace {

using namespace std::chrono_literals;

void discover() {
    std::cout << "Scanning " << lanremote::discoveryService << " for 3 seconds\n";
    lanremote::Discovery scanner;
    scanner.start([](const lanremote::DeviceInfo& device) {
        std::cout << device.device_name << " at " << device.host << ':' << device.port
                  << " (fp=" << device.fingerprint_prefix << ")\n";
    });
    std::this_thread::sleep_for(3s);
}

const char* natName(lanremote::signal::NatType nat) {
    using lanremote::signal::NatType;
    switch (nat) {
    case NatType::Unknown: return "Unknown";
    case NatType::Open: return "Open";
    case NatType::Cone: return "Cone";
    case NatType::Symmetric: return "Symmetric";
    }
    return "Unknown";
}

#ifdef LANREMOTE_HAS_GUI
std::string keyToHex(const lanremote::signal::Key& key) {
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const auto byte : key) {
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 0x0f]);
    }
    return out;
}
#endif

bool parseBoolFlag(int& index, int argc, char** argv) {
    if (index + 1 < argc) {
        const std::string_view next = argv[index + 1];
        if (next == "0" || next == "false" || next == "off") {
            ++index;
            return false;
        }
        if (next == "1" || next == "true" || next == "on") {
            ++index;
            return true;
        }
    }
    return true;
}

void printWanIdentity() {
    using namespace lanremote;
    using namespace lanremote::signal;
    const TlsContext identity(defaultConfigDirectory());
    const auto& fp = identity.getCertFingerprintSha256();
    Fingerprint parsed{};
    if (!parseFingerprint(std::span(fp.data(), fp.size()), parsed)) {
        throw std::runtime_error("Invalid local certificate fingerprint");
    }
    const auto id = formatId(shortId(parsed));
    char hostName[128]{};
    if (::gethostname(hostName, sizeof(hostName) - 1) != 0) {
        hostName[0] = '\0';
    }
    std::cout << "WAN Short ID: " << id.data() << '\n'
              << "Device Card: " << WanConfigStore::formatDeviceCard(id.data(), fp, hostName) << '\n';
}

int runWanProbe(int argc, char** argv) {
    using namespace lanremote;
    using namespace lanremote::signal;
    using Clock = std::chrono::steady_clock;

    SignalOptions options;
    Target target;
    const char* keyFile = nullptr;
    unsigned waitSeconds = 30;
    bool bypassTun = true;
    for (int i = 2; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--wan-bypass-tun") {
            bypassTun = parseBoolFlag(i, argc, argv);
            continue;
        }
        if (i + 1 >= argc) throw std::invalid_argument("Expected a value after a WAN probe option");
        const std::string_view value = argv[++i];
        if (option == "--signal-server") options.server = value;
        else if (option == "--signal-v6") options.serverV6 = value;
        else if (option == "--signal-psk-file") keyFile = argv[i];
        else if (option == "--wan-target" || option == "--wan-id") {
            if (const auto card = WanConfigStore::parseDeviceCard(value)) {
                if (!card->fingerprint.empty() &&
                    parseFingerprint(std::span(card->fingerprint.data(), card->fingerprint.size()), target.fingerprint)) {
                    target.kind = Target::Kind::Full;
                } else if (!card->short_id.empty() &&
                           parseShortId(std::span(card->short_id.data(), card->short_id.size()), target.shortId)) {
                    target.kind = Target::Kind::Short;
                } else {
                    throw std::invalid_argument("Invalid WAN device card");
                }
            } else {
                throw std::invalid_argument("Expected a SHA-256 fingerprint, short device ID, or device card");
            }
        } else if (option == "--wan-wait") {
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), waitSeconds);
            if (error != std::errc{} || end != value.data() + value.size() || !waitSeconds || waitSeconds > 3600) {
                throw std::invalid_argument("WAN wait must be 1 to 3600 seconds");
            }
        } else throw std::invalid_argument("Unknown WAN probe option");
    }
    if (!keyFile || (options.server.empty() && options.serverV6.empty())) {
        throw std::invalid_argument("--wan-probe requires a signal server and --signal-psk-file");
    }
    const TlsContext identity(defaultConfigDirectory());
    const auto& fingerprint = identity.getCertFingerprintSha256();
    if (!parseFingerprint(std::span(fingerprint.data(), fingerprint.size()), options.fingerprint)) {
        throw std::runtime_error("Invalid local fingerprint");
    }
    const auto id = formatId(shortId(options.fingerprint));
    if (const auto* error = readKeyFile(keyFile, options.key)) throw std::runtime_error(error);
    asio::io_context io;
    WanUdpMuxOptions muxOpts;
    muxOpts.bypass_tun_proxy = bypassTun;
    WanUdpMux mux(io, muxOpts);
    SignalClient client(io, mux, options);
    OPENSSL_cleanse(options.key.data(), options.key.size());
    NatPuncher puncher(io, mux, options.fingerprint);
    asio::steady_timer tick(io), linger(io);
    asio::signal_set interrupt(io, SIGINT, SIGTERM);
    const auto boundIf = mux.boundInterface();
    std::cout << "WAN probe device=" << id.data() << " local_v4=" << mux.localPortV4()
              << " local_v6=" << mux.localPortV6()
              << " bound_if=" << (boundIf.empty() ? "none" : boundIf) << std::endl;
    const auto began = Clock::now();
    const auto deadline = began + std::chrono::seconds(waitSeconds);
    bool dialing{};
    bool punching{};
    bool success{};
    SignalStatus previous;
    const auto elapsed = [](auto start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const auto fail = [&](PunchFailure reason) {
        std::cout << "WAN probe failed reason=" << NatPuncher::failureName(reason) << std::endl;
        io.stop();
    };
    client.setDialErrorHandler([&](std::uint32_t, DialError error) { fail(NatPuncher::dialFailure(error)); });
    client.setCommandHandler([&](const PunchCommand& command) {
        if (punching) return;
        if ((target.kind == Target::Kind::Full && target.fingerprint != command.peer) ||
            (target.kind == Target::Kind::Short && target.shortId != shortId(command.peer))) return;
        const auto start = Clock::now();
        punching = puncher.start(command, client.snapshot().nat_type, [&, start](PunchResult result) {
            if (!result.ok) {
                fail(result.failure_reason);
                return;
            }
            success = true;
            const auto endpoint = toSignalEndpoint(result.remote_endpoint);
            std::cout << "WAN punch ok family=IPv" << static_cast<unsigned>(result.family)
                      << " path=" << (isPrivateV4(endpoint) ? "private" : "public")
                      << " peer=" << result.remote_endpoint << " nat=" << natName(client.snapshot().nat_type)
                      << " elapsed_ms=" << elapsed(start) << " rtt_ms=" << result.rtt_ms << std::endl;
            tick.cancel();
            linger.expires_after(2s);
            linger.async_wait([&](const asio::error_code& error) { if (!error) io.stop(); });
        });
    });
    interrupt.async_wait([&](const asio::error_code& error, int) {
        if (error) return;
        if (punching && !success) puncher.cancel();
        else if (!success) fail(PunchFailure::Cancelled);
        else io.stop();
    });
    std::function<void(const asio::error_code&)> check;
    check = [&](const asio::error_code& error) {
        if (error || success) return;
        const auto status = client.snapshot();
        if (status.v4_online != previous.v4_online || status.v6_online != previous.v6_online ||
            status.nat_type != previous.nat_type || status.port_stride != previous.port_stride ||
            status.suspected_proxy_interference != previous.suspected_proxy_interference) {
            std::cout << "WAN registered v4=" << status.v4_online << " v6=" << status.v6_online
                      << " nat=" << natName(status.nat_type) << " stride=" << status.port_stride
                      << " signal_rtt_ms=" << status.signal_rtt_ms
                      << " proxy_risk=" << status.suspected_proxy_interference;
            if (status.observed_v4) std::cout << " observed_v4=" << toUdpEndpoint(status.observed_v4);
            if (status.observed_v6) std::cout << " observed_v6=" << toUdpEndpoint(status.observed_v6);
            std::cout << std::endl;
            previous = status;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            if (punching) puncher.cancel();
            else fail(status.v4_online || status.v6_online ? PunchFailure::Timeout : PunchFailure::SignalUnreachable);
            return;
        }
        if (!dialing && target.kind != Target::Kind{} && (status.nat_registered || now - began > 1s)) {
            dialing = client.dial(target);
        }
        tick.expires_after(100ms);
        tick.async_wait(check);
    };
    client.start();
    check({});
    io.run();
    return success ? 0 : 1;
}

#ifdef LANREMOTE_HAS_GUI
volatile std::sig_atomic_t stopHost{};

void onSignal(int) { stopHost = 1; }

void runHeadlessHost(int argc, char** argv) {
    std::string pin;
    std::uint16_t port{17890};
    std::string signalServer;
    std::string signalV6;
    const char* signalPskFile = nullptr;
    bool wanAllowPin = false;
    bool wanBypassTun = true;
    for (int index = 2; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option == "--wan-allow-pin") {
            wanAllowPin = parseBoolFlag(index, argc, argv);
            continue;
        }
        if (option == "--wan-bypass-tun") {
            wanBypassTun = parseBoolFlag(index, argc, argv);
            continue;
        }
        if (index + 1 >= argc) {
            throw std::invalid_argument("Expected a value after " + std::string(argv[index]));
        }
        const std::string_view value = argv[++index];
        if (option == "--pin") {
            pin = value;
        } else if (option == "--port") {
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), port);
            if (error != std::errc{} || end != value.data() + value.size()) {
                throw std::invalid_argument("Port must be between 0 and 65535");
            }
        } else if (option == "--signal-server") {
            signalServer = value;
        } else if (option == "--signal-v6") {
            signalV6 = value;
        } else if (option == "--signal-psk-file") {
            signalPskFile = argv[index];
        } else {
            throw std::invalid_argument("Unknown Host option");
        }
    }
    if (pin.size() != 6 || pin.find_first_not_of("0123456789") != std::string::npos) {
        throw std::invalid_argument("--pin requires six decimal digits");
    }
    lanremote::initializePlatform();
    auto permissions = lanremote::createPermissionChecker();
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    if (lanremote::usesWaylandPortal() &&
        (!permissions->canCaptureScreen() || !permissions->canInjectInput())) {
        std::cerr << "Approve screen recording and input control in the Wayland desktop portal.\n";
        permissions->requestScreenCapture();
        const auto deadline = std::chrono::steady_clock::now() + 2min;
        while (!stopHost && std::chrono::steady_clock::now() < deadline &&
               (!permissions->canCaptureScreen() || !permissions->canInjectInput())) {
            std::this_thread::sleep_for(100ms);
        }
        if (stopHost) {
            return;
        }
    }
    if (!permissions->canCaptureScreen() || !permissions->canInjectInput()) {
        throw std::runtime_error("Host requires screen capture and input injection permission");
    }
    auto capture = lanremote::createScreenCapturer();
    auto input = lanremote::createInputInjector();
    const lanremote::TlsContext identity(lanremote::defaultConfigDirectory());
    lanremote::TrustStore trust;
    lanremote::SessionHost host(*capture, *input, identity, trust);
    host.setWanAccessPolicy(wanAllowPin ? lanremote::WanAccessPolicy::TrustedOrPin
                                        : lanremote::WanAccessPolicy::TrustedOnly);
    host.start(std::move(pin), "0.0.0.0", port);

    std::unique_ptr<lanremote::WanHostRuntime> wanHost;
    if (!signalServer.empty() || !signalV6.empty()) {
        lanremote::WanConfig wanConfig;
        wanConfig.enabled = true;
        wanConfig.signal_host = signalServer;
        wanConfig.signal_ipv6_host = signalV6;
        wanConfig.access_policy = wanAllowPin ? "trusted_or_pin" : "trusted_only";
        wanConfig.bypass_tun_proxy = wanBypassTun;
        if (signalPskFile) {
            lanremote::signal::Key key{};
            if (const auto* err = lanremote::signal::readKeyFile(signalPskFile, key)) {
                throw std::runtime_error(err);
            }
            wanConfig.psk_hex = keyToHex(key);
            OPENSSL_cleanse(key.data(), key.size());
        } else {
            wanConfig.psk_hex = lanremote::WanConfigStore().load().psk_hex;
        }
        wanHost = std::make_unique<lanremote::WanHostRuntime>(identity, host);
        wanHost->start(wanConfig);
        OPENSSL_cleanse(wanConfig.psk_hex.data(), wanConfig.psk_hex.size());
        const auto st = wanHost->status();
        lanremote::signal::Fingerprint fp{};
        const auto& fpHex = identity.getCertFingerprintSha256();
        lanremote::signal::parseFingerprint(std::span(fpHex.data(), fpHex.size()), fp);
        std::cout << "LanRemote WAN standby device=" << lanremote::signal::formatId(lanremote::signal::shortId(fp)).data()
                  << " policy=" << (wanAllowPin ? "trusted_or_pin" : "trusted_only")
                  << " bound_if=" << (st.bound_interface.empty() ? "none" : st.bound_interface) << std::endl;
    }

    char name[128]{};
    if (::gethostname(name, sizeof(name) - 1) != 0) {
        name[0] = '\0';
    }
#ifdef __APPLE__
    constexpr auto os = lanremote::OsType::MacOS;
#else
    constexpr auto os = lanremote::OsType::Linux;
#endif
    lanremote::Discovery advertisement;
    advertisement.start({}, lanremote::DeviceInfo{name[0] ? name : "LanRemote Host", {}, host.port(),
        os, identity.getCertFingerprintSha256().substr(0, 12)});
    std::cout << "LanRemote Host listening on port " << host.port() << std::endl;
    while (!stopHost) {
#ifdef __APPLE__
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false) == kCFRunLoopRunFinished) {
            std::this_thread::sleep_for(33ms);
        }
#else
        std::this_thread::sleep_for(100ms);
#endif
    }
    if (wanHost) {
        wanHost->stop();
    }
}
#endif

} // namespace

int main(int argc, char** argv) {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    const std::string_view option = argc > 1 ? argv[1] : "";
    try {
        if (argc == 2 && option == "--version") {
            std::cout << "LanRemote " << LANREMOTE_VERSION << '\n';
            return 0;
        }
        if (argc == 2 && option == "--discover") {
            discover();
            return 0;
        }
        if (argc == 2 && option == "--wan-id") {
            printWanIdentity();
            return 0;
        }
        if (option == "--wan-probe") {
            return runWanProbe(argc, argv);
        }
#ifdef LANREMOTE_HAS_GUI
        if (option == "--headless-host") {
            runHeadlessHost(argc, argv);
            return 0;
        }
        if (argc == 1) {
            lanremote::initializePlatform();
            QSurfaceFormat format;
            format.setRenderableType(QSurfaceFormat::OpenGL);
            format.setVersion(3, 3);
            format.setProfile(QSurfaceFormat::CoreProfile);
            QSurfaceFormat::setDefaultFormat(format);
            QApplication app(argc, argv);
            app.setApplicationName("LanRemote");
            lanremote::applyAppTheme(app);
            lanremote::MainWindow window;
            window.show();
            return app.exec();
        }
        std::cout << "Usage: lanremote [--version | --discover | --wan-id | "
                     "--headless-host --pin PIN --port 17890 [--signal-server HOST] [--signal-psk-file PATH] "
                     "[--wan-allow-pin [0|1]] [--wan-bypass-tun [0|1]]]\n";
#else
        std::cout << "Usage: lanremote --version | --discover | --wan-id\n";
#endif
        std::cout << "WAN probe: lanremote --wan-probe --signal-server HOST [--signal-v6 ADDRESS] "
                     "--signal-psk-file PATH [--wan-id DEVICE_ID] [--wan-bypass-tun [0|1]] [--wan-wait SECONDS]\n";
        return argc == 1 || option == "--help" ? 0 : 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
