#include "signal_server.hpp"

#include <charconv>
#include <csignal>
#include <cstdio>
#include <string_view>
#include <openssl/crypto.h>

namespace {
volatile std::sig_atomic_t stopping{};
void onSignal(int) { stopping = 1; }

bool parsePort(std::string_view text, std::uint16_t& port) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), port);
    return error == std::errc{} && end == text.data() + text.size() && port != 0;
}

template<class T>
bool parseUnsigned(std::string_view text, T& out, T maxValue) {
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size() && out <= maxValue;
}

int usage() {
    std::fputs("Usage: lanremote-signal --psk-file PATH [--port PORT] [--aux-port PORT] "
               "[--bind-v4 ADDRESS] [--bind-v6 ADDRESS] [--allow-v4-only] "
               "[--relay-kbps KBPS] [--relay-max-sessions COUNT]\n", stderr);
    return 2;
}
}

int main(int argc, char** argv) {
    using namespace lanremote::signal;
    ServerOptions options;
    const char* keyFile = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--allow-v4-only") {
            options.allowV4Only = true;
            continue;
        }
        if (++i >= argc) return usage();
        if (option == "--psk-file") keyFile = argv[i];
        else if (option == "--bind-v4") options.bindV4 = argv[i];
        else if (option == "--bind-v6") options.bindV6 = argv[i];
        else if (option == "--port") {
            if (!parsePort(argv[i], options.port)) return usage();
        } else if (option == "--aux-port") {
            if (!parsePort(argv[i], options.auxPort)) return usage();
        } else if (option == "--relay-kbps") {
            if (!parseUnsigned<std::uint32_t>(argv[i], options.relayKbps, 1000000)) return usage();
        } else if (option == "--relay-max-sessions") {
            if (!parseUnsigned<std::uint16_t>(argv[i], options.maxRelaySessions,
                                              static_cast<std::uint16_t>(SignalServer::maxRelayCapacity))) return usage();
        } else return usage();
    }
    if (!keyFile) return usage();
    Key key{};
    if (const auto* failure = readKeyFile(keyFile, key)) {
        std::fprintf(stderr, "%s\n", failure);
        return 1;
    }
    SignalServer server(key);
    OPENSSL_cleanse(key.data(), key.size());
    if (!server.open(options)) {
        std::fputs("Could not open signaling sockets\n", stderr);
        return 1;
    }
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    while (!stopping) {
        if (!server.serveOnce(1000)) {
            std::fputs("Signaling event loop failed\n", stderr);
            return 1;
        }
    }
    return 0;
}
