#include "platform/linux/wayland_portal.hpp"

#include "core/protocol.hpp"
#include "core/wayland_portal_store.hpp"

#include <dbus/dbus.h>
#ifdef LANREMOTE_HAS_EIS
#include <libei.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace lanremote::wayland {
namespace {

using namespace std::chrono_literals;
using Iter = DBusMessageIter;
using Message = std::unique_ptr<DBusMessage, decltype(&dbus_message_unref)>;
using Connection = std::shared_ptr<DBusConnection>;
using Clock = std::chrono::steady_clock;

constexpr char portalName[] = "org.freedesktop.portal.Desktop";
constexpr char portalPath[] = "/org/freedesktop/portal/desktop";
constexpr char remoteDesktop[] = "org.freedesktop.portal.RemoteDesktop";
constexpr char clipboardInterface[] = "org.freedesktop.portal.Clipboard";
constexpr char screenCast[] = "org.freedesktop.portal.ScreenCast";
constexpr char requestInterface[] = "org.freedesktop.portal.Request";
constexpr char sessionInterface[] = "org.freedesktop.portal.Session";
constexpr std::uint32_t keyboard = 1;
constexpr std::uint32_t pointer = 2;
constexpr std::uint32_t inputTypes = keyboard | pointer;

constexpr int methodTimeoutMs = 3000;
constexpr int pollIntervalMs = 10;
constexpr long maxOutgoingBytes = 512 * 1024;

class Error {
public:
    ~Error() { dbus_error_free(&value); }
    DBusError value = DBUS_ERROR_INIT;
};

class Descriptor {
public:
    explicit Descriptor(int fd) : fd_(fd) {}
    ~Descriptor() { if (fd_ >= 0) ::close(fd_); }
    Descriptor(Descriptor&& other) noexcept : fd_(other.release()) {}
    Descriptor& operator=(Descriptor&&) = delete;
    int get() const noexcept { return fd_; }
    int release() noexcept { return std::exchange(fd_, -1); }

private:
    int fd_;
};

void require(bool condition, const char* reason) {
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

void checkMemory(dbus_bool_t result) {
    if (!result) {
        throw std::bad_alloc();
    }
}

Message method(const char* destination, const char* path, const char* interface, const char* member) {
    Message result(dbus_message_new_method_call(destination, path, interface, member), dbus_message_unref);
    if (!result) {
        throw std::bad_alloc();
    }
    return result;
}

Message call(const Connection& connection, const Message& message) {
    Error error;
    Message reply(dbus_connection_send_with_reply_and_block(connection.get(), message.get(), methodTimeoutMs,
                                                           &error.value), dbus_message_unref);
    if (!reply) {
        // The error description can contain a restore token supplied by the service.
        const char* name = error.value.name ? error.value.name : "no reply";
        throw std::runtime_error(std::string(dbus_message_get_member(message.get())) + ": " + name);
    }
    return reply;
}

Connection sessionBus() {
    static const bool dbusThreading = dbus_threads_init_default();
    require(dbusThreading, "Unable to initialize D-Bus thread support");
    Error error;
    auto* connection = dbus_bus_get_private(DBUS_BUS_SESSION, &error.value);
    require(connection != nullptr, "Unable to connect to the Wayland session D-Bus");
    dbus_connection_set_exit_on_disconnect(connection, false);
    return Connection(connection, [](DBusConnection* value) {
        dbus_connection_close(value);
        dbus_connection_unref(value);
    });
}

void addMatch(const Connection& connection, const char* rule) {
    Error error;
    dbus_bus_add_match(connection.get(), rule, &error.value);
    require(!dbus_error_is_set(&error.value), "Unable to subscribe to portal signals");
}

Iter appendTo(const Message& message) {
    Iter output{};
    dbus_message_iter_init_append(message.get(), &output);
    return output;
}

template <typename T>
void append(Iter& target, int type, T value) {
    checkMemory(dbus_message_iter_append_basic(&target, type, &value));
}

template <typename T>
void option(Iter& dictionary, const char* name, int type, T value) {
    Iter entry{};
    Iter variant{};
    const char signature[] = {static_cast<char>(type), '\0'};
    checkMemory(dbus_message_iter_open_container(&dictionary, DBUS_TYPE_DICT_ENTRY, nullptr, &entry));
    append(entry, DBUS_TYPE_STRING, name);
    checkMemory(dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, signature, &variant));
    append(variant, type, value);
    checkMemory(dbus_message_iter_close_container(&entry, &variant));
    checkMemory(dbus_message_iter_close_container(&dictionary, &entry));
}

void options(Iter& target, const auto& addOptions) {
    Iter array{};
    checkMemory(dbus_message_iter_open_container(&target, DBUS_TYPE_ARRAY, "{sv}", &array));
    addOptions(array);
    checkMemory(dbus_message_iter_close_container(&target, &array));
}

Iter readFrom(const Message& message) {
    Iter iter{};
    require(dbus_message_iter_init(message.get(), &iter), "Portal reply is empty");
    return iter;
}

template <typename T>
T basic(Iter iter, int type) {
    require(dbus_message_iter_get_arg_type(&iter) == type, "Unexpected type in portal reply");
    T value{};
    dbus_message_iter_get_basic(&iter, &value);
    return value;
}

Iter nested(Iter iter, int type) {
    require(dbus_message_iter_get_arg_type(&iter) == type, "Unexpected container in portal reply");
    Iter child{};
    dbus_message_iter_recurse(&iter, &child);
    return child;
}

std::optional<Iter> setting(Iter options, std::string_view name) {
    auto entry = nested(options, DBUS_TYPE_ARRAY);
    while (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_INVALID) {
        auto contents = nested(entry, DBUS_TYPE_DICT_ENTRY);
        const auto key = basic<const char*>(contents, DBUS_TYPE_STRING);
        require(dbus_message_iter_next(&contents), "Invalid dictionary entry in portal reply");
        if (name == key) {
            return nested(contents, DBUS_TYPE_VARIANT);
        }
        dbus_message_iter_next(&entry);
    }
    return {};
}

std::string objectPath(Iter iter, bool allowLegacyString = false) {
    const auto type = dbus_message_iter_get_arg_type(&iter);
    const auto value = basic<const char*>(iter, allowLegacyString && type == DBUS_TYPE_STRING
                                                ? DBUS_TYPE_STRING : DBUS_TYPE_OBJECT_PATH);
    require(dbus_validate_path(value, nullptr), "Portal returned an invalid object path");
    return value;
}

std::pair<int, int> coordinates(Iter variant) {
    auto pair = nested(variant, DBUS_TYPE_STRUCT);
    const auto first = basic<dbus_int32_t>(pair, DBUS_TYPE_INT32);
    require(dbus_message_iter_next(&pair), "Incomplete stream dimensions from portal");
    return {first, basic<dbus_int32_t>(pair, DBUS_TYPE_INT32)};
}

std::vector<PortalStream> parseStreams(Iter results) {
    const auto value = setting(results, "streams");
    if (!value) {
        return {};
    }
    std::vector<PortalStream> streams;
    auto array = nested(*value, DBUS_TYPE_ARRAY);
    while (dbus_message_iter_get_arg_type(&array) != DBUS_TYPE_INVALID) {
        auto stream = nested(array, DBUS_TYPE_STRUCT);
        PortalStream info{basic<dbus_uint32_t>(stream, DBUS_TYPE_UINT32)};
        require(dbus_message_iter_next(&stream), "Portal did not include stream properties");
        if (const auto size = setting(stream, "size")) {
            const auto [width, height] = coordinates(*size);
            info.width = std::max(0, width);
            info.height = std::max(0, height);
        }
        if (const auto position = setting(stream, "position")) {
            const auto [x, y] = coordinates(*position);
            info.x = x;
            info.y = y;
        }
        if (const auto mapping = setting(stream, "mapping_id")) {
            info.mappingId = basic<const char*>(*mapping, DBUS_TYPE_STRING);
        }
        streams.push_back(std::move(info));
        dbus_message_iter_next(&array);
    }
    return streams;
}

std::string requestPrefix(const Connection& connection) {
    const char* unique = dbus_bus_get_unique_name(connection.get());
    require(unique && unique[0] == ':', "D-Bus did not provide a unique name");
    std::string sender(unique + 1);
    std::ranges::replace(sender, '.', '_');
    return std::string(portalPath) + "/request/" + sender + "/";
}

class CloseOnExit {
public:
    CloseOnExit(const Connection& connection, const std::string& owner, const char* interface)
        : connection_(connection), owner_(owner), interface_(interface) {}

    ~CloseOnExit() {
        if (path.empty() || !dbus_connection_get_is_connected(connection_.get())) {
            return;
        }
        try {
            auto close = method(owner_.c_str(), path.c_str(), interface_, "Close");
            dbus_message_set_no_reply(close.get(), true);
            checkMemory(dbus_connection_send(connection_.get(), close.get(), nullptr));
            dbus_connection_read_write(connection_.get(), 0);
        } catch (...) {
            // Disconnecting the private D-Bus client releases any remaining portal objects.
        }
    }

    std::string path;

private:
    const Connection& connection_;
    const std::string& owner_;
    const char* interface_;
};

class Cancelled final : public std::runtime_error {
public:
    explicit Cancelled(const char* what) : std::runtime_error(what) {}
};

void checkStop(std::stop_token stop) {
    if (stop.stop_requested()) {
        throw Cancelled("Wayland authorization stopped");
    }
}

bool sessionClosed(const Message& message, const std::string& owner, const std::string& path) {
    if (!path.empty() && dbus_message_has_sender(message.get(), owner.c_str()) &&
        dbus_message_has_path(message.get(), path.c_str()) &&
        dbus_message_is_signal(message.get(), sessionInterface, "Closed")) {
        return true;
    }

    if (dbus_message_has_sender(message.get(), DBUS_SERVICE_DBUS) &&
        dbus_message_is_signal(message.get(), DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        const char* name = nullptr;
        const char* oldOwner = nullptr;
        const char* newOwner = nullptr;
        return dbus_message_get_args(message.get(), nullptr, DBUS_TYPE_STRING, &name,
            DBUS_TYPE_STRING, &oldOwner, DBUS_TYPE_STRING, &newOwner, DBUS_TYPE_INVALID) &&
            std::string_view(name) == portalName && std::string_view(oldOwner) == owner && owner != newOwner;
    }
    return false;
}

Message request(const Connection& connection, const std::string& owner, const std::string& session,
                const char* interface, const char* member, bool hasParent,
                std::chrono::seconds timeout, std::stop_token stop, const auto& addOptions) {
    checkStop(stop);
    const auto token = "lanremote_" + generateRandomHex(12);
    auto message = method(owner.c_str(), portalPath, interface, member);
    auto output = appendTo(message);
    if (!session.empty()) {
        append(output, DBUS_TYPE_OBJECT_PATH, session.c_str());
    }
    if (hasParent) {
        append(output, DBUS_TYPE_STRING, "");
    }
    options(output, [&](Iter& dictionary) {
        option(dictionary, "handle_token", DBUS_TYPE_STRING, token.c_str());
        addOptions(dictionary);
    });

    CloseOnExit close(connection, owner, requestInterface);
    close.path = requestPrefix(connection) + token;
    // The private connection subscribed before sending this call. Response signals
    // that arrive before the initial reply remain queued until we know its handle.
    close.path = objectPath(readFrom(call(connection, message)));
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        checkStop(stop);
        require(dbus_connection_read_write(connection.get(), pollIntervalMs), "D-Bus disconnected");
        while (Message signal{dbus_connection_pop_message(connection.get()), dbus_message_unref}) {
            if (sessionClosed(signal, owner, session)) {
                throw std::runtime_error("Wayland portal session ended");
            }
            if (!dbus_message_has_sender(signal.get(), owner.c_str()) ||
                !dbus_message_has_path(signal.get(), close.path.c_str()) ||
                !dbus_message_is_signal(signal.get(), requestInterface, "Response")) {
                continue;
            }
            const auto status = basic<dbus_uint32_t>(readFrom(signal), DBUS_TYPE_UINT32);
            close.path.clear();
            if (status == 1) {
                throw Cancelled("Wayland portal authorization cancelled by the user");
            }
            if (status != 0) {
                throw std::runtime_error(std::string(member) + " was denied by the Wayland portal");
            }
            return signal;
        }
    }
    throw Cancelled("Wayland portal authorization timed out");
}

Iter results(const Message& signal) {
    auto iter = readFrom(signal);
    require(dbus_message_iter_next(&iter), "Portal response is missing its results");
    return iter;
}

Message getProperty(const Connection& connection, const char* destination,
                    const char* interface, const char* name) {
    auto message = method(destination, portalPath, DBUS_INTERFACE_PROPERTIES, "Get");
    auto output = appendTo(message);
    append(output, DBUS_TYPE_STRING, interface);
    append(output, DBUS_TYPE_STRING, name);
    return call(connection, message);
}

std::uint32_t unsignedProperty(const Message& reply) {
    return basic<dbus_uint32_t>(nested(readFrom(reply), DBUS_TYPE_VARIANT), DBUS_TYPE_UINT32);
}

Descriptor portalDescriptor(const Connection& connection, const std::string& owner, const std::string& session,
                            const char* interface, const char* member) {
    auto message = method(owner.c_str(), portalPath, interface, member);
    auto output = appendTo(message);
    append(output, DBUS_TYPE_OBJECT_PATH, session.c_str());
    options(output, [](Iter&) {});
    auto reply = call(connection, message);
    // libdbus transfers a duplicated FD to the caller when extracting a UNIX_FD.
    const auto fd = basic<int>(readFrom(reply), DBUS_TYPE_UNIX_FD);
    require(fd >= 0, "Wayland portal returned an invalid file descriptor");
    return Descriptor(fd);
}

Descriptor pipeWireRemote(const Connection& connection, const std::string& owner, const std::string& session) {
    return portalDescriptor(connection, owner, session, screenCast, "OpenPipeWireRemote");
}

class PortalInput {
public:
    virtual ~PortalInput() = default;
    virtual bool dispatch() = 0;
    virtual bool move(const PortalStream& stream, double x, double y) = 0;
    virtual void button(int code, bool down) = 0;
    virtual void scroll(double dx, double dy) = 0;
    virtual void scrollDiscrete(int x, int y) = 0;
    virtual void key(int code, bool down) = 0;
};

#ifdef LANREMOTE_HAS_EIS
class EisInput final : public PortalInput {
public:
    explicit EisInput(Descriptor descriptor) : context_(ei_new_sender(nullptr), ei_unref) {
        require(static_cast<bool>(context_), "Create Wayland EIS context");
        ei_configure_name(context_.get(), "LanRemote");
        require(ei_setup_backend_fd(context_.get(), descriptor.release()) == 0, "Connect to Wayland EIS socket");
    }

    void waitForDevices(std::stop_token stop) {
        const auto deadline = Clock::now() + 3s;
        while (Clock::now() < deadline && connected_) {
            checkStop(stop);
            pollfd descriptor{ei_get_fd(context_.get()), POLLIN, 0};
            const int ready = ::poll(&descriptor, 1, pollIntervalMs);
            require(ready >= 0 || errno == EINTR, "Poll Wayland EIS socket");
            if (ready > 0) {
                dispatch();
            }
            if (device(EI_DEVICE_CAP_POINTER_ABSOLUTE) && device(EI_DEVICE_CAP_KEYBOARD)) {
                return;
            }
        }
        throw std::runtime_error("Wayland EIS did not provide pointer and keyboard devices");
    }

    bool dispatch() override {
        ei_dispatch(context_.get());
        while (const std::unique_ptr<ei_event, decltype(&ei_event_unref)> event{
                   ei_get_event(context_.get()), ei_event_unref}) {
            const auto type = ei_event_get_type(event.get());
            if (type == EI_EVENT_SEAT_ADDED) {
                ei_seat_bind_capabilities(ei_event_get_seat(event.get()), EI_DEVICE_CAP_POINTER,
                                          EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON,
                                          EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_KEYBOARD, nullptr);
            } else if (type == EI_EVENT_DEVICE_RESUMED) {
                auto* resumed = ei_event_get_device(event.get());
                devices_.emplace_back(ei_device_ref(resumed), ei_device_unref);
                ei_device_start_emulating(resumed, ++sequence_);
            } else if (type == EI_EVENT_DEVICE_PAUSED || type == EI_EVENT_DEVICE_REMOVED) {
                const auto* removed = ei_event_get_device(event.get());
                std::erase_if(devices_, [removed](const auto& candidate) { return candidate.get() == removed; });
            } else if (type == EI_EVENT_DISCONNECT) {
                connected_ = false;
            }
        }
        return connected_;
    }

    bool move(const PortalStream& stream, double x, double y) override {
        const auto position = [&](int width, int height) {
            return waylandLogicalPosition(x, y, stream.streamWidth, stream.streamHeight, width, height);
        };
        const auto [localX, localY] = position(stream.width, stream.height);
        ei_device* positioned = nullptr;
        for (const auto& candidate : devices_) {
            if (!ei_device_has_capability(candidate.get(), EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
                continue;
            }
            if (!stream.mappingId.empty()) {
                for (std::size_t i = 0; auto* region = ei_device_get_region(candidate.get(), i); ++i) {
                    const char* id = ei_region_get_mapping_id(region);
                    if (id && stream.mappingId == id) {
                        const auto [regionX, regionY] = position(static_cast<int>(ei_region_get_width(region)),
                                                                  static_cast<int>(ei_region_get_height(region)));
                        move(candidate.get(), ei_region_get_x(region) + regionX, ei_region_get_y(region) + regionY);
                        return true;
                    }
                }
            }
            if (!positioned && ei_device_get_region_at(candidate.get(), stream.x + localX, stream.y + localY)) {
                positioned = candidate.get();
            }
        }
        if (positioned) {
            move(positioned, stream.x + localX, stream.y + localY);
            return true;
        }
        return false;
    }

    void button(int code, bool down) override {
        send(EI_DEVICE_CAP_BUTTON, [&](ei_device* device) { ei_device_button_button(device, code, down); });
    }

    void scroll(double dx, double dy) override {
        send(EI_DEVICE_CAP_SCROLL, [&](ei_device* device) { ei_device_scroll_delta(device, dx, dy); });
    }

    void scrollDiscrete(int x, int y) override {
        constexpr int unitsPerDetent = 120;
        send(EI_DEVICE_CAP_SCROLL, [&](ei_device* device) {
            ei_device_scroll_discrete(device, x * unitsPerDetent, y * unitsPerDetent);
        });
    }

    void key(int code, bool down) override {
        send(EI_DEVICE_CAP_KEYBOARD, [&](ei_device* device) { ei_device_keyboard_key(device, code, down); });
    }

private:
    void send(ei_device_capability capability, const auto& event) {
        if (auto* target = device(capability)) {
            event(target);
            ei_device_frame(target, ei_now(context_.get()));
        }
    }

    ei_device* device(ei_device_capability capability) const {
        const auto match = std::ranges::find_if(devices_, [capability](const auto& candidate) {
            return ei_device_has_capability(candidate.get(), capability);
        });
        return match == devices_.end() ? nullptr : match->get();
    }

    void move(ei_device* device, double x, double y) {
        ei_device_pointer_motion_absolute(device, x, y);
        ei_device_frame(device, ei_now(context_.get()));
    }

    std::unique_ptr<ei, decltype(&ei_unref)> context_;
    std::vector<std::unique_ptr<ei_device, decltype(&ei_device_unref)>> devices_;
    std::uint32_t sequence_{};
    bool connected_{true};
};
#endif

struct ClipboardSelection {
    std::string mime;
    std::vector<std::uint8_t> bytes;
    std::vector<std::filesystem::path> paths;
};

struct SelectionRequest {
    ClipboardSelection selection;
    std::shared_ptr<std::promise<bool>> done;
    Clock::time_point deadline{};
    std::stop_token stop;
};

constexpr std::size_t clipboardLimit = 16 * 1024 * 1024;

bool nonblocking(const Descriptor& fd) {
    const auto flags = fcntl(fd.get(), F_GETFL);
    return flags >= 0 && fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK) == 0;
}

bool pipeReady(const Descriptor& fd, short events, Clock::time_point deadline, const auto& cancelled) {
    while (!cancelled() && Clock::now() < deadline) {
        pollfd watch{fd.get(), events, 0};
        const auto result = poll(&watch, 1, 25);
        if (result > 0) {
            return (watch.revents & events) || (events == POLLIN && (watch.revents & POLLHUP));
        }
        if (result < 0 && errno != EINTR) return false;
    }
    return false;
}

class ClipboardPipes {
public:
    struct Completion {
        std::uint32_t serial;
        bool success;
        bool fileSelection;
    };

    using ReadObserver = std::function<void(std::uint64_t, std::string, std::vector<std::uint8_t>)>;

    explicit ClipboardPipes(ReadObserver observer)
        : reader_([this, observer = std::move(observer)](std::stop_token stop) { readLoop(stop, observer); }),
          writer_([this](std::stop_token stop) { writeLoop(stop); }) {}

    void invalidate() {
        std::lock_guard lock(mutex_);
        ++generation_;
        read_.reset();
    }

    void read(Descriptor fd, std::string mime, std::uint64_t capture) {
        std::lock_guard lock(mutex_);
        read_.emplace(ReadJob{std::move(fd), std::move(mime), generation_, Clock::now() + 3s, capture});
        ready_.notify_all();
    }

    bool write(Descriptor fd, std::uint32_t serial, std::vector<std::uint8_t> data, bool fileSelection) {
        std::lock_guard lock(mutex_);
        if (writes_.size() + completed_.size() >= 16) return false;
        writes_.push_back({std::move(fd), serial, std::move(data), Clock::now() + 3s, fileSelection});
        ready_.notify_all();
        return true;
    }

    std::deque<Completion> takeCompleted() {
        std::lock_guard lock(mutex_);
        return std::exchange(completed_, {});
    }

private:
    struct ReadJob {
        Descriptor fd;
        std::string mime;
        std::uint64_t generation;
        Clock::time_point deadline;
        std::uint64_t capture;
    };
    struct WriteJob {
        Descriptor fd;
        std::uint32_t serial;
        std::vector<std::uint8_t> data;
        Clock::time_point deadline;
        bool fileSelection;
    };

    void readLoop(std::stop_token stop, const ReadObserver& observer) {
        while (!stop.stop_requested()) {
            std::unique_lock lock(mutex_);
            if (!ready_.wait(lock, stop, [this] { return read_.has_value(); })) return;
            auto job = std::move(*read_);
            read_.reset();
            lock.unlock();
            if (!nonblocking(job.fd)) continue;
            const auto cancelled = [&] { return stop.stop_requested() || generation_ != job.generation; };
            std::vector<std::uint8_t> bytes;
            std::array<std::uint8_t, 16384> buffer{};
            while (pipeReady(job.fd, POLLIN, job.deadline, cancelled)) {
                const auto count = ::read(job.fd.get(), buffer.data(), buffer.size());
                if (count == 0) {
                    lock.lock();
                    if (!cancelled() && !bytes.empty()) observer(job.capture, std::move(job.mime), std::move(bytes));
                    break;
                }
                if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                if (count < 0 || static_cast<std::size_t>(count) > clipboardLimit - bytes.size()) break;
                bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + count);
            }
        }
    }

    void writeLoop(std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::unique_lock lock(mutex_);
            if (!ready_.wait(lock, stop, [this] { return !writes_.empty(); })) return;
            auto job = std::move(writes_.front());
            writes_.pop_front();
            lock.unlock();
            std::size_t offset{};
            if (nonblocking(job.fd)) {
                while (offset < job.data.size() &&
                       pipeReady(job.fd, POLLOUT, job.deadline, [&] { return stop.stop_requested(); })) {
                    const auto count = ::write(job.fd.get(), job.data.data() + offset, job.data.size() - offset);
                    if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                    if (count <= 0) break;
                    offset += static_cast<std::size_t>(count);
                }
            }
            ::close(job.fd.release());
            lock.lock();
            completed_.push_back({job.serial, offset == job.data.size(), job.fileSelection});
        }
    }

    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::atomic<std::uint64_t> generation_{};
    std::optional<ReadJob> read_;
    std::deque<WriteJob> writes_;
    std::deque<Completion> completed_;
    std::jthread reader_;
    std::jthread writer_;
};

void logError(const std::exception& error) {
    std::fprintf(stderr, "LanRemote: %s\n", error.what());
}

} // namespace

struct WaylandPortal::Impl {
    struct Active {
        Connection connection;
        std::string owner;
        std::string path;
        std::vector<PortalStream> streams;
        std::uint32_t devices;
        PortalCursorMode cursorMode;
        bool clipboardEnabled;
        Descriptor firstRemote;
        std::unique_ptr<PortalInput> eis;
    };

    mutable std::mutex stateMutex;
    mutable std::condition_variable readyChanged;
    std::mutex lifecycleMutex;
    std::optional<Active> active;
    std::deque<std::promise<Descriptor>> openRequests;
    std::deque<SelectionRequest> selections;
    std::condition_variable_any fileSelectionChanged;
    std::uint64_t fileSelectionTransfers{};
    WaylandFileCapture reverseCapture;
    std::mutex observerMutex;
    ClipboardObserver clipboardObserver;
    std::function<void()> permissionLost;
    std::function<void(std::size_t)> clipboardFilesWrittenObserver;
    bool authorizing{};
    std::atomic<bool> inputOverloaded{};
    std::jthread worker;

    bool fullyReady() const {
        return active && !active->streams.empty() && (active->devices & inputTypes) == inputTypes;
    }

    void requestAuthorization() {
        std::lock_guard lifecycle(lifecycleMutex);
        {
            std::lock_guard lock(stateMutex);
            if (authorizing || fullyReady()) {
                return;
            }
        }
        stopWorker();
        {
            std::lock_guard lock(stateMutex);
            inputOverloaded = false;
            authorizing = true;
        }
        try {
            worker = std::jthread([this](std::stop_token stopToken) { run(stopToken); });
        } catch (...) {
            setUnavailable();
            throw;
        }
    }

    void stopWorker() noexcept {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
    }

    void setUnavailable() {
        std::deque<std::promise<Descriptor>> pending;
        std::function<void()> onLost;
        {
            std::lock_guard lock(stateMutex);
            if (active && permissionLost) onLost = permissionLost;
            active.reset();
            authorizing = false;
            pending.swap(openRequests);
            for (auto& request : selections) {
                if (request.done) request.done->set_value(false);
            }
            selections.clear();
        }
        if (onLost) onLost();
        reverseCapture.end();
        fileSelectionChanged.notify_all();
        readyChanged.notify_all();
        if (!pending.empty()) {
            const auto failure = std::make_exception_ptr(std::runtime_error("Wayland portal session ended"));
            for (auto& request : pending) {
                request.set_exception(failure);
            }
        }
    }

    int openPipeWireRemote() {
        std::future<Descriptor> result;
        {
            std::lock_guard lock(stateMutex);
            require(active.has_value(), "Wayland portal session is not ready");
            const int first = active->firstRemote.release();
            if (first >= 0) {
                return first;
            }
            require(openRequests.size() < 4, "Too many pending PipeWire connection requests");
            result = openRequests.emplace_back().get_future();
        }
        return result.get().release();
    }

    void serviceOpenRequest(const Connection& connection, const std::string& owner, const std::string& path) {
        std::optional<std::promise<Descriptor>> request;
        {
            std::lock_guard lock(stateMutex);
            if (!openRequests.empty()) {
                request.emplace(std::move(openRequests.front()));
                openRequests.pop_front();
            }
        }
        if (!request) {
            return;
        }
        try {
            request->set_value(pipeWireRemote(connection, owner, path));
        } catch (...) {
            request->set_exception(std::current_exception());
        }
    }

    bool enqueueSelection(SelectionRequest request) {
        std::lock_guard lock(stateMutex);
        if (!active || !active->clipboardEnabled) return false;
        if (!selections.empty() && !selections.back().done) selections.pop_back();
        if (selections.size() >= 8) return false;
        selections.push_back(std::move(request));
        return true;
    }

    Message clipboardMethod(const std::string& owner, const std::string& path, const char* member) {
        auto message = method(owner.c_str(), portalPath, clipboardInterface, member);
        const char* session = path.c_str();
        checkMemory(dbus_message_append_args(message.get(), DBUS_TYPE_OBJECT_PATH, &session, DBUS_TYPE_INVALID));
        return message;
    }

    void serviceSelection(const Connection& connection, const std::string& owner, const std::string& path,
                          ClipboardSelection& selection, ClipboardPipes& pipes) {
        std::optional<SelectionRequest> pending;
        {
            std::lock_guard lock(stateMutex);
            if (selections.empty()) return;
            pending.emplace(std::move(selections.front()));
            selections.pop_front();
        }
        bool success = false;
        try {
            const auto mimes = waylandOfferedMimeTypes(pending->selection.mime);
            if (!mimes.empty() && (!pending->done ||
                (!pending->stop.stop_requested() && Clock::now() < pending->deadline))) {
                auto message = method(owner.c_str(), portalPath, clipboardInterface, "SetSelection");
                auto output = appendTo(message);
                append(output, DBUS_TYPE_OBJECT_PATH, path.c_str());
                options(output, [&](Iter& dictionary) {
                    Iter entry{}, variant{}, array{};
                    checkMemory(dbus_message_iter_open_container(&dictionary, DBUS_TYPE_DICT_ENTRY, nullptr, &entry));
                    append(entry, DBUS_TYPE_STRING, "mime_types");
                    checkMemory(dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &variant));
                    checkMemory(dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "s", &array));
                    for (auto mime : mimes) append(array, DBUS_TYPE_STRING, mime.data());
                    checkMemory(dbus_message_iter_close_container(&variant, &array));
                    checkMemory(dbus_message_iter_close_container(&entry, &variant));
                    checkMemory(dbus_message_iter_close_container(&dictionary, &entry));
                });
                call(connection, message);
                pipes.invalidate();
                selection = std::move(pending->selection);
                success = true;
                if (!pending->done && selection.mime == clipboardFileListMime) {
                    std::lock_guard lock(observerMutex);
                    if (clipboardFilesWrittenObserver) clipboardFilesWrittenObserver(selection.paths.size());
                }
            }
        } catch (const std::exception&) {
            // The selection may have disappeared or the session may have closed.
        }
        if (pending->done) pending->done->set_value(success);
    }

    void writeDone(const Connection& connection, const std::string& owner, const std::string& path,
                   std::uint32_t serial, bool success) {
        auto message = clipboardMethod(owner, path, "SelectionWriteDone");
        dbus_bool_t written = success;
        checkMemory(dbus_message_append_args(message.get(), DBUS_TYPE_UINT32, &serial, DBUS_TYPE_BOOLEAN,
                                              &written, DBUS_TYPE_INVALID));
        dbus_message_set_no_reply(message.get(), true);
        checkMemory(dbus_connection_send(connection.get(), message.get(), nullptr));
    }

    void clipboardSignal(const Message& signal, const Connection& connection, const std::string& owner,
                         const std::string& path, const ClipboardSelection& selection, ClipboardPipes& pipes) {
        if (!dbus_message_has_sender(signal.get(), owner.c_str()) ||
            !dbus_message_has_path(signal.get(), portalPath)) return;
        if (dbus_message_is_signal(signal.get(), clipboardInterface, "SelectionOwnerChanged")) {
            auto args = readFrom(signal);
            if (objectPath(args) != path || !dbus_message_iter_next(&args)) return;
            const auto isOwner = setting(args, "session_is_owner");
            if (isOwner && basic<dbus_bool_t>(*isOwner, DBUS_TYPE_BOOLEAN)) return;
            pipes.invalidate();
            auto types = setting(args, "mime_types");
            if (!types) return;
            if (dbus_message_iter_get_arg_type(&*types) == DBUS_TYPE_STRUCT) {
                *types = nested(*types, DBUS_TYPE_STRUCT);
            }
            auto item = nested(*types, DBUS_TYPE_ARRAY);
            std::vector<std::string> mimes;
            while (dbus_message_iter_get_arg_type(&item) != DBUS_TYPE_INVALID) {
                mimes.emplace_back(basic<const char*>(item, DBUS_TYPE_STRING));
                dbus_message_iter_next(&item);
            }
            const auto preferred = selectWaylandClipboardMime(mimes);
            if (preferred.empty()) return;
            const auto capture = reverseCapture.activeGeneration();
            auto message = clipboardMethod(owner, path, "SelectionRead");
            const char* mime = preferred.data();
            checkMemory(dbus_message_append_args(message.get(), DBUS_TYPE_STRING, &mime, DBUS_TYPE_INVALID));
            const auto reply = call(connection, message);
            Descriptor fd(basic<int>(readFrom(reply), DBUS_TYPE_UNIX_FD));
            pipes.read(std::move(fd), std::string(preferred), capture);
        } else if (dbus_message_is_signal(signal.get(), clipboardInterface, "SelectionTransfer")) {
            const char* session{};
            const char* mime{};
            dbus_uint32_t serial{};
            if (!dbus_message_get_args(signal.get(), nullptr, DBUS_TYPE_OBJECT_PATH, &session,
                    DBUS_TYPE_STRING, &mime, DBUS_TYPE_UINT32, &serial, DBUS_TYPE_INVALID) || session != path) return;
            try {
                const auto offered = waylandOfferedMimeTypes(selection.mime);
                if (std::ranges::find(offered, std::string_view(mime)) != offered.end()) {
                    auto data = selection.bytes;
                    if (selection.mime == clipboardFileListMime) {
                        const auto formatted = formatWaylandFileSelection(mime, selection.paths);
                        data.assign(formatted.begin(), formatted.end());
                    }
                    if (!data.empty() && data.size() <= clipboardLimit) {
                        auto message = clipboardMethod(owner, path, "SelectionWrite");
                        checkMemory(dbus_message_append_args(message.get(), DBUS_TYPE_UINT32, &serial, DBUS_TYPE_INVALID));
                        const auto reply = call(connection, message);
                        Descriptor fd(basic<int>(readFrom(reply), DBUS_TYPE_UNIX_FD));
                        const bool fileSelection = selection.mime == clipboardFileListMime;
                        if (pipes.write(std::move(fd), serial, std::move(data), fileSelection)) return;
                    }
                }
            } catch (const std::exception&) {
                // A transfer can disappear while obtaining its pipe.
            }
            writeDone(connection, owner, path, serial, false);
        }
    }

    void run(std::stop_token stop) noexcept {
        try {
            auto connection = sessionBus();
            addMatch(connection, "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Request',member='Response'");
            addMatch(connection, "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Session',member='Closed'");
            addMatch(connection, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.portal.Desktop'");

            bool clipboardSignals{};
            try {
                addMatch(connection, "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Clipboard',member='SelectionOwnerChanged'");
                addMatch(connection, "type='signal',sender='org.freedesktop.portal.Desktop',interface='org.freedesktop.portal.Clipboard',member='SelectionTransfer'");
                clipboardSignals = true;
            } catch (const std::exception&) {
                // Clipboard signal subscriptions are optional for capture and input.
            }

            const auto versionReply = getProperty(connection, portalName, remoteDesktop, "version");
            const auto version = unsignedProperty(versionReply);
            const char* sender = dbus_message_get_sender(versionReply.get());
            require(sender && sender[0] == ':', "Wayland portal has no unique D-Bus owner");
            const std::string owner(sender);
            checkStop(stop);
            std::uint32_t cursorMode{};
            try {
                const auto modes = unsignedProperty(getProperty(connection, owner.c_str(), screenCast,
                                                                "AvailableCursorModes"));
                for (const auto mode : {PortalCursorMode::Metadata, PortalCursorMode::Embedded, PortalCursorMode::Hidden}) {
                    const auto flag = static_cast<std::uint32_t>(mode);
                    if (modes & flag) {
                        cursorMode = flag;
                        break;
                    }
                }
            } catch (const std::exception&) {
                // ScreenCast v1 has no cursor-mode property or selection option.
            }
            WaylandPortalStore store;
            auto readToken = [&]() -> std::optional<PortalTokenState> {
                try {
                    return store.loadState();
                } catch (const std::exception& error) {
                    logError(error);
                    return {};
                }
            };
            auto token = version >= 2 ? readToken() : std::nullopt;
            try {
                if (establish(connection, owner, version, cursorMode, clipboardSignals, token, store, stop)) return;
            } catch (const Cancelled&) {
                // Dismissing or stopping a dialog does not prove that the saved token is stale.
                throw;
            } catch (const std::exception&) {
                if (!token || stop.stop_requested()) {
                    throw;
                }
            }
            updateToken(store, std::nullopt, false);
            std::fputs("LanRemote: retrying Wayland authorization without the saved token.\n", stderr);
            establish(connection, owner, version, cursorMode, clipboardSignals, std::nullopt, store, stop);
        } catch (const std::exception& error) {
            if (!stop.stop_requested()) {
                logError(error);
            }
        }
        setUnavailable();
    }

    static void updateToken(WaylandPortalStore& store, std::optional<std::string> replacement, bool checked) {
        try {
            if (replacement && !replacement->empty()) {
                store.saveState(*replacement, checked);
            } else {
                store.clearToken();
            }
        } catch (const std::exception& error) {
            logError(error);
        }
    }

    bool establish(const Connection& connection, const std::string& owner, std::uint32_t version,
                   std::uint32_t cursorMode, bool clipboardSignals, const std::optional<PortalTokenState>& token,
                   WaylandPortalStore& store, std::stop_token stop) {
        CloseOnExit session(connection, owner, sessionInterface);
        const auto sessionToken = "lanremote_" + generateRandomHex(12);
        const auto created = request(connection, owner, "", remoteDesktop, "CreateSession", false, 5s, stop,
            [&](Iter& dictionary) {
                option(dictionary, "session_handle_token", DBUS_TYPE_STRING, sessionToken.c_str());
            });
        const auto handle = setting(results(created), "session_handle");
        require(handle.has_value(), "Wayland portal did not supply a session handle");
        session.path = objectPath(*handle, true);

        request(connection, owner, session.path, remoteDesktop, "SelectDevices", false, 5s, stop,
            [&](Iter& dictionary) {
                option(dictionary, "types", DBUS_TYPE_UINT32, inputTypes);
                if (version >= 2) {
                    option(dictionary, "persist_mode", DBUS_TYPE_UINT32, 2u);
                    if (token && !token->token.empty()) {
                        option(dictionary, "restore_token", DBUS_TYPE_STRING, token->token.c_str());
                    }
                }
            });
        request(connection, owner, session.path, screenCast, "SelectSources", false, 5s, stop,
            [&](Iter& dictionary) {
                option(dictionary, "types", DBUS_TYPE_UINT32, 1u);
                option(dictionary, "multiple", DBUS_TYPE_BOOLEAN, dbus_bool_t{true});
                if (cursorMode != 0) {
                    option(dictionary, "cursor_mode", DBUS_TYPE_UINT32, cursorMode);
                }
                // Combined sessions take persistence options only in SelectDevices.
                // ScreenCast persistence keys are reserved for screen-cast-only sessions.
            });
        bool clipboardRequested{};
        try {
            if (clipboardSignals && unsignedProperty(getProperty(connection, owner.c_str(), clipboardInterface, "version")) >= 1) {
                auto message = method(owner.c_str(), portalPath, clipboardInterface, "RequestClipboard");
                auto output = appendTo(message);
                append(output, DBUS_TYPE_OBJECT_PATH, session.path.c_str());
                options(output, [](Iter&) {});
                call(connection, message);
                clipboardRequested = true;
            }
        } catch (const std::exception&) {
            // Older portals and backends without clipboard support keep using Qt.
        }
        const auto started = request(connection, owner, session.path, remoteDesktop, "Start", true, 120s, stop,
            [](Iter&) {});
        const auto granted = results(started);
        auto clipboardGranted = setting(granted, "clipboard_enabled");
        const bool clipboardEnabled = clipboardRequested && clipboardGranted &&
            dbus_message_iter_get_arg_type(&*clipboardGranted) == DBUS_TYPE_BOOLEAN &&
            basic<dbus_bool_t>(*clipboardGranted, DBUS_TYPE_BOOLEAN);
        if (clipboardRequested && token && !clipboardEnabled && !token->clipboard_checked) return false;
        const bool clipboardChecked = clipboardRequested || (token && token->clipboard_checked);
        if (version >= 2) {
            const auto nextToken = setting(granted, "restore_token");
            if (nextToken) {
                updateToken(store, std::string(basic<const char*>(*nextToken, DBUS_TYPE_STRING)), clipboardChecked);
            } else if (token) {
                updateToken(store, std::nullopt, false);
            }
        }
        const auto types = setting(granted, "devices");
        const auto allowed = types ? basic<dbus_uint32_t>(*types, DBUS_TYPE_UINT32) : 0u;
        auto streams = parseStreams(granted);
        require(!streams.empty(), "Wayland portal did not grant any screen streams");
        auto remote = pipeWireRemote(connection, owner, session.path);
        std::unique_ptr<PortalInput> eis;
#ifdef LANREMOTE_HAS_EIS
        std::optional<Descriptor> eisDescriptor;
        if (version >= 2 && (allowed & inputTypes) == inputTypes) {
            try {
                eisDescriptor.emplace(portalDescriptor(connection, owner, session.path, remoteDesktop, "ConnectToEIS"));
            } catch (const std::runtime_error& error) {
                // Portal backends without ConnectToEIS keep the legacy Notify methods.
                logError(error);
            }
        }
        if (eisDescriptor) {
            auto input = std::make_unique<EisInput>(std::move(*eisDescriptor));
            input->waitForDevices(stop);
            eis = std::move(input);
        }
#endif
        std::optional<ClipboardPipes> pipes;
        ClipboardSelection selection;
        if (clipboardEnabled) {
            pipes.emplace([this](std::uint64_t capture, std::string mime, std::vector<std::uint8_t> bytes) {
                if (reverseCapture.intercept(capture, mime, bytes)) return;
                std::lock_guard lock(observerMutex);
                if (clipboardObserver) clipboardObserver(std::move(mime), std::move(bytes));
            });
        }
        checkStop(stop);
        {
            std::lock_guard lock(stateMutex);
            const auto mode = cursorMode ? static_cast<PortalCursorMode>(cursorMode) : PortalCursorMode::Hidden;
            active.emplace(Active{connection, owner, session.path, std::move(streams), allowed, mode, clipboardEnabled,
                                  std::move(remote), std::move(eis)});
            authorizing = false;
        }
        readyChanged.notify_all();
        std::fprintf(stderr, "LanRemote Wayland cursor_mode=%u clipboard=%d\n", cursorMode, static_cast<int>(clipboardEnabled));

        while (!stop.stop_requested() && !inputOverloaded &&
               dbus_connection_read_write(connection.get(), pollIntervalMs)) {
            while (Message signal{dbus_connection_pop_message(connection.get()), dbus_message_unref}) {
                if (sessionClosed(signal, owner, session.path)) {
                    setUnavailable();
                    return true;
                }
                if (pipes) {
                    try {
                        clipboardSignal(signal, connection, owner, session.path, selection, *pipes);
                    } catch (const std::exception&) {
                        // Malformed clipboard signals or lost selections leave capture and input active.
                    }
                }
            }
            {
                std::lock_guard lock(stateMutex);
                if (active->eis && !active->eis->dispatch()) {
                    break;
                }
            }
            if (!stop.stop_requested()) {
                serviceOpenRequest(connection, owner, session.path);
                if (pipes) {
                    serviceSelection(connection, owner, session.path, selection, *pipes);
                    for (const auto& [serial, success, fileSelection] : pipes->takeCompleted()) {
                        try {
                            writeDone(connection, owner, session.path, serial, success);
                            if (success && fileSelection) {
                                std::lock_guard lock(stateMutex);
                                ++fileSelectionTransfers;
                                fileSelectionChanged.notify_all();
                            }
                        } catch (const std::exception&) {
                            // A clipboard completion must not interrupt capture or input.
                        }
                    }
                }
            }
        }
        setUnavailable();
        if (inputOverloaded.exchange(false)) {
            std::fputs("LanRemote: closing the Wayland session because the input bus stopped draining.\n", stderr);
        }
        return true;
    }

    void notify(const char* member, std::uint32_t device, bool stateful,
                const auto& appendInput, const auto& sendEis) {
        std::lock_guard lock(stateMutex);
        if (!active || (active->devices & device) == 0 || inputOverloaded) {
            return;
        }
        if (active->eis) {
            sendEis(*active->eis);
            return;
        }
        notifyLegacy(member, stateful, appendInput);
    }

    void notifyLegacy(const char* member, bool stateful, const auto& appendInput) {
        if (dbus_connection_get_outgoing_size(active->connection.get()) >= maxOutgoingBytes) {
            // Lost button or key transitions cannot be reconciled. End the
            // portal session so the compositor releases the emulated devices.
            if (stateful) {
                inputOverloaded = true;
            }
            return;
        }
        auto message = method(active->owner.c_str(), portalPath, remoteDesktop, member);
        auto output = appendTo(message);
        append(output, DBUS_TYPE_OBJECT_PATH, active->path.c_str());
        options(output, [](Iter&) {});
        appendInput(output);
        dbus_message_set_no_reply(message.get(), true);
        checkMemory(dbus_connection_send(active->connection.get(), message.get(), nullptr));
        dbus_connection_flush(active->connection.get());
    }
};

WaylandPortal::WaylandPortal() : impl_(std::make_unique<Impl>()) {}
WaylandPortal::~WaylandPortal() { close(); }

void WaylandPortal::setPermissionLostCallback(std::function<void()> callback) {
    std::lock_guard lock(impl_->stateMutex);
    impl_->permissionLost = std::move(callback);
}

void WaylandPortal::requestAuthorization() { impl_->requestAuthorization(); }

bool WaylandPortal::canCaptureScreen() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active && !impl_->active->streams.empty();
}

bool WaylandPortal::canInjectInput() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active && (impl_->active->devices & inputTypes) == inputTypes;
}

std::string_view WaylandPortal::inputBackend() const {
    std::lock_guard lock(impl_->stateMutex);
    if (!impl_->active) {
        return {};
    }
    return impl_->active->eis ? "wayland-eis" : "wayland-legacy";
}

PortalCursorMode WaylandPortal::cursorMode() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active ? impl_->active->cursorMode : PortalCursorMode::Hidden;
}

bool WaylandPortal::ready() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->fullyReady();
}

bool WaylandPortal::waitUntilReady() const {
    std::unique_lock lock(impl_->stateMutex);
    impl_->readyChanged.wait_for(lock, 155s, [&] { return !impl_->authorizing; });
    return impl_->fullyReady();
}

std::vector<PortalStream> WaylandPortal::streams() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active ? impl_->active->streams : std::vector<PortalStream>{};
}

void WaylandPortal::updateStreamGeometry(std::uint32_t node, int width, int height, WaylandCrop crop) {
    std::lock_guard lock(impl_->stateMutex);
    if (!impl_->active) {
        return;
    }
    auto& streams = impl_->active->streams;
    const auto stream = std::ranges::find(streams, node, &PortalStream::nodeId);
    if (stream != streams.end()) {
        stream->streamWidth = width;
        stream->streamHeight = height;
        stream->crop = crop;
    }
}

int WaylandPortal::openPipeWireRemote() { return impl_->openPipeWireRemote(); }

bool WaylandPortal::clipboardAvailable() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active && impl_->active->clipboardEnabled;
}

std::uint64_t WaylandPortal::beginReverseClipboardCapture() {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->active && impl_->active->clipboardEnabled ? impl_->reverseCapture.begin() : 0;
}

void WaylandPortal::endReverseClipboardCapture() {
    impl_->reverseCapture.end();
}

std::vector<std::filesystem::path> WaylandPortal::waitForCapturedFiles(std::uint64_t generation,
                                                                      std::chrono::milliseconds timeout) {
    if (generation == 0) return {};
    return impl_->reverseCapture.wait(generation, timeout);
}

std::uint64_t WaylandPortal::fileSelectionTransferCount() const {
    std::lock_guard lock(impl_->stateMutex);
    return impl_->fileSelectionTransfers;
}

bool WaylandPortal::waitForFileSelectionConsumed(std::uint64_t after, std::chrono::milliseconds timeout,
                                                  std::stop_token stop) {
    std::unique_lock lock(impl_->stateMutex);
    impl_->fileSelectionChanged.wait_for(lock, stop, timeout, [this, after] {
        return impl_->fileSelectionTransfers > after || !impl_->active || !impl_->active->clipboardEnabled;
    });
    return !stop.stop_requested() && impl_->fileSelectionTransfers > after;
}

void WaylandPortal::setClipboardObserver(ClipboardObserver callback) {
    std::lock_guard lock(impl_->observerMutex);
    impl_->clipboardObserver = std::move(callback);
}

void WaylandPortal::setClipboardFilesWrittenObserver(std::function<void(std::size_t)> callback) {
    std::lock_guard lock(impl_->observerMutex);
    impl_->clipboardFilesWrittenObserver = std::move(callback);
}

void WaylandPortal::setClipboardContent(std::string mime, std::vector<std::uint8_t> data) {
    if (data.empty() || data.size() > clipboardLimit || (mime != clipboardTextMime && mime != clipboardPngMime)) return;
    impl_->enqueueSelection({{std::move(mime), std::move(data), {}}, {}, {}, {}});
}

void WaylandPortal::setClipboardFiles(const std::vector<std::filesystem::path>& paths) {
    if (formatWaylandFileSelection("text/uri-list", paths).empty()) return;
    impl_->enqueueSelection({{std::string(clipboardFileListMime), {}, paths}, {}, {}, {}});
}

bool WaylandPortal::setClipboardFilesSync(const std::vector<std::filesystem::path>& paths, std::stop_token stop) {
    if (stop.stop_requested() || formatWaylandFileSelection("text/uri-list", paths).empty()) return false;
    const auto deadline = Clock::now() + 4s;
    auto done = std::make_shared<std::promise<bool>>();
    auto result = done->get_future();
    if (!impl_->enqueueSelection({{std::string(clipboardFileListMime), {}, paths}, done, deadline, stop})) return false;
    while (!stop.stop_requested() && Clock::now() < deadline) {
        if (result.wait_for(10ms) == std::future_status::ready) return result.get();
    }
    return false;
}

void WaylandPortal::close() noexcept {
    std::lock_guard lifecycle(impl_->lifecycleMutex);
    impl_->stopWorker();
}

bool WaylandPortal::notifyPointerMotionAbsolute(std::uint32_t node, float normX, float normY) {
    std::lock_guard lock(impl_->stateMutex);
    if (!impl_->active || !(impl_->active->devices & pointer) || impl_->inputOverloaded) {
        return false;
    }
    const auto& streams = impl_->active->streams;
    const auto stream = std::ranges::find(streams, node, &PortalStream::nodeId);
    if (stream == streams.end() ||
        ((stream->streamWidth <= 0 || stream->streamHeight <= 0) && (stream->width <= 0 || stream->height <= 0))) {
        return false;
    }
    const auto [x, y] = waylandPointerPosition(normX, normY, stream->width, stream->height,
                                               stream->streamWidth, stream->streamHeight, stream->crop);
    if (impl_->active->eis) {
        return impl_->active->eis->move(*stream, x, y);
    }
    const auto [localX, localY] = waylandLogicalPosition(x, y, stream->streamWidth, stream->streamHeight,
                                                         stream->width, stream->height);
    impl_->notifyLegacy("NotifyPointerMotionAbsolute", false, [&](Iter& output) {
        append(output, DBUS_TYPE_UINT32, node);
        append(output, DBUS_TYPE_DOUBLE, localX);
        append(output, DBUS_TYPE_DOUBLE, localY);
    });
    return true;
}

void WaylandPortal::notifyPointerButton(int code, bool down) {
    impl_->notify("NotifyPointerButton", pointer, true, [&](Iter& output) {
        append(output, DBUS_TYPE_INT32, dbus_int32_t{code});
        append(output, DBUS_TYPE_UINT32, dbus_uint32_t{down});
    }, [&](PortalInput& input) { input.button(code, down); });
}

void WaylandPortal::notifyPointerAxis(double dx, double dy) {
    impl_->notify("NotifyPointerAxis", pointer, false, [&](Iter& output) {
        append(output, DBUS_TYPE_DOUBLE, dx);
        append(output, DBUS_TYPE_DOUBLE, dy);
    }, [&](PortalInput& input) { input.scroll(dx, dy); });
}

void WaylandPortal::notifyPointerAxisDiscrete(std::uint32_t axis, int steps) {
    impl_->notify("NotifyPointerAxisDiscrete", pointer, false, [&](Iter& output) {
        append(output, DBUS_TYPE_UINT32, axis);
        append(output, DBUS_TYPE_INT32, dbus_int32_t{steps});
    }, [&](PortalInput& input) { input.scrollDiscrete(axis == 1 ? steps : 0, axis == 0 ? steps : 0); });
}

void WaylandPortal::notifyKeyboardKeycode(int code, bool down) {
    impl_->notify("NotifyKeyboardKeycode", keyboard, true, [&](Iter& output) {
        append(output, DBUS_TYPE_INT32, dbus_int32_t{code});
        append(output, DBUS_TYPE_UINT32, dbus_uint32_t{down});
    }, [&](PortalInput& input) { input.key(code, down); });
}

} // namespace lanremote::wayland
