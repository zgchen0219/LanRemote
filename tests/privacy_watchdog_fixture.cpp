#include "core/privacy_watchdog.hpp"

#include <fstream>
#include <nlohmann/json.hpp>
#include <string_view>
#include <unistd.h>

int main(int argc, char** argv) {
    using namespace lanremote;
    if (argc == 2 && std::string_view(argv[1]) == "--privacy-watchdog") {
        return runPrivacyWatchdogLoop(STDIN_FILENO, STDOUT_FILENO, [](const nlohmann::json& snapshot) {
            std::ofstream marker(snapshot.at("marker").get<std::string>());
            marker << snapshot.at("values").dump();
            return static_cast<bool>(marker);
        });
    }
    if (argc != 3) return 2;
    PrivacyWatchdogClient watchdog({argv[0], "--privacy-watchdog"});
    if (!watchdog.arm({{"marker", argv[2]}, {"values", {0}}}) ||
        !watchdog.arm({{"marker", argv[2]}, {"values", {7, 9, true}}})) return 3;
    if (std::string_view(argv[1]) == "--disarm") {
        watchdog.disarm();
        return 0;
    }
    if (std::string_view(argv[1]) != "--parent" || write(STDOUT_FILENO, "OK\n", 3) != 3) return 4;
    for (;;) pause();
}
