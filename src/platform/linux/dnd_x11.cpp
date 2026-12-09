#include "core/protocol.hpp"
#include "platform/linux/x11_backend.hpp"
#include "platform/linux/x11_error_trap.hpp"

#include <X11/Xatom.h>
#include <X11/extensions/XTest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <charconv>
#include <cmath>
#include <thread>

namespace lanremote::x11 {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct XdndAtoms {
    explicit XdndAtoms(Display* display)
        : aware(atom(display, "XdndAware")), proxy(atom(display, "XdndProxy")),
          selection(atom(display, "XdndSelection")), enter(atom(display, "XdndEnter")),
          position(atom(display, "XdndPosition")), status(atom(display, "XdndStatus")),
          drop(atom(display, "XdndDrop")), finished(atom(display, "XdndFinished")),
          leave(atom(display, "XdndLeave")), copy(atom(display, "XdndActionCopy")),
          uriList(atom(display, "text/uri-list")), targets(atom(display, "TARGETS")),
          timestamp(atom(display, "TIMESTAMP")), typeList(atom(display, "XdndTypeList")),
          captureData(atom(display, "LANREMOTE_XDND_URI_LIST")) {}

    static Atom atom(Display* display, const char* name) { return XInternAtom(display, name, False); }

    Atom aware, proxy, selection, enter, position, status, drop, finished, leave, copy, uriList, targets, timestamp, typeList, captureData;
};

struct Target {
    Window window;
    Window recipient;
    unsigned long version;
};

unsigned long property(Display* display, Window window, Atom key, Atom type) {
    RequestErrorTrap trap(display);
    Atom actual{};
    int format{};
    unsigned long size{}, remaining{};
    unsigned char* value{};
    unsigned long result{};
    if (XGetWindowProperty(display, window, key, 0, 1, False, type, &actual, &format, &size, &remaining, &value) ==
        Success && actual == type && format == 32 && size == 1 && value) {
        result = *reinterpret_cast<unsigned long*>(value);
    }
    if (value) XFree(value);
    return trap.succeeded() ? result : 0;
}

std::vector<Window> windowPath(Display* display, Window root, int x, int y) {
    std::vector<Window> parents{root};
    {
        RequestErrorTrap trap(display);
        for (unsigned depth = 0; depth < 64; ++depth) {
            Window child{};
            int localX{}, localY{};
            if (!XTranslateCoordinates(display, root, parents.back(), x, y, &localX, &localY, &child) ||
                child == None || !trap.succeeded()) break;
            parents.push_back(child);
        }
    }
    return parents;
}

std::optional<Target> findTarget(Display* display, const std::vector<Window>& parents, const XdndAtoms& atoms) {
    for (auto current = parents.rbegin(); current != parents.rend(); ++current) {
        auto recipient = property(display, *current, atoms.proxy, XA_WINDOW);
        if (recipient == None || property(display, recipient, atoms.proxy, XA_WINDOW) != recipient) {
            recipient = *current;
        }
        const auto version = property(display, recipient, atoms.aware, XA_ATOM);
        if (version >= 3) return Target{*current, recipient, std::min(5UL, version)};
    }
    return std::nullopt;
}

std::string uriList(const std::vector<DraggedFileMeta>& files) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    std::string result;
    for (const auto& file : files) {
        result += "file://";
        for (const unsigned char ch : file.path.native()) {
            if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                ch == '-' || ch == '_' || ch == '.' || ch == '~' || ch == '/') {
                result.push_back(static_cast<char>(ch));
            } else {
                result += {'%', hex[ch >> 4], hex[ch & 15]};
            }
        }
        result += "\r\n";
    }
    return result;
}

class SourceWindow {
public:
    SourceWindow(Display* display, Window root, const XdndAtoms& atoms)
        : display_(display), atoms_(atoms), window_(XCreateSimpleWindow(display, root, 0, 0, 1, 1, 0, 0, 0)) {}

    ~SourceWindow() {
        RequestErrorTrap trap(display_);
        if (XGetSelectionOwner(display_, atoms_.selection) == window_) {
            XSetSelectionOwner(display_, atoms_.selection, None, CurrentTime);
        }
        XDestroyWindow(display_, window_);
        trap.sync();
    }

    Window id() const { return window_; }

    Time claimSelection() const {
        RequestErrorTrap trap(display_);
        XSelectInput(display_, window_, PropertyChangeMask);
        const unsigned char marker = 1;
        XChangeProperty(display_, window_, atoms_.timestamp, XA_INTEGER, 8, PropModeReplace, &marker, 1);
        if (!trap.sync()) return CurrentTime;
        XEvent event{};
        if (!XCheckTypedWindowEvent(display_, window_, PropertyNotify, &event)) return CurrentTime;
        const auto time = event.xproperty.time;
        XSetSelectionOwner(display_, atoms_.selection, window_, time);
        return XGetSelectionOwner(display_, atoms_.selection) == window_ ? time : CurrentTime;
    }

    bool send(const Target& target, Atom type, long a = 0, long b = 0, long c = 0, long d = 0) const {
        XEvent event{};
        auto& message = event.xclient;
        message.type = ClientMessage;
        message.display = display_;
        message.window = target.window;
        message.message_type = type;
        message.format = 32;
        message.data.l[0] = static_cast<long>(window_);
        message.data.l[1] = a;
        message.data.l[2] = b;
        message.data.l[3] = c;
        message.data.l[4] = d;
        RequestErrorTrap trap(display_);
        return XSendEvent(display_, target.recipient, False, NoEventMask, &event) && trap.sync();
    }

    void reply(const XSelectionRequestEvent& request, const std::string& uris, Time timestamp) const {
        XEvent event{};
        auto& notify = event.xselection;
        notify.type = SelectionNotify;
        notify.display = display_;
        notify.requestor = request.requestor;
        notify.selection = request.selection;
        notify.target = request.target;
        notify.time = request.time;
        const auto propertyAtom = request.property == None ? request.target : request.property;
        RequestErrorTrap trap(display_);
        if (request.selection == atoms_.selection && request.owner == window_ && request.target == atoms_.uriList) {
            XChangeProperty(display_, request.requestor, propertyAtom, atoms_.uriList, 8, PropModeReplace,
                            reinterpret_cast<const unsigned char*>(uris.data()), static_cast<int>(uris.size()));
            notify.property = propertyAtom;
        } else if (request.selection == atoms_.selection && request.owner == window_ && request.target == atoms_.targets) {
            const std::array types{atoms_.uriList, atoms_.targets, atoms_.timestamp};
            XChangeProperty(display_, request.requestor, propertyAtom, XA_ATOM, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char*>(types.data()), static_cast<int>(types.size()));
            notify.property = propertyAtom;
        } else if (request.selection == atoms_.selection && request.owner == window_ && request.target == atoms_.timestamp) {
            XChangeProperty(display_, request.requestor, propertyAtom, XA_INTEGER, 32, PropModeReplace,
                            reinterpret_cast<const unsigned char*>(&timestamp), 1);
            notify.property = propertyAtom;
        }
        XSendEvent(display_, request.requestor, False, NoEventMask, &event);
        trap.sync();
    }

private:
    Display* display_;
    const XdndAtoms& atoms_;
    Window window_;
};

std::optional<long> waitFor(Display* display, Window source, const Target& target, Atom expected,
                            Clock::time_point deadline, std::stop_token stop,
                            const std::function<void(const XSelectionRequestEvent&)>& select = {}) {
    while (!stop.stop_requested() && Clock::now() < deadline) {
        if (XPending(display) == 0) {
            std::this_thread::sleep_for(5ms);
            continue;
        }
        XEvent event{};
        XNextEvent(display, &event);
        if (event.type == ClientMessage && event.xclient.window == source && event.xclient.message_type == expected &&
            event.xclient.format == 32 && (static_cast<Window>(event.xclient.data.l[0]) == target.window ||
                                          static_cast<Window>(event.xclient.data.l[0]) == target.recipient)) {
            return event.xclient.data.l[1];
        }
        if (event.type == SelectionClear) return std::nullopt;
        if (event.type == SelectionRequest && select) select(event.xselectionrequest);
    }
    return std::nullopt;
}

bool offeredUris(Display* display, const XClientMessageEvent& enter, const XdndAtoms& atoms) {
    if (!(enter.data.l[1] & 1)) {
        return std::ranges::any_of(std::array{enter.data.l[2], enter.data.l[3], enter.data.l[4]},
            [&](long type) { return static_cast<Atom>(type) == atoms.uriList; });
    }
    RequestErrorTrap trap(display);
    Atom type{};
    int format{};
    unsigned long count{}, remaining{};
    unsigned char* data{};
    const auto owner = static_cast<Window>(enter.data.l[0]);
    const bool ok = XGetWindowProperty(display, owner, atoms.typeList, 0, 256, False, XA_ATOM, &type,
                                       &format, &count, &remaining, &data) == Success &&
        type == XA_ATOM && format == 32 && data && trap.succeeded();
    const auto* values = reinterpret_cast<Atom*>(data);
    const bool found = ok && std::find(values, values + count, atoms.uriList) != values + count;
    if (data) XFree(data);
    return found;
}

std::optional<std::filesystem::path> localUriPath(std::string_view uri) {
    if (uri.starts_with("file://localhost/")) uri.remove_prefix(16);
    else if (uri.starts_with("file:///")) uri.remove_prefix(7);
    else return {};
    std::string bytes;
    for (std::size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] != '%') {
            bytes.push_back(uri[i]);
            continue;
        }
        if (uri.size() - i < 3) return {};
        unsigned value{};
        const char* end = uri.data() + i + 3;
        const auto decoded = std::from_chars(uri.data() + i + 1, end, value, 16);
        if (decoded.ec != std::errc{} || decoded.ptr != end || value == 0) return {};
        bytes.push_back(static_cast<char>(value));
        i += 2;
    }
    if (bytes.find('\0') != bytes.npos) return {};
    std::filesystem::path path(std::move(bytes));
    std::error_code error;
    if (!path.is_absolute() || !std::filesystem::is_regular_file(std::filesystem::symlink_status(path, error))) return {};
    return path;
}

std::vector<DraggedFileMeta> readSelection(Display* display, Window window, const XdndAtoms& atoms) {
    RequestErrorTrap trap(display);
    Atom type{};
    int format{};
    unsigned long length{}, remaining{};
    unsigned char* data{};
    std::vector<DraggedFileMeta> files;
    const bool ok = XGetWindowProperty(display, window, atoms.captureData, 0, 256 * 1024, True, atoms.uriList,
        &type, &format, &length, &remaining, &data) == Success &&
        type == atoms.uriList && format == 8 && remaining == 0 && data && trap.succeeded();
    if (ok) {
        std::string_view list(reinterpret_cast<const char*>(data), length);
        while (!list.empty() && files.size() < dragFileLimit) {
            const auto separator = list.find_first_of("\r\n");
            auto path = localUriPath(list.substr(0, separator));
            if (path) {
                std::error_code error;
                const auto size = std::filesystem::file_size(*path, error);
                if (!error) files.push_back({*path, path->filename().string(), size});
            }
            if (separator == list.npos) break;
            list.remove_prefix(separator + 1);
        }
    }
    if (data) XFree(data);
    return files;
}

Window captureWindow(Display* display, Window root, int x, int y, const XdndAtoms& atoms) {
    XSetWindowAttributes attributes{};
    attributes.override_redirect = True;
    attributes.background_pixmap = None;
    const auto window = XCreateWindow(display, root, x - 16, y - 16, 32, 32, 0, CopyFromParent,
                                      InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixmap, &attributes);
    const unsigned long version = 5;
    const unsigned long transparent = 0;
    const auto opacity = XInternAtom(display, "_NET_WM_WINDOW_OPACITY", False);
    XChangeProperty(display, window, opacity, XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&transparent), 1);
    XChangeProperty(display, window, atoms.aware, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&version), 1);
    XMapRaised(display, window);
    return window;
}

bool replyToDrag(Display* display, Window source, Window target, Atom message, Atom action, bool accept) {
    XEvent event{};
    event.xclient.type = ClientMessage;
    event.xclient.display = display;
    event.xclient.window = source;
    event.xclient.message_type = message;
    event.xclient.format = 32;
    event.xclient.data.l[0] = static_cast<long>(target);
    event.xclient.data.l[1] = accept ? 1L : 0L;
    event.xclient.data.l[message == XInternAtom(display, "XdndStatus", False) ? 4 : 2] = static_cast<long>(action);
    RequestErrorTrap trap(display);
    return XSendEvent(display, source, False, NoEventMask, &event) && trap.sync();
}

std::vector<DraggedFileMeta> captureDrag(Display* display, int x, int y, int width) {
    const auto root = DefaultRootWindow(display);
    Window rootResult{}, child{};
    int rootX{}, rootY{}, localX{}, localY{};
    unsigned mask{};
    if (!XQueryPointer(display, root, &rootResult, &child, &rootX, &rootY, &localX, &localY, &mask) ||
        !(mask & Button1Mask) || !hasXTest(display)) return {};
    const XdndAtoms atoms(display);
    const auto window = captureWindow(display, root, x, y, atoms);
    XTestFakeMotionEvent(display, DefaultScreen(display), x + (x + 1 < width ? 1 : -1), y, CurrentTime);
    XFlush(display);

    const auto enteredBy = Clock::now() + 150ms;
    auto deadline = enteredBy;
    Window source{};
    bool requested{};
    bool released{};
    bool dropReceived{};
    std::vector<DraggedFileMeta> files;
    while (Clock::now() < deadline) {
        if (XPending(display) == 0) {
            std::this_thread::sleep_for(2ms);
            continue;
        }
        XEvent event{};
        XNextEvent(display, &event);
        if (event.type == SelectionNotify && requested && event.xselection.requestor == window &&
            event.xselection.selection == atoms.selection && event.xselection.target == atoms.uriList) {
            if (!released) {
                if (event.xselection.property != atoms.captureData) break;
                files = readSelection(display, window, atoms);
                if (files.empty() || !XTestFakeButtonEvent(display, 1, False, CurrentTime)) break;
                XFlush(display);
                released = true;
            } else if (dropReceived) {
                if (event.xselection.property == atoms.captureData) {
                    // Obtain the final snapshot at the Drop timestamp, without adding paths
                    // that were absent from the verified preflight.
                    const auto finalFiles = readSelection(display, window, atoms);
                    std::erase_if(files, [&](const auto& initial) {
                        return std::ranges::none_of(finalFiles, [&](const auto& final) {
                            return final.path == initial.path && final.size == initial.size;
                        });
                    });
                }
                break;
            }
            continue;
        }
        if (event.type != ClientMessage || event.xclient.format != 32 || event.xclient.window != window) continue;
        const auto& msg = event.xclient;
        if (msg.message_type == atoms.enter && !source && Clock::now() < enteredBy && offeredUris(display, msg, atoms)) {
            source = static_cast<Window>(msg.data.l[0]);
            deadline = enteredBy + 85ms;
        } else if (source && static_cast<Window>(msg.data.l[0]) == source) {
            if (msg.message_type == atoms.leave) break;
            if (msg.message_type == atoms.position && !requested) {
                if (!replyToDrag(display, source, window, atoms.status, atoms.copy, true)) break;
                // Preflight the URI list while the button is held. A text selection or non-local
                // URL never gets a synthetic release. XDND allows selection reads at Position.
                XConvertSelection(display, atoms.selection, atoms.uriList, atoms.captureData, window,
                                  static_cast<Time>(msg.data.l[3]));
                XFlush(display);
                requested = true;
            } else if (msg.message_type == atoms.drop) {
                dropReceived = true;
                if (!released) break;
                XConvertSelection(display, atoms.selection, atoms.uriList, atoms.captureData, window,
                                  static_cast<Time>(msg.data.l[2]));
                XFlush(display);
            }
        }
    }
    if (dropReceived) {
        const bool delivered = released && !files.empty();
        static_cast<void>(replyToDrag(display, source, window, atoms.finished, delivered ? atoms.copy : None, delivered));
    }
    XUnmapWindow(display, window);
    XDestroyWindow(display, window);
    XFlush(display);
    return released ? std::move(files) : std::vector<DraggedFileMeta>{};
}

std::string windowTitle(Display* display, Window window) {
    for (const auto* key : {"_NET_WM_NAME", "WM_NAME", "WM_CLASS"}) {
        const auto property = XInternAtom(display, key, True);
        if (property == None) continue;
        RequestErrorTrap trap(display);
        Atom type{};
        int format{};
        unsigned long size{}, remaining{};
        unsigned char* bytes{};
        const auto status = XGetWindowProperty(display, window, property, 0, 128,
                                               False, AnyPropertyType, &type, &format, &size, &remaining, &bytes);
        std::string title;
        if (trap.succeeded() && status == Success && format == 8 && bytes && size) {
            if (type == XA_STRING) {
                for (unsigned long i = 0; i < size && bytes[i]; ++i) {
                    const auto ch = bytes[i];
                    if (ch >= 0x80) title.push_back(static_cast<char>(0xc0 | (ch >> 6)));
                    title.push_back(static_cast<char>(ch >= 0x80 ? 0x80 | (ch & 0x3f) : ch));
                }
            } else {
                title.assign(reinterpret_cast<const char*>(bytes), size);
            }
        }
        if (bytes) XFree(bytes);
        if (!title.empty()) return truncateDragTargetTitle(title);
    }
    return {};
}

class XdndBackend final : public IDragDropBackend {
public:
    std::string_view backendName() const noexcept override { return "x11"; }
    bool supportsOutboundDelivery() const noexcept override { return true; }

    bool supportsReverseCapture() const noexcept override { return true; }
    bool supportsTargetHint() const noexcept override { return true; }

    std::optional<DragTargetHint> probeDropTarget(std::uint32_t id, double normX, double normY) override {
        auto display = openDisplay();
        if (!display || !std::isfinite(normX) || !std::isfinite(normY)) return {};
        auto* xdisplay = display.get();
        const auto monitors = displayTargets(xdisplay);
        const auto monitor = std::ranges::find_if(monitors, [id](const auto& target) { return target.info.id == id; });
        if (monitor == monitors.end() || monitor->info.width <= 0 || monitor->info.height <= 0) return {};
        const int x = monitor->x + static_cast<int>(std::lround(std::clamp(normX, 0.0, 1.0) * (monitor->info.width - 1)));
        const int y = monitor->y + static_cast<int>(std::lround(std::clamp(normY, 0.0, 1.0) * (monitor->info.height - 1)));
        const auto root = DefaultRootWindow(xdisplay);
        const auto parents = windowPath(xdisplay, root, x, y);
        DragTargetHint hint{{}, id, false, normX, normY, 0, 0, false, {}};
        if (parents.size() < 2) return hint;
        hint.accepts_drop = findTarget(xdisplay, parents, XdndAtoms(xdisplay)).has_value();

        auto window = parents[1];
        const auto wmState = XInternAtom(xdisplay, "WM_STATE", True);
        if (wmState != None) {
            for (auto child = parents.begin() + 1; child != parents.end(); ++child) {
                Atom type{};
                int format{};
                unsigned long size{}, remaining{};
                unsigned char* bytes{};
                RequestErrorTrap trap(xdisplay);
                XGetWindowProperty(xdisplay, *child, wmState, 0, 0, False, wmState,
                                   &type, &format, &size, &remaining, &bytes);
                if (bytes) XFree(bytes);
                if (trap.succeeded() && type == wmState) {
                    window = *child;
                    break;
                }
            }
        }
        unsigned width{}, height{}, border{}, depth{};
        int localX{}, localY{}, left{}, top{};
        Window geometryRoot{}, child{};
        {
            RequestErrorTrap trap(xdisplay);
            if (!XGetGeometry(xdisplay, window, &geometryRoot, &localX, &localY, &width, &height, &border, &depth) ||
                !XTranslateCoordinates(xdisplay, window, root, 0, 0, &left, &top, &child) || !trap.succeeded()) return hint;
        }
        const double right = std::min(static_cast<double>(left) + width, static_cast<double>(monitor->x) + monitor->info.width);
        const double bottom = std::min(static_cast<double>(top) + height, static_cast<double>(monitor->y) + monitor->info.height);
        left = std::max(left, monitor->x);
        top = std::max(top, monitor->y);
        if (right <= left || bottom <= top) return hint;
        hint.has_bounds = true;
        hint.norm_x = static_cast<double>(left - monitor->x) / monitor->info.width;
        hint.norm_y = static_cast<double>(top - monitor->y) / monitor->info.height;
        hint.norm_w = (right - left) / monitor->info.width;
        hint.norm_h = (bottom - top) / monitor->info.height;
        hint.title = windowTitle(xdisplay, window);
        return hint;
    }

    std::vector<DraggedFileMeta> captureActiveDrag(std::uint32_t id, double normX, double normY) override {
        auto display = openDisplay();
        if (!display || !std::isfinite(normX) || !std::isfinite(normY)) return {};
        const auto displays = displayTargets(display.get());
        const auto monitor = std::ranges::find_if(displays, [id](const auto& target) { return target.info.id == id; });
        if (monitor == displays.end()) return {};
        const int x = monitor->x + static_cast<int>(std::lround(
            std::clamp(normX, 0.0, 1.0) * std::max(0, monitor->info.width - 1)));
        const int y = monitor->y + static_cast<int>(std::lround(
            std::clamp(normY, 0.0, 1.0) * std::max(0, monitor->info.height - 1)));
        return captureDrag(display.get(), x, y, DisplayWidth(display.get(), DefaultScreen(display.get())));
    }

    DropDeliveryResult deliverDrop(std::uint32_t id, double normX, double normY,
                                   const std::vector<DraggedFileMeta>& files, std::stop_token stop) override {
        auto display = openDisplay();
        if (!display) return {DropDeliveryStatus::Unsupported, "X11 display unavailable"};
        auto* xdisplay = display.get();
        const auto displays = displayTargets(xdisplay);
        const auto monitor = std::ranges::find_if(displays, [id](const auto& display) { return display.info.id == id; });
        if (monitor == displays.end() || files.empty() || !std::isfinite(normX) || !std::isfinite(normY)) {
            return {DropDeliveryStatus::Unsupported, "Invalid X11 drop location or file list"};
        }
        const int x = monitor->x + static_cast<int>(std::lround(
            std::clamp(normX, 0.0, 1.0) * std::max(0, monitor->info.width - 1)));
        const int y = monitor->y + static_cast<int>(std::lround(
            std::clamp(normY, 0.0, 1.0) * std::max(0, monitor->info.height - 1)));
        const auto root = DefaultRootWindow(xdisplay);
        const XdndAtoms atoms(xdisplay);
        const auto target = findTarget(xdisplay, windowPath(xdisplay, root, x, y), atoms);
        if (!target) return {DropDeliveryStatus::Unsupported, "Window has no XDND-aware ancestor"};
        if (stop.stop_requested()) return {DropDeliveryStatus::Failed, "XDND cancelled"};

        const auto uris = uriList(files);
        // Keep the selection property within a single X request.
        if (uris.size() + 64 > 4 * static_cast<unsigned long>(XMaxRequestSize(xdisplay))) {
            return {DropDeliveryStatus::Unsupported, "XDND URI list exceeds X server request size"};
        }
        const SourceWindow source(xdisplay, root, atoms);
        const auto stamp = source.claimSelection();
        const auto position = static_cast<long>((static_cast<std::uint32_t>(x) & 0xffffU) << 16 |
                                                (static_cast<std::uint32_t>(y) & 0xffffU));
        if (stamp == CurrentTime || !source.send(*target, atoms.enter, static_cast<long>(target->version << 24),
                                                static_cast<long>(atoms.uriList)) ||
            !source.send(*target, atoms.position, 0, position, static_cast<long>(stamp), static_cast<long>(atoms.copy))) {
            return {DropDeliveryStatus::Failed, "Could not start XDND"};
        }
        const auto selection = [&](const XSelectionRequestEvent& request) { source.reply(request, uris, stamp); };
        const auto accepted = waitFor(xdisplay, source.id(), *target, atoms.status, Clock::now() + 500ms, stop, selection);
        if (!accepted || !(*accepted & 1) || stop.stop_requested()) {
            source.send(*target, atoms.leave);
            return {accepted && !(*accepted & 1) ? DropDeliveryStatus::Unsupported : DropDeliveryStatus::Failed,
                    "XDND target did not accept the position"};
        }
        if (!source.send(*target, atoms.drop, 0, static_cast<long>(stamp))) {
            source.send(*target, atoms.leave);
            return {DropDeliveryStatus::Failed, "Could not send XdndDrop"};
        }
        const auto done = waitFor(xdisplay, source.id(), *target, atoms.finished, Clock::now() + 3s, stop, selection);
        if (!done || (target->version == 5 && !(*done & 1))) {
            return {DropDeliveryStatus::Failed, "XDND target did not confirm delivery"};
        }
        return {DropDeliveryStatus::Delivered, {}};
    }
};

} // namespace

std::unique_ptr<IDragDropBackend> createDragDropBackend() { return std::make_unique<XdndBackend>(); }

} // namespace lanremote::x11
