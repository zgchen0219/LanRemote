#include "core/privacy_watchdog.hpp"
#include "core/wayland_support.hpp"
#include "platform/interfaces.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef LANREMOTE_HAS_DBUS
#include <dbus/dbus.h>
#endif
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
#include "platform/linux/x11_error_trap.hpp"
#include <X11/keysym.h>
#include <X11/extensions/Xrandr.h>
#endif

extern char** environ;

namespace lanremote {
namespace {

using Json = nlohmann::json;
using namespace std::chrono_literals;

std::string_view environment(const char* variable) {
    const auto* value = std::getenv(variable);
    return value ? value : "";
}

std::optional<std::string> runTool(std::initializer_list<std::string> command) {
    int pipe[2];
    if (pipe2(pipe, O_CLOEXEC) != 0) return {};
    if (pipe[0] <= STDERR_FILENO || pipe[1] <= STDERR_FILENO) {
        for (auto& fd : pipe) {
            if (fd > STDERR_FILENO) continue;
            const auto copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            close(fd);
            fd = copy;
        }
    }
    pid_t child{};
    bool started = false;
    posix_spawn_file_actions_t actions;
    if (pipe[0] >= 0 && pipe[1] >= 0 && posix_spawn_file_actions_init(&actions) == 0) {
        std::vector<char*> argv;
        for (const auto& arg : command) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        if (posix_spawn_file_actions_adddup2(&actions, pipe[1], STDOUT_FILENO) == 0 &&
            posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
            posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0) {
            // The watchdog installs PDEATHSIG for its own parent. Tools use their default signal mask.
            started = posix_spawnp(&child, argv.front(), &actions, nullptr, argv.data(), environ) == 0;
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    if (pipe[1] >= 0) close(pipe[1]);
    std::string output;
    bool eof = false;
    const auto deadline = std::chrono::steady_clock::now() + 1500ms;
    int status{};
    if (started) {
        while (std::chrono::steady_clock::now() < deadline) {
            if (eof) {
                if (waitpid(child, &status, WNOHANG) == child) {
                    close(pipe[0]);
                    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return output;
                    return {};
                }
                std::this_thread::sleep_for(2ms);
                continue;
            }
            pollfd ready{pipe[0], POLLIN, 0};
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining <= 0ms) break;
            const auto status = poll(&ready, 1, static_cast<int>(remaining.count()));
            if (status < 0 && errno == EINTR) continue;
            if (status <= 0) break;
            std::array<char, 2048> buffer{};
            const auto bytes = read(pipe[0], buffer.data(), buffer.size());
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes < 0) break;
            eof = bytes == 0;
            output.append(buffer.data(), static_cast<std::size_t>(bytes));
            if (output.size() > 64 * 1024) break;
        }
        kill(child, SIGKILL);
        while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    }
    if (pipe[0] >= 0) close(pipe[0]);
    return {};
}

std::string_view trim(std::string_view text) {
    const auto pos = text.find_first_not_of(" \t\r\n");
    if (pos == std::string_view::npos) return {};
    return text.substr(pos, text.find_last_not_of(" \t\r\n") - pos + 1);
}

std::optional<std::pair<std::string, std::string>> wirePlumberSink(std::string name) {
    const auto info = runTool({"wpctl", "inspect", name});
    if (!info || !info->starts_with("id ")) return {};
    const auto comma = info->find(',');
    if (comma == std::string::npos) return {};
    const auto id = info->substr(3, comma - 3);
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) return {};
    const auto pos = info->find("object.serial = ");
    if (pos == std::string::npos) return {};
    auto begin = pos + std::string_view("object.serial = ").size();
    std::string serial;
    if (begin < info->size() && (*info)[begin] == '"') {
        ++begin;
        const auto end = info->find('"', begin);
        if (end == std::string::npos) return {};
        serial = info->substr(begin, end - begin);
    } else {
        const auto end = info->find_first_not_of("0123456789", begin);
        serial = info->substr(begin, end == std::string::npos ? std::string::npos : end - begin);
    }
    if (serial.empty() || serial.find_first_not_of("0123456789") != std::string::npos) return {};
    return {{id, serial}};
}

Json audioSnapshot() {
    if (const auto sink = wirePlumberSink("@DEFAULT_AUDIO_SINK@")) {
        if (const auto volume = runTool({"wpctl", "get-volume", sink->first}); volume && volume->starts_with("Volume: ")) {
            return {{"tool", "wpctl"}, {"sink", sink->first}, {"serial", sink->second},
                    {"was_muted", volume->find("[MUTED]") != std::string::npos}};
        }
    }
    if (const auto name = runTool({"pactl", "get-default-sink"})) {
        const auto sink = std::string(trim(*name));
        if (!sink.empty() && !sink.starts_with('-') && sink.find_first_of(" \t\r\n") == std::string::npos) {
            if (const auto state = runTool({"pactl", "get-sink-mute", sink})) {
                const auto mute = trim(*state);
                if (mute == "Mute: yes" || mute == "Mute: no") {
                    return {{"tool", "pactl"}, {"sink", sink}, {"was_muted", mute == "Mute: yes"}};
                }
            }
        }
    }
    return {};
}

bool applyAudio(const Json& audio, bool mute) {
    if (audio.is_null()) return true;
    const auto sink = audio.at("sink").get<std::string>();
    if (sink.empty() || sink.starts_with('-')) return false;
    const auto target = privacyMuteTarget(audio.at("was_muted").get<bool>(), mute) ? "1" : "0";
    if (audio.at("tool") == "wpctl") {
        const auto current = wirePlumberSink(sink);
        return current && current->second == audio.at("serial").get<std::string>() &&
            runTool({"wpctl", "set-mute", sink, target}).has_value();
    }
    return audio.at("tool") == "pactl" && runTool({"pactl", "set-sink-mute", sink, target}).has_value();
}

#if defined(LANREMOTE_HAS_DBUS) || defined(LANREMOTE_PRIVACY_HAS_XRANDR)
bool blackRamp(const Json& ramp) {
    return ramp.is_array() && ramp.size() == 3 && std::ranges::all_of(ramp, [](const Json& channel) {
        return channel.is_array() && channel.size() >= 2 &&
               std::ranges::all_of(channel, [](const Json& value) { return value == 0; });
    });
}
#endif

#ifdef LANREMOTE_HAS_DBUS
struct BusCloser {
    void operator()(DBusConnection* bus) const {
        dbus_connection_close(bus);
        dbus_connection_unref(bus);
    }
};
using Bus = std::unique_ptr<DBusConnection, BusCloser>;
using Message = std::unique_ptr<DBusMessage, decltype(&dbus_message_unref)>;
constexpr auto mutterName = "org.gnome.Mutter.DisplayConfig";
constexpr auto mutterPath = "/org/gnome/Mutter/DisplayConfig";
constexpr auto logindName = "org.freedesktop.login1";
constexpr auto logindPath = "/org/freedesktop/login1";

Bus connectBus(DBusBusType type) {
    static const bool initialized = dbus_threads_init_default();
    if (!initialized) return {};
    Bus bus(dbus_bus_get_private(type, nullptr));
    if (bus) dbus_connection_set_exit_on_disconnect(bus.get(), FALSE);
    return bus;
}

Message method(const char* destination, const char* path, const char* interface, const char* member) {
    return {dbus_message_new_method_call(destination, path, interface, member), &dbus_message_unref};
}

Message send(DBusConnection* bus, const Message& request) {
    return {bus && request ? dbus_connection_send_with_reply_and_block(bus, request.get(), 750, nullptr) : nullptr,
            &dbus_message_unref};
}

Message mutter(DBusConnection* bus, const char* member) {
    return send(bus, method(mutterName, mutterPath, mutterName, member));
}

template<typename T>
bool readBasic(DBusMessageIter& iter, int type, T& result) {
    if (dbus_message_iter_get_arg_type(&iter) != type) return false;
    dbus_message_iter_get_basic(&iter, &result);
    dbus_message_iter_next(&iter);
    return true;
}

struct MutterResources {
    dbus_uint32_t serial{};
    std::vector<std::pair<dbus_uint32_t, dbus_int64_t>> active;
};

std::optional<MutterResources> mutterResources(DBusConnection* bus) {
    auto reply = mutter(bus, "GetResources");
    DBusMessageIter root;
    MutterResources result;
    if (!reply || !dbus_message_iter_init(reply.get(), &root) ||
        !readBasic(root, DBUS_TYPE_UINT32, result.serial) || dbus_message_iter_get_arg_type(&root) != DBUS_TYPE_ARRAY) return {};
    DBusMessageIter entries;
    dbus_message_iter_recurse(&root, &entries);
    while (dbus_message_iter_get_arg_type(&entries) == DBUS_TYPE_STRUCT) {
        DBusMessageIter fields;
        dbus_message_iter_recurse(&entries, &fields);
        dbus_uint32_t id{};
        dbus_int64_t hardware{};
        dbus_int32_t x{}, y{}, width{}, height{}, mode{};
        if (!readBasic(fields, DBUS_TYPE_UINT32, id) || !readBasic(fields, DBUS_TYPE_INT64, hardware) ||
            !readBasic(fields, DBUS_TYPE_INT32, x) || !readBasic(fields, DBUS_TYPE_INT32, y) ||
            !readBasic(fields, DBUS_TYPE_INT32, width) || !readBasic(fields, DBUS_TYPE_INT32, height) ||
            !readBasic(fields, DBUS_TYPE_INT32, mode)) return {};
        if (mode >= 0 && width > 0 && height > 0) result.active.emplace_back(id, hardware);
        dbus_message_iter_next(&entries);
    }
    return result;
}

Json mutterGamma(DBusConnection* bus, dbus_uint32_t serial, dbus_uint32_t crtc) {
    auto request = method(mutterName, mutterPath, mutterName, "GetCrtcGamma");
    if (!request || !dbus_message_append_args(request.get(), DBUS_TYPE_UINT32, &serial, DBUS_TYPE_UINT32, &crtc,
                                               DBUS_TYPE_INVALID)) return {};
    auto reply = send(bus, request);
    DBusMessageIter fields;
    if (!reply || !dbus_message_iter_init(reply.get(), &fields)) return {};
    auto ramp = Json::array();
    for (int i = 0; i < 3; ++i) {
        if (dbus_message_iter_get_arg_type(&fields) != DBUS_TYPE_ARRAY ||
            dbus_message_iter_get_element_type(&fields) != DBUS_TYPE_UINT16) return {};
        DBusMessageIter values;
        dbus_message_iter_recurse(&fields, &values);
        const dbus_uint16_t* data{};
        int size{};
        dbus_message_iter_get_fixed_array(&values, &data, &size);
        if (size < 2 || size > 65536) return {};
        ramp.push_back(std::vector<dbus_uint16_t>(data, data + size));
        dbus_message_iter_next(&fields);
    }
    return ramp;
}

bool mutterSetGamma(DBusConnection* bus, dbus_uint32_t serial, dbus_uint32_t crtc, const Json& ramp, bool black) {
    auto request = method(mutterName, mutterPath, mutterName, "SetCrtcGamma");
    if (!request) return false;
    DBusMessageIter fields;
    dbus_message_iter_init_append(request.get(), &fields);
    if (!dbus_message_iter_append_basic(&fields, DBUS_TYPE_UINT32, &serial) ||
        !dbus_message_iter_append_basic(&fields, DBUS_TYPE_UINT32, &crtc)) return false;
    for (const auto& channel : ramp) {
        const auto values = black ? std::vector<dbus_uint16_t>(channel.size()) : channel.get<std::vector<dbus_uint16_t>>();
        const auto* ptr = values.data();
        DBusMessageIter array;
        if (!dbus_message_iter_open_container(&fields, DBUS_TYPE_ARRAY, DBUS_TYPE_UINT16_AS_STRING, &array) ||
            !dbus_message_iter_append_fixed_array(&array, DBUS_TYPE_UINT16, &ptr, static_cast<int>(values.size())) ||
            !dbus_message_iter_close_container(&fields, &array)) return false;
    }
    return static_cast<bool>(send(bus, request));
}

std::string logindSession(DBusConnection* bus) {
    auto request = method(logindName, logindPath, "org.freedesktop.login1.Manager", "GetSessionByPID");
    dbus_uint32_t pid = static_cast<dbus_uint32_t>(getpid());
    if (!request || !dbus_message_append_args(request.get(), DBUS_TYPE_UINT32, &pid, DBUS_TYPE_INVALID)) return {};
    auto reply = send(bus, request);
    if (!reply && !environment("XDG_SESSION_ID").empty()) {
        const auto* id = std::getenv("XDG_SESSION_ID");
        request = method(logindName, logindPath, "org.freedesktop.login1.Manager", "GetSession");
        if (request && dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &id, DBUS_TYPE_INVALID)) {
            reply = send(bus, request);
        }
    }
    const char* path{};
    if (!reply || !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_OBJECT_PATH, &path, DBUS_TYPE_INVALID)) return {};
    return path;
}

bool setBrightness(DBusConnection* bus, const std::string& session, const std::string& name, dbus_uint32_t value) {
    if (session.empty() || name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) return false;
    auto request = method(logindName, session.c_str(), "org.freedesktop.login1.Session", "SetBrightness");
    const char* subsystem = "backlight";
    const char* device = name.c_str();
    if (!request || !dbus_message_append_args(request.get(), DBUS_TYPE_STRING, &subsystem, DBUS_TYPE_STRING, &device,
                                             DBUS_TYPE_UINT32, &value, DBUS_TYPE_INVALID) || !send(bus, request)) {
        return false;
    }
    unsigned actual{};
    return static_cast<bool>(std::ifstream(std::filesystem::path("/sys/class/backlight") / name / "brightness") >> actual)
        && actual == value;
}

std::optional<bool> gnomeLocked(DBusConnection* bus) {
    const auto reply = send(bus, method("org.gnome.ScreenSaver", "/org/gnome/ScreenSaver", "org.gnome.ScreenSaver", "GetActive"));
    dbus_bool_t active{};
    if (!reply || !dbus_message_get_args(reply.get(), nullptr, DBUS_TYPE_BOOLEAN, &active, DBUS_TYPE_INVALID)) return {};
    return active != 0;
}

Json backlightSnapshot(DBusConnection* bus) {
    auto result = Json::array();
    const auto session = logindSession(bus);
    if (session.empty()) return result;
    std::error_code error;
    for (const auto& item : std::filesystem::directory_iterator("/sys/class/backlight", error)) {
        unsigned brightness{}, maximum{};
        if (std::ifstream(item.path() / "brightness") >> brightness &&
            std::ifstream(item.path() / "max_brightness") >> maximum && maximum > 0 && brightness <= maximum) {
            result.push_back({{"device", item.path().filename().string()}, {"brightness", brightness}, {"session", session}});
        }
    }
    return result;
}
#endif

#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
using XDisplay = std::unique_ptr<Display, decltype(&XCloseDisplay)>;

XDisplay openX() { return {XOpenDisplay(nullptr), &XCloseDisplay}; }

Json xrandrSnapshot(Display* display, const PrivacyEnableOptions& options) {
    auto result = Json::array();
    if (!display) return result;
    x11::RequestErrorTrap trap(display);
    const auto root = DefaultRootWindow(display);
    const std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)> resources(
        XRRGetScreenResourcesCurrent(display, root), &XRRFreeScreenResources);
    if (!resources) return result;

    for (int i = 0; i < resources->ncrtc; ++i) {
        const auto crtc = resources->crtcs[i];
        const std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)> info(
            XRRGetCrtcInfo(display, resources.get(), crtc), &XRRFreeCrtcInfo);
        if (!info) return Json::array();
        if (!info->mode || !info->noutput) continue;
        const std::vector<RROutput> outputs(info->outputs, info->outputs + info->noutput);
        if (!options.all_displays && crtc != options.active_display_id &&
            std::ranges::find(outputs, options.active_display_id) == outputs.end()) continue;

        const std::unique_ptr<XRRCrtcGamma, decltype(&XRRFreeGamma)> gamma(XRRGetCrtcGamma(display, crtc), &XRRFreeGamma);
        if (!gamma || gamma->size < 2 || gamma->size > 65536) return Json::array();
        auto ramp = Json::array();
        for (const auto* data : {gamma->red, gamma->green, gamma->blue}) {
            ramp.push_back(std::vector<unsigned short>(data, data + gamma->size));
        }
        result.push_back({{"crtc", crtc}, {"ramp", std::move(ramp)}, {"outputs", outputs}});
    }
    return trap.sync() ? result : Json::array();
}

bool xrandrSet(Display* display, const Json& items, bool black) {
    if (!display) return false;
    x11::RequestErrorTrap trap(display);
    bool ok = true;
    for (const auto& item : items) {
        const auto crtc = item.at("crtc").get<RRCrtc>();
        const auto& ramp = item.at("ramp");
        const auto size = XRRGetCrtcGammaSize(display, crtc);
        if (size < 2 || ramp.size() != 3 || std::ranges::any_of(ramp, [size](const Json& channel) {
            return channel.size() != static_cast<std::size_t>(size);
        })) {
            ok = false;
            continue;
        }
        const std::unique_ptr<XRRCrtcGamma, decltype(&XRRFreeGamma)> gamma(XRRAllocGamma(size), &XRRFreeGamma);
        if (!gamma) {
            ok = false;
            continue;
        }
        std::array<unsigned short*, 3> channels{gamma->red, gamma->green, gamma->blue};
        for (std::size_t i = 0; i < channels.size(); ++i) {
            if (black) std::fill_n(channels[i], size, 0);
            else std::ranges::copy(ramp[i].get<std::vector<unsigned short>>(), channels[i]);
        }
        XRRSetCrtcGamma(display, crtc, gamma.get());
        const std::unique_ptr<XRRCrtcGamma, decltype(&XRRFreeGamma)> verify(XRRGetCrtcGamma(display, crtc), &XRRFreeGamma);
        ok = verify && verify->size == size && std::equal(verify->red, verify->red + size, gamma->red) &&
            std::equal(verify->green, verify->green + size, gamma->green) &&
            std::equal(verify->blue, verify->blue + size, gamma->blue) && ok;
    }
    return trap.sync() && ok;
}

bool grabEscape(Display* display, bool grab) {
    if (!display) return false;
    x11::RequestErrorTrap trap(display);
    const auto key = XKeysymToKeycode(display, XK_Escape);
    if (!key) return false;
    const auto root = DefaultRootWindow(display);
    for (const auto modifier : {0, LockMask, Mod2Mask, LockMask | Mod2Mask}) {
        const auto mask = ControlMask | Mod1Mask | modifier;
        if (grab) XGrabKey(display, key, mask, root, False, GrabModeAsync, GrabModeAsync);
        else XUngrabKey(display, key, mask, root);
    }
    return trap.sync();
}
#endif

bool onlyBuiltinConnected() {
    std::error_code error;
    unsigned builtIn{};
    for (const auto& item : std::filesystem::directory_iterator("/sys/class/drm", error)) {
        std::string state;
        if (!(std::ifstream(item.path() / "status") >> state) || state != "connected") continue;
        const auto name = item.path().filename().string();
        if (name.find("-eDP-") == std::string::npos && name.find("-LVDS-") == std::string::npos &&
            name.find("-DSI-") == std::string::npos) return false;
        ++builtIn;
    }
    return builtIn == 1;
}

bool ddcCandidate() {
    bool bus{};
    std::error_code error;
    for (const auto& item : std::filesystem::directory_iterator("/dev", error)) {
        if (item.path().filename().string().starts_with("i2c-") && access(item.path().c_str(), R_OK | W_OK) == 0) {
            bus = true;
            break;
        }
    }
    return bus && runTool({"ddcutil", "--version"}).has_value();
}

Json visualSnapshot(const PrivacyEnableOptions& options) {
    Json snapshot{{"platform", "linux"}, {"backend", "none"}, {"gamma", Json::array()},
                  {"backlight", Json::array()}, {"audio", nullptr}};
    const auto session = detectLinuxSessionKind(environment("XDG_SESSION_TYPE"), environment("WAYLAND_DISPLAY"),
                                                environment("DISPLAY"));
    if (session == LinuxSessionKind::X11) {
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
        const auto display = openX();
        snapshot["gamma"] = xrandrSnapshot(display.get(), options);
        if (!snapshot["gamma"].empty()) snapshot["backend"] = "x11-xrandr-gamma";
#endif
    } else if (session == LinuxSessionKind::Wayland) {
#ifdef LANREMOTE_HAS_DBUS
        // PipeWire node IDs cannot be used as Mutter CRTC IDs.
        const auto bus = connectBus(DBUS_BUS_SESSION);
        const auto locked = gnomeLocked(bus.get());
        snapshot["watch_gnome_lock"] = locked.has_value();
        if (options.all_displays && locked != true) {
            if (const auto resources = mutterResources(bus.get())) {
                for (const auto& [id, hardware] : resources->active) {
                    auto ramp = mutterGamma(bus.get(), resources->serial, id);
                    if (ramp.is_null()) {
                        snapshot["gamma"].clear();
                        break;
                    }
                    snapshot["gamma"].push_back({{"crtc", id}, {"hardware", hardware}, {"ramp", std::move(ramp)}});
                }
                if (!snapshot["gamma"].empty()) snapshot["backend"] = "wayland-mutter-gamma";
            }
        }
#endif
    }

#ifdef LANREMOTE_HAS_DBUS
    if (session != LinuxSessionKind::Unknown && options.all_displays) {
        const auto bus = connectBus(DBUS_BUS_SYSTEM);
        if (snapshot["backend"] != "none" || onlyBuiltinConnected()) {
            snapshot["backlight"] = backlightSnapshot(bus.get());
        }
        if (snapshot["backend"] == "none" && !snapshot["backlight"].empty()) {
            const auto sessionBus = session == LinuxSessionKind::Wayland ? connectBus(DBUS_BUS_SESSION) : Bus{};
            const auto locked = session == LinuxSessionKind::Wayland ? gnomeLocked(sessionBus.get()) : std::optional<bool>{false};
            if (session == LinuxSessionKind::Wayland && !snapshot.contains("watch_gnome_lock")) {
                snapshot["watch_gnome_lock"] = locked.has_value();
            }
            if (locked != true) {
                snapshot["backend"] = "linux-logind-backlight";
            }
        }
    }
#else
    static_cast<void>(onlyBuiltinConnected);
#endif
    static_cast<void>(options);
    snapshot["wayland"] = session == LinuxSessionKind::Wayland;
    return snapshot;
}

#ifdef LANREMOTE_HAS_DBUS
bool applyMutter(const Json& snapshot, bool black) {
    const auto bus = connectBus(DBUS_BUS_SESSION);
    const auto resources = mutterResources(bus.get());
    if (!resources) return false;
    bool ok = true;
    for (const auto& entry : snapshot.at("gamma")) {
        const auto hardware = entry.at("hardware").get<dbus_int64_t>();
        const auto saved = entry.at("crtc").get<dbus_uint32_t>();
        const auto target = std::ranges::find_if(resources->active, [hardware, saved](const auto& id) {
            // Hardware identifiers, when supplied, survive Mutter serial changes.
            return hardware > 0 ? id.second == hardware : id.first == saved;
        });
        if (target == resources->active.end()) {
            ok = !black && ok;
            continue;
        }
        const auto& ramp = entry.at("ramp");
        if (!mutterSetGamma(bus.get(), resources->serial, target->first, ramp, black) ||
            (black && !blackRamp(mutterGamma(bus.get(), resources->serial, target->first)))) ok = false;
    }
    return ok;
}


#endif

bool applyVisual(const Json& snapshot, bool black) {
    const auto backend = snapshot.at("backend").get<std::string>();
    bool ok = backend == "none";
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
    if (backend == "x11-xrandr-gamma") {
        const auto display = openX();
        ok = xrandrSet(display.get(), snapshot.at("gamma"), black);
    }
#endif
#ifdef LANREMOTE_HAS_DBUS
    if (backend == "wayland-mutter-gamma") ok = applyMutter(snapshot, black);
    if (!snapshot.at("backlight").empty()) {
        if (backend == "linux-logind-backlight") ok = true;
        const auto bus = connectBus(DBUS_BUS_SYSTEM);
        for (const auto& item : snapshot.at("backlight")) {
            const auto applied = setBrightness(bus.get(), item.at("session").get<std::string>(),
                item.at("device").get<std::string>(), black ? 0 : item.at("brightness").get<dbus_uint32_t>());
            if (!black || backend == "linux-logind-backlight") ok = applied && ok;
        }
    }
#endif
    static_cast<void>(black);
    return ok;
}

class LinuxCurtain final : public IPrivacyCurtain {
public:
    ~LinuxCurtain() override { disable(); }

    PrivacyCapabilities capabilities() const override {
        const auto snapshot = visualSnapshot({});
        const auto backend = snapshot.at("backend").get<std::string>();
        auto detail = std::string{};
        if (backend == "none") {
            detail = snapshot.at("wayland").get<bool>() && ddcCandidate() ? "DDC/CI found, but zero brightness and contrast cannot guarantee physical black"
                                    : "No usable hardware gamma or internal-panel backlight";
        }
        return {backend != "none", false, backend, false, !audioSnapshot().is_null(), detail};
    }

    PrivacyApplyResult enable(const PrivacyEnableOptions& options, EscapeCallback escape) override {
        std::lock_guard lock(mutex_);
        disableLocked();
        auto snapshot = visualSnapshot(options);
        const auto backend = snapshot.at("backend").get<std::string>();
        if (backend == "none") return {false, false, false, false, backend, "unsupported",
            "No confirmed black-screen backend with a local escape path for the selected outputs"};
        const bool wayland = snapshot.at("wayland").get<bool>();
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
        optionsForMonitor_ = options;
        if (!wayland) {
            escapeDisplay_ = openX();
            if (!grabEscape(escapeDisplay_.get(), true)) {
                escapeDisplay_.reset();
                return {false, false, false, false, backend, "error", "Ctrl+Alt+Escape could not be registered"};
            }
        }
#else
        if (!wayland) return {false, false, false, false, backend, "unsupported", "X11 hotkey unavailable"};
#endif
        if (options.mute_audio) snapshot["audio"] = audioSnapshot();
        if (!watchdog_.arm(snapshot)) {
            disableLocked();
            return {false, false, false, false, backend, "error", "Privacy watchdog did not acknowledge the snapshot"};
        }

        snapshot_ = std::move(snapshot);
        if (!applyVisual(snapshot_, true)) {
            disableLocked();
            return {false, false, false, false, backend, "error", "The display rejected the privacy setting"};
        }
        bool muted = false;
        if (options.mute_audio && !snapshot_["audio"].is_null()) {
            // Keep visual privacy active even if audio mute fails (matching macOS); the
            // armed watchdog snapshot ensures any late/partial audio write is still restored.
            muted = watchdog_.muteAudio();
        }
        active_.store(true);
        worker_ = std::jthread([this, wayland, escape = std::move(escape)](std::stop_token stop) {
            try {
                if (!monitor(wayland, stop) || stop.stop_requested()) return;
            } catch (...) {
                if (stop.stop_requested()) return;
            }
            // Host owns the session. Deliver from outside the monitor so disable can join it.
            if (escape) std::thread([escape] { escape("local_hotkey_or_display_change"); }).detach();
        });
        return {true, true, false, muted, backend, "user_toggle",
                options.mute_audio && !muted ? "Default sink could not be muted" : ""};
    }

    void disable() noexcept override {
        std::lock_guard lock(mutex_);
        disableLocked();
    }

    bool isActive() const noexcept override { return active_.load(); }

private:
    bool monitor(bool wayland, std::stop_token stop) {
#ifdef LANREMOTE_HAS_DBUS
        const auto bus = wayland ? connectBus(DBUS_BUS_SESSION) : Bus{};
        const bool watchGnomeLock = wayland && snapshot_.value("watch_gnome_lock", false);
        unsigned gnomeLockMisses = 0;
#endif
        auto checkAt = std::chrono::steady_clock::now();
        while (!stop.stop_requested()) {
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
            if (!wayland && escapeDisplay_) {
                while (XPending(escapeDisplay_.get())) {
                    XEvent event;
                    XNextEvent(escapeDisplay_.get(), &event);
                    if (event.type == KeyPress && !event.xkey.send_event) return true;
                }
            }
#endif
            const auto now = std::chrono::steady_clock::now();
            if (now >= checkAt) {
                checkAt = now + 2s;
#ifdef LANREMOTE_HAS_DBUS
                if (watchGnomeLock) {
                    const auto locked = gnomeLocked(bus.get());
                    if (locked == true) return true;
                    if (!locked.has_value()) {
                        if (++gnomeLockMisses >= 3) return true;
                    } else {
                        gnomeLockMisses = 0;
                    }
                }
                if (snapshot_.at("backend") == "wayland-mutter-gamma" && !refreshMutter(bus.get())) return true;
#endif
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
                if (!wayland && snapshot_.at("backend") == "x11-xrandr-gamma") {
                    const auto current = xrandrSnapshot(escapeDisplay_.get(), optionsForMonitor_);
                    if (current.size() != snapshot_["gamma"].size()) return true;
                    for (const auto& item : current) {
                        const auto found = std::ranges::find_if(snapshot_["gamma"], [&](const Json& previous) {
                            return item["crtc"] == previous["crtc"] && item["outputs"] == previous["outputs"];
                        });
                        if (found == snapshot_["gamma"].end() || item["ramp"].size() != (*found)["ramp"].size()) return true;
                    }
                    if (std::ranges::any_of(current, [](const Json& item) { return !blackRamp(item.at("ramp")); }) &&
                        !xrandrSet(escapeDisplay_.get(), snapshot_["gamma"], true)) return true;
                }
#endif
                if (snapshot_.at("backend") == "linux-logind-backlight" && !onlyBuiltinConnected()) return true;
            }
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any wait;
            wait.wait_for(lock, stop, wayland ? 250ms : 40ms, [] { return false; });
        }
        return false;
    }

#ifdef LANREMOTE_HAS_DBUS
    bool refreshMutter(DBusConnection* bus) {
        const auto resources = mutterResources(bus);
        if (!resources || resources->active.empty()) return false;
        auto next = snapshot_;
        bool changed = false;
        for (const auto& [id, hardware] : resources->active) {
            const auto ramp = mutterGamma(bus, resources->serial, id);
            if (ramp.is_null()) return false;
            const auto existing = std::ranges::find_if(next["gamma"], [&](const Json& entry) {
                return hardware > 0 ? entry.at("hardware") == hardware : entry.at("crtc") == id;
            });
            if (existing == next["gamma"].end()) {
                next["gamma"].push_back({{"crtc", id}, {"hardware", hardware}, {"ramp", ramp}});
                changed = true;
            }
            if (changed && !watchdog_.arm(next)) return false;
            if (changed) {
                snapshot_ = next;
                changed = false;
            }
            if (!blackRamp(ramp) && !mutterSetGamma(bus, resources->serial, id, ramp, true)) return false;
        }
        return true;
    }
#endif

    void disableLocked(bool recoverThroughWatchdog = false) noexcept {
        active_.store(false);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
        if (escapeDisplay_) {
            grabEscape(escapeDisplay_.get(), false);
            escapeDisplay_.reset();
        }
#endif
        if (!snapshot_.is_null()) {
            bool ok{};
            if (!recoverThroughWatchdog) {
                try { ok = restorePrivacySnapshot(snapshot_); } catch (...) {}
            }
            if (ok) watchdog_.disarm();
            else watchdog_.recover();
            snapshot_ = nullptr;
        }
    }

    std::mutex mutex_;
    std::atomic_bool active_{};
    Json snapshot_;
    PrivacyWatchdogClient watchdog_;
    std::jthread worker_;
#ifdef LANREMOTE_PRIVACY_HAS_XRANDR
    XDisplay escapeDisplay_{nullptr, &XCloseDisplay};
    PrivacyEnableOptions optionsForMonitor_{};
#endif
};
} // namespace

bool restorePrivacySnapshot(const nlohmann::json& snapshot) {
    if (snapshot.value("platform", "") != "linux") return false;
    bool visual = false;
    bool audio = false;
    try { visual = applyVisual(snapshot, false); } catch (...) {}
    try { audio = applyAudio(snapshot.at("audio"), false); } catch (...) {}
    return visual && audio;
}

bool muteLinuxPrivacySnapshotAudio(const nlohmann::json& snapshot) {
    return snapshot.value("platform", "") == "linux" && applyAudio(snapshot.at("audio"), true);
}

namespace x11 {
std::unique_ptr<IPrivacyCurtain> createPrivacyCurtain(IScreenCapturer* capture) {
    if (!capture) return std::make_unique<NullPrivacyCurtain>();
    return std::make_unique<LinuxCurtain>();
}
} // namespace x11
} // namespace lanremote
