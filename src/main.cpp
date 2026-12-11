#include "core/session_host.hpp"
#include "core/privacy_watchdog.hpp"
#include "core/ssh_tunnel_client.hpp"
#include "net/discovery.hpp"
#include "net/nat_puncher.hpp"
#include "net/signal_client.hpp"
#include "net/saved_devices.hpp"
#include "net/tls_context.hpp"
#include "net/trust_store.hpp"
#include "net/wan_config.hpp"
#include "net/wan_runtime.hpp"

#include <asio/signal_set.hpp>
#include <asio/steady_timer.hpp>
#include <cerrno>
#include <charconv>
#include <openssl/crypto.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <fcntl.h>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <unistd.h>

#ifdef LANREMOTE_HAS_GUI
#include "platform/factory.hpp"
#include "ui/main_window.hpp"
#include "ui/ui_theme.hpp"

#include <QApplication>
#include <QSurfaceFormat>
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

volatile std::sig_atomic_t stopHost{};

void onSignal(int) { stopHost = 1; }

unsigned parseNumber(std::string_view value, unsigned low, unsigned high, std::string_view option) {
    unsigned result{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || result < low || result > high) {
        throw std::invalid_argument(std::string(option) + " must be between " + std::to_string(low) +
            " and " + std::to_string(high));
    }
    return result;
}

void runProxy(int argc, char** argv) {
    using namespace lanremote;
    spdlog::set_default_logger(spdlog::stderr_color_mt("lanremote-ssh"));
    SshProxyOptions options;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--device" || arg == "--mode" || arg == "--timeout") {
            if (++i == argc) throw std::invalid_argument("Missing value for SSH proxy option");
            const std::string_view value = argv[i];
            if (arg == "--device" && options.device.empty()) options.device = value;
            else if (arg == "--timeout") options.timeout = std::chrono::seconds(parseNumber(value, 1, 60, arg));
            else if (arg == "--mode") {
                if (value == "auto") options.mode = ConnectionMode::PreferLan;
                else if (value == "lan") options.mode = ConnectionMode::LanOnly;
                else if (value == "wan") options.mode = ConnectionMode::WanOnly;
                else throw std::invalid_argument("--mode must be auto, lan or wan");
            } else throw std::invalid_argument("Specify one SSH device");
        } else if (!arg.starts_with("--") && options.device.empty()) {
            options.device = arg;
        } else throw std::invalid_argument("Unknown SSH proxy argument");
    }
    // Only the tunnel writes to the original stdout. Even diagnostics below
    // the C++ logging layer now use stderr.
    const auto payload = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 0);
    if (payload < 0) throw std::system_error(errno, std::generic_category(), "Duplicate SSH stdout");
    if (::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
        const auto error = errno;
        ::close(payload);
        throw std::system_error(error, std::generic_category(), "Redirect SSH diagnostics");
    }
    runSshProxy(options, STDIN_FILENO, payload);
}

void runTrust(int argc, char** argv, std::string_view command) {
    using namespace lanremote;
    if (command == "--trust-list") {
        if (argc != 2) throw std::invalid_argument("--trust-list takes no arguments");
        const auto peers = TrustStore().list();
        std::cout << "Trusted devices: " << peers.size() << '\n';
        for (const auto& entry : peers) {
            const auto when = static_cast<std::time_t>(entry.peer.last_seen);
            std::tm utc{};
            gmtime_r(&when, &utc);
            auto name = entry.peer.device_name;
            for (auto& ch : name) {
                if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = '?';
            }
            std::cout << name << '\t' << SavedDeviceStore::deriveShortId(entry.fingerprint)
                      << '\t' << entry.fingerprint.substr(0, 12) << '\t'
                      << std::put_time(&utc, "%Y-%m-%d %H:%M:%S UTC") << '\n';
        }
        return;
    }
    if (command == "--trust-add") {
        if (argc != 3 && (argc != 5 || std::string_view(argv[3]) != "--name")) {
            throw std::invalid_argument("Usage: --trust-add FINGERPRINT_OR_CARD [--name NAME]");
        }
        const auto card = WanConfigStore::parseDeviceCard(argv[2]);
        if (!card || card->fingerprint.empty()) throw std::invalid_argument("Expected a full SHA-256 fingerprint");
        std::string name = argc == 5 ? argv[4] : card->name;
        if (name.empty()) name = SavedDeviceStore::deriveShortId(card->fingerprint);
        if (name.size() > 255) throw std::invalid_argument("Device name exceeds 255 bytes");
        TrustStore().remember(card->fingerprint, name);
        std::cout << "Trusted device added: " << SavedDeviceStore::deriveShortId(card->fingerprint) << '\n';
        return;
    }
    if (argc != 3) throw std::invalid_argument("Usage: --trust-remove FINGERPRINT_OR_PREFIX");
    std::string prefix;
    for (auto ch : std::string_view(argv[2])) {
        if (ch == ':') continue;
        if (ch >= 'A' && ch <= 'F') ch = static_cast<char>(ch - 'A' + 'a');
        prefix += ch;
    }
    if (!TrustStore().forgetMatching(prefix)) throw std::invalid_argument("No trusted device matches that fingerprint");
    std::cout << "Trusted device removed\n";
}

#ifdef LANREMOTE_HAS_GUI
bool initializeDesktopHost(std::unique_ptr<lanremote::IScreenCapturer>& capture,
                           std::unique_ptr<lanremote::IInputInjector>& input) {
    lanremote::initializePlatform();
    auto permissions = lanremote::createPermissionChecker();
    if (lanremote::usesWaylandPortal() &&
        (!permissions->canCaptureScreen() || !permissions->canInjectInput())) {
        std::cerr << "Approve screen recording and input control in the Wayland desktop portal.\n";
        permissions->requestScreenCapture();
        const auto deadline = std::chrono::steady_clock::now() + 2min;
        while (!stopHost && std::chrono::steady_clock::now() < deadline &&
               (!permissions->canCaptureScreen() || !permissions->canInjectInput())) {
            std::this_thread::sleep_for(100ms);
        }
        if (stopHost) return false;
    }
    if (!permissions->canCaptureScreen() || !permissions->canInjectInput()) {
        throw std::runtime_error("Host requires screen capture and input injection permission");
    }
    capture = lanremote::createScreenCapturer();
    input = lanremote::createInputInjector();
    return true;
}
#endif

void runHeadlessHost(int argc, char** argv) {
    using namespace lanremote;
    auto config = WanConfigStore().load();
    const char* signalPskFile = nullptr;
    std::string pin;
    std::uint16_t port{17890};
    bool sshOnly = false, wanAllowPin = false, explicitSignal = false;
    for (int i = 2; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--ssh-only") {
            sshOnly = true;
            continue;
        }
        if (option == "--wan-allow-pin") {
            wanAllowPin = parseBoolFlag(i, argc, argv);
            continue;
        }
        if (option == "--wan-bypass-tun") {
            config.bypass_tun_proxy = parseBoolFlag(i, argc, argv);
            continue;
        }
        if (option == "--ssh-tunnel") {
            config.ssh_tunnel_enabled = parseBoolFlag(i, argc, argv);
            continue;
        }
        if (++i == argc) throw std::invalid_argument("Missing value for Host option");
        const std::string_view value = argv[i];
        if (option == "--pin") pin = value;
        else if (option == "--port") port = static_cast<std::uint16_t>(parseNumber(value, 0, 65535, option));
        else if (option == "--ssh-port") config.ssh_port = static_cast<std::uint16_t>(parseNumber(value, 1, 65535, option));
        else if (option == "--signal-server") {
            explicitSignal = true;
            config.signal_host = value;
        } else if (option == "--signal-v6") {
            explicitSignal = true;
            config.signal_ipv6_host = value;
        } else if (option == "--signal-psk-file") {
            signalPskFile = argv[i];
        } else throw std::invalid_argument("Unknown Host option");
    }
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);

    std::unique_ptr<IScreenCapturer> capture;
    std::unique_ptr<IInputInjector> input;
    if (sshOnly) {
        capture = std::make_unique<NullScreenCapturer>();
        input = std::make_unique<NullInputInjector>();
    } else {
#ifdef LANREMOTE_HAS_GUI
        if (pin.size() != 6 || pin.find_first_not_of("0123456789") != pin.npos) {
            throw std::invalid_argument("--pin requires six decimal digits");
        }
        if (!initializeDesktopHost(capture, input)) return;
#else
        throw std::invalid_argument("This build requires --headless-host --ssh-only");
#endif
    }
    const TlsContext identity(defaultConfigDirectory());
    TrustStore trust;
    std::unique_ptr<IPrivacyCurtain> privacy = std::make_unique<NullPrivacyCurtain>();
#if defined(LANREMOTE_HAS_GUI) && defined(__linux__)
    if (!sshOnly) privacy = createPrivacyCurtain(capture.get());
#endif
    SessionHost host(*capture, *input, identity, trust);
    host.setPrivacyCurtain(privacy.get());
    host.setPrivacyModeAllowed(config.privacy_mode_enabled);
    host.setSshOnlyMode(sshOnly);
    host.setSshTunnelConfig({sshOnly || config.ssh_tunnel_enabled, config.ssh_port, 16});
    host.setWanAccessPolicy(!sshOnly && wanAllowPin ? WanAccessPolicy::TrustedOrPin : WanAccessPolicy::TrustedOnly);
    host.start(sshOnly ? std::string{} : std::move(pin), "0.0.0.0", port);

    std::unique_ptr<WanHostRuntime> wanHost;
    if (signalPskFile) {
        signal::Key key{};
        if (const auto* error = signal::readKeyFile(signalPskFile, key)) throw std::runtime_error(error);
        config.psk_hex = keyToHex(key);
        OPENSSL_cleanse(key.data(), key.size());
    }
    if (explicitSignal || (sshOnly && config.enabled)) {
        signal::Key key{};
        const bool configured = (!config.signal_host.empty() || !config.signal_ipv6_host.empty()) &&
            WanConfigStore::parsePskHex(config.psk_hex, key);
        OPENSSL_cleanse(key.data(), key.size());
        if (configured) {
            wanHost = std::make_unique<WanHostRuntime>(identity, host);
            try {
                wanHost->start(config);
            } catch (const std::exception&) {
                if (explicitSignal) throw;
                wanHost.reset();
                std::cerr << "Configured WAN standby could not start\n";
            }
        } else if (explicitSignal) throw std::invalid_argument("WAN standby requires a signal address and a valid PSK");
    }
    OPENSSL_cleanse(config.psk_hex.data(), config.psk_hex.size());

    char name[128]{};
    if (::gethostname(name, sizeof(name) - 1) != 0) name[0] = '\0';
#ifdef __APPLE__
    constexpr auto os = OsType::MacOS;
#else
    constexpr auto os = OsType::Linux;
#endif
    Discovery advertisement;
    const auto& fp = identity.getCertFingerprintSha256();
    advertisement.start({}, DeviceInfo{name[0] ? name : "LanRemote Host", {}, host.port(), os, fp.substr(0, 12)});
    if (sshOnly) {
        const auto reachable = SshTunnelManager::probeLocalSsh(config.ssh_port);
        std::cout << "LanRemote SSH-only Host device=" << SavedDeviceStore::deriveShortId(fp)
                  << " listening on port " << host.port() << " SSH=127.0.0.1:" << config.ssh_port
                  << (reachable ? " (reachable)" : " (unreachable)") << " trusted=" << trust.list().size()
                  << " WAN standby=" << (wanHost ? "enabled" : "disabled") << std::endl;
    } else {
        if (wanHost) {
            const auto st = wanHost->status();
            std::cout << "LanRemote WAN standby device=" << SavedDeviceStore::deriveShortId(fp)
                      << " policy=" << (wanAllowPin ? "trusted_or_pin" : "trusted_only")
                      << " bound_if=" << (st.bound_interface.empty() ? "none" : st.bound_interface) << std::endl;
        }
        std::cout << "LanRemote Host listening on port " << host.port() << std::endl;
    }
    while (!stopHost) {
#if defined(__APPLE__) && defined(LANREMOTE_HAS_GUI)
        if (!sshOnly) {
            if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false) == kCFRunLoopRunFinished) {
                std::this_thread::sleep_for(33ms);
            }
            continue;
        }
#endif
        std::this_thread::sleep_for(100ms);
    }
    if (wanHost) wanHost->stop();
}

} // namespace

int main(int argc, char** argv) {
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif
    const std::string_view option = argc > 1 ? argv[1] : "";
    try {
        if (argc == 2 && option == "--privacy-watchdog") return lanremote::runPlatformPrivacyWatchdog();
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
        if (option == "--ssh-proxy") {
            runProxy(argc, argv);
            return 0;
        }
        if (option == "--trust-add" || option == "--trust-list" || option == "--trust-remove") {
            runTrust(argc, argv, option);
            return 0;
        }
        if (option == "--headless-host") {
            runHeadlessHost(argc, argv);
            return 0;
        }
#ifdef LANREMOTE_HAS_GUI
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
        std::cout << "Desktop Host: lanremote --headless-host --pin PIN [--port 17890] "
                     "[--ssh-tunnel [0|1]] [--ssh-port 22] [--wan-allow-pin [0|1]]\n";
#endif
        std::cout << "Usage: lanremote [--version | --discover | --wan-id]\n"
                     "SSH proxy: lanremote --ssh-proxy [--device] TARGET [--mode auto|lan|wan] [--timeout 15]\n"
                     "SSH Host: lanremote --headless-host --ssh-only [--port 17890] [--ssh-port 22]\n"
                     "Host WAN options: [--signal-server HOST] [--signal-v6 ADDRESS] "
                     "[--signal-psk-file PATH] [--wan-bypass-tun [0|1]]\n"
                     "Trust: lanremote --trust-add FINGERPRINT_OR_CARD [--name NAME] | "
                     "--trust-list | --trust-remove FINGERPRINT_OR_PREFIX\n";
        std::cout << "WAN probe: lanremote --wan-probe --signal-server HOST [--signal-v6 ADDRESS] "
                     "--signal-psk-file PATH [--wan-id DEVICE_ID] [--wan-bypass-tun [0|1]] [--wan-wait SECONDS]\n";
        return argc == 1 || option == "--help" ? 0 : 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
