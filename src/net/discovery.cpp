#include "net/discovery.hpp"

#include "core/protocol.hpp"
#include "net/network_utils.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

#include <arpa/inet.h>
#include <mdns.h>
#include <net/if.h>
#include <poll.h>
#include <spdlog/spdlog.h>

namespace lanremote {
namespace {

using Clock = std::chrono::steady_clock;

mdns_string_t dnsString(std::string_view value) { return {value.data(), value.size()}; }
std::string_view view(mdns_string_t value) {
    return value.length == 0 ? std::string_view{} : std::string_view(value.str, value.length);
}

std::string dnsName(mdns_string_t name) {
    std::string result(view(name));
    for (char& ch : result) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return result;
}

const char* osName(OsType os) {
    switch (os) {
    case OsType::MacOS: return "macos";
    case OsType::Linux: return "linux";
    case OsType::Unknown: return "unknown";
    }
    return "unknown";
}

OsType parseOs(std::string_view os) {
    if (os == "macos") {
        return OsType::MacOS;
    }
    if (os == "linux") {
        return OsType::Linux;
    }
    return OsType::Unknown;
}

class Socket {
public:
    explicit Socket(int fd) : fd_(fd) {
        if (fd_ < 0) {
            throw std::system_error(errno, std::generic_category(), "Open mDNS IPv4 socket");
        }
    }
    ~Socket() { mdns_socket_close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

sockaddr_in multicastAddress(std::uint16_t port) {
    sockaddr_in address{};
#ifdef __APPLE__
    address.sin_len = sizeof(address);
#endif
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    return address;
}

int openDiscoverySocket(const NetworkInterface& interface) {
    auto address = multicastAddress(MDNS_PORT);
    if (!interface.address.empty()) {
        inet_pton(AF_INET, interface.address.c_str(), &address.sin_addr);
    }
    // The library joins 224.0.0.251 on this address and binds UDP 5353.
    return mdns_socket_open_ipv4(&address);
}

sockaddr_in localMulticastAddress() {
    const Socket socket(::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    auto remote = multicastAddress(MDNS_PORT);
    remote.sin_addr.s_addr = htonl(0xe00000fb);
    if (::connect(socket.get(), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) != 0) {
        throw std::system_error(errno, std::generic_category(), "Find the IPv4 multicast interface");
    }
    sockaddr_in local{};
    socklen_t size = sizeof(local);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&local), &size) != 0) {
        throw std::system_error(errno, std::generic_category(), "Read the local multicast address");
    }
    return local;
}

std::string ipv4String(const sockaddr_in& address) {
    std::array<char, INET_ADDRSTRLEN> value{};
    return inet_ntop(AF_INET, &address.sin_addr, value.data(), value.size()) ? value.data() : "";
}

struct Peer {
    DeviceInfo device;
    std::string target;
    Clock::time_point ptr_expiry{};
    Clock::time_point srv_expiry{};
    Clock::time_point txt_expiry{};
    bool compatible{};
};

struct Address {
    std::string value;
    Clock::time_point expiry;
};

class DiscoveryInterface {
public:
    DiscoveryInterface(const NetworkInterface& interface, Discovery::DeviceCallback callback,
                       std::optional<DeviceInfo> advertisement,
                    std::chrono::milliseconds interval)
        : socket_(openDiscoverySocket(interface)), callback_(std::move(callback)), interval_(interval),
          advertisement_(std::move(advertisement)) {
        constexpr unsigned char mDnsTtl = 255;
        if (::setsockopt(socket_.get(), IPPROTO_IP, IP_MULTICAST_TTL, &mDnsTtl, sizeof(mDnsTtl)) != 0) {
            throw std::system_error(errno, std::generic_category(), "Set mDNS multicast TTL");
        }
        if (!interface.address.empty()) {
            in_addr address{};
            inet_pton(AF_INET, interface.address.c_str(), &address);
            if (::setsockopt(fd(), IPPROTO_IP, IP_MULTICAST_IF, &address, sizeof(address)) != 0) {
                throw std::system_error(errno, std::generic_category(), "Select the mDNS multicast interface");
            }
#ifdef IP_MULTICAST_ALL
            const int allInterfaces = 0;
            if (::setsockopt(fd(), IPPROTO_IP, IP_MULTICAST_ALL, &allInterfaces, sizeof(allInterfaces)) != 0) {
                throw std::system_error(errno, std::generic_category(), "Restrict mDNS multicast reception");
            }
#elif defined(IP_BOUND_IF)
            const unsigned index = if_nametoindex(interface.name.c_str());
            if (!index || ::setsockopt(fd(), IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index)) != 0) {
                throw std::system_error(errno, std::generic_category(), "Bind the mDNS interface");
            }
#endif
        }
        if (advertisement_) {
            const auto label = "lanremote-" + generateRandomHex(6);
            instance_ = label + "." + discoveryService;
            target_ = label + ".local.";
            ptr_.name = dnsString(discoveryService);
            ptr_.type = MDNS_RECORDTYPE_PTR;
            ptr_.data.ptr.name = dnsString(instance_);
            records_[0].name = dnsString(instance_);
            records_[0].type = MDNS_RECORDTYPE_SRV;
            records_[0].data.srv = {0, 0, advertisement_->port, dnsString(target_)};
            records_[1].name = dnsString(target_);
            records_[1].type = MDNS_RECORDTYPE_A;
            auto address = multicastAddress(0);
            if (interface.address.empty()) {
                try {
                    address = localMulticastAddress();
                } catch (const std::system_error&) {
                    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                }
            } else {
                inet_pton(AF_INET, interface.address.c_str(), &address.sin_addr);
            }
            records_[1].data.a.addr = address;
            const std::array<std::pair<std::string_view, std::string_view>, 4> txt{{
                {"os", osName(advertisement_->os)}, {"fp", advertisement_->fingerprint_prefix},
                {"ver", "1"}, {"name", advertisement_->device_name}
            }};
            for (std::size_t i = 0; i < txt.size(); ++i) {
                auto& record = records_[i + 2];
                record.name = dnsString(instance_);
                record.type = MDNS_RECORDTYPE_TXT;
                record.data.txt = {dnsString(txt[i].first), dnsString(txt[i].second)};
            }
        }
    }

    int fd() const { return socket_.get(); }

    void announce() {
        if (advertisement_ &&
            mdns_announce_multicast(fd(), output_.data(), sizeof(output_), ptr_,
                                    nullptr, 0, records_.data(), records_.size()) < 0) {
            spdlog::warn("mDNS announcement could not be sent");
        }
    }

    void goodbye() {
        if (advertisement_) {
            mdns_goodbye_multicast(fd(), output_.data(), sizeof(output_), ptr_,
                                   nullptr, 0, records_.data(), records_.size());
        }
    }

    void receive(std::stop_token stop) {
        readDatagram();
        if (callback_ && !stop.stop_requested()) {
            publish(stop);
        }
    }

    void scan(Clock::time_point now) {
        if (callback_) {
            scanPeers(now);
        }
    }

private:
    void readDatagram() {
        std::array<char, 12> header{};
        auto length = ::recv(socket_.get(), header.data(), header.size(), MSG_PEEK);
        if (length >= static_cast<ssize_t>(header.size())) {
            mdns_socket_listen(socket_.get(), input_.data(), sizeof(input_), handleRecord, this);
        } else if (length >= 0) {
            ::recv(socket_.get(), header.data(), header.size(), 0);
        }
    }

    void scanPeers(Clock::time_point now) {
        std::erase_if(peers_, [now](const auto& item) {
            const auto& peer = item.second;
            return std::max({peer.ptr_expiry, peer.srv_expiry, peer.txt_expiry}) <= now;
        });
        std::erase_if(addresses_, [now](const auto& item) { return item.second.expiry <= now; });
        query(MDNS_RECORDTYPE_PTR, discoveryService);
        for (const auto& [instance, peer] : peers_) {
            if (peer.ptr_expiry > now && (peer.srv_expiry <= now || peer.txt_expiry <= now)) {
                query(MDNS_RECORDTYPE_ANY, instance);
            }
        }
    }

    void query(mdns_record_type_t type, std::string_view name) {
        if (mdns_query_send(socket_.get(), type, name.data(), name.size(),
                            output_.data(), sizeof(output_), 0) < 0) {
            spdlog::debug("mDNS query could not be sent for {}", name);
        }
    }

    void publish(std::stop_token stop) {
        const auto now = Clock::now();
        for (const auto& [instance, peer] : peers_) {
            if (stop.stop_requested()) {
                break;
            }
            if (peer.ptr_expiry <= now || peer.srv_expiry <= now || peer.txt_expiry <= now || !peer.compatible) {
                continue;
            }
            auto device = peer.device;
            if (const auto address = addresses_.find(peer.target);
                address != addresses_.end() && address->second.expiry > now) {
                device.host = address->second.value;
            }
            const auto last = published_.find(instance);
            if (device.host.empty() || (last != published_.end() && last->second > now)) {
                continue;
            }

            published_[instance] = now + interval_;
            try {
                callback_(device);
            } catch (const std::exception& error) {
                spdlog::warn("mDNS device callback failed: {}", error.what());
            } catch (...) {
                spdlog::warn("mDNS device callback failed");
            }
        }
        std::erase_if(published_, [now](const auto& item) { return item.second <= now; });
    }

    static int handleRecord(int sock, const sockaddr* from, std::size_t from_size,
                            mdns_entry_type_t entry, std::uint16_t id, std::uint16_t type,
                            std::uint16_t record_class, std::uint32_t ttl, const void* data,
                            std::size_t size, std::size_t name_offset, std::size_t,
                            std::size_t offset, std::size_t length, void* context) noexcept {
        auto& self = *static_cast<DiscoveryInterface*>(context);
        try {
            std::array<char, 256> label{};
            const auto name = dnsName(mdns_string_extract(data, size, &name_offset, label.data(), label.size()));
            const bool response = (static_cast<const std::uint8_t*>(data)[2] & 0x80) != 0;
            if (!response && entry == MDNS_ENTRYTYPE_QUESTION) {
                self.answer(sock, from, from_size, id, type, record_class, name);
            } else if (response && (entry == MDNS_ENTRYTYPE_ANSWER || entry == MDNS_ENTRYTYPE_ADDITIONAL) &&
                       self.callback_) {
                self.remember(from, type, ttl, name, data, size, offset, length);
            }
        } catch (...) {
            return 1;
        }
        return 0;
    }

    void answer(int sock, const sockaddr* from, std::size_t from_size, std::uint16_t id,
                std::uint16_t type, std::uint16_t record_class, const std::string& name) {
        if (!advertisement_) {
            return;
        }
        const mdns_record_t* response = nullptr;
        if (name == discoveryService && (type == MDNS_RECORDTYPE_PTR || type == MDNS_RECORDTYPE_ANY)) {
            response = &ptr_;
        } else if (name == instance_ && (type == MDNS_RECORDTYPE_SRV || type == MDNS_RECORDTYPE_ANY)) {
            response = &records_[0];
        } else if (name == instance_ && type == MDNS_RECORDTYPE_TXT) {
            answerTxt(sock, from, from_size, id, record_class, name);
            return;
        } else if (name == target_ && (type == MDNS_RECORDTYPE_A || type == MDNS_RECORDTYPE_ANY)) {
            response = &records_[1];
        }
        if (!response) {
            return;
        }

        std::array<mdns_record_t, 6> extra{};
        std::size_t count{};
        for (const auto& record : records_) {
            if (&record != response) {
                extra[count++] = record;
            }
        }
        if (record_class & MDNS_UNICAST_RESPONSE) {
            mdns_query_answer_unicast(sock, from, from_size, output_.data(), sizeof(output_), id,
                static_cast<mdns_record_type_t>(type), name.data(), name.size(),
                *response, nullptr, 0, extra.data(), count);
        } else {
            mdns_query_answer_multicast(sock, output_.data(), sizeof(output_), *response,
                                        nullptr, 0, extra.data(), count);
        }
    }

    // The library's general answer helpers only coalesce TXT in additional or authority records.
    void answerTxt(int sock, const sockaddr* from, std::size_t from_size, std::uint16_t id,
                   std::uint16_t record_class, const std::string& name) {
        auto* buffer = output_.data();
        mdns_header_t header{};
        header.flags = htons(0x8400);
        header.answer_rrs = htons(1);
        const bool unicast = (record_class & MDNS_UNICAST_RESPONSE) != 0;
        if (unicast) {
            header.query_id = htons(id);
            header.questions = htons(1);
        }
        std::memcpy(buffer, &header, sizeof(header));
        mdns_string_table_t strings{};
        void* end = reinterpret_cast<char*>(buffer) + sizeof(header);
        if (unicast) {
            end = mdns_answer_add_question_unicast(buffer, sizeof(output_), end, MDNS_RECORDTYPE_TXT,
                                                   name.data(), name.size(), &strings);
        }
        end = mdns_answer_add_txt_record(buffer, sizeof(output_), end, records_.data() + 2,
                                         records_.size() - 2, unicast ? static_cast<int>(MDNS_CLASS_IN)
                                             : MDNS_CLASS_IN | MDNS_CACHE_FLUSH,
                                         unicast ? 10 : 120, &strings);
        if (end) {
            const auto length = static_cast<char*>(end) - reinterpret_cast<char*>(buffer);
            if (unicast) {
                mdns_unicast_send(sock, from, from_size, buffer, length);
            } else {
                mdns_multicast_send(sock, buffer, length);
            }
        }
    }

    void remember(const sockaddr* from, std::uint16_t type, std::uint32_t ttl, const std::string& name,
                  const void* data, std::size_t size, std::size_t offset, std::size_t length) {
        const auto expiry = Clock::now() + std::chrono::seconds(ttl);
        std::array<char, 256> label{};
        if (type == MDNS_RECORDTYPE_PTR && name == discoveryService) {
            const auto instance = dnsName(mdns_record_parse_ptr(data, size, offset, length, label.data(), label.size()));
            if (instance != instance_ && instance.ends_with(std::string(".") + discoveryService)) {
                if (auto* peer = findPeer(instance)) {
                    peer->ptr_expiry = expiry;
                }
            }
        } else if (type == MDNS_RECORDTYPE_A && length == 4 && name.ends_with(".local.") &&
                   (addresses_.size() < 1024 || addresses_.contains(name))) {
            sockaddr_in address{};
            mdns_record_parse_a(data, size, offset, length, &address);
            addresses_[name] = {ipv4String(address), expiry};
        } else if ((type == MDNS_RECORDTYPE_SRV || type == MDNS_RECORDTYPE_TXT) &&
                   name != instance_ && name.ends_with(std::string(".") + discoveryService)) {
            auto* peer = findPeer(name);
            if (!peer) {
                return;
            }
            if (type == MDNS_RECORDTYPE_SRV) {
                const auto srv = mdns_record_parse_srv(data, size, offset, length, label.data(), label.size());
                if (srv.port != 0) {
                    peer->device.port = srv.port;
                    peer->target = dnsName(srv.name);
                    if (from->sa_family == AF_INET) {
                        peer->device.host = ipv4String(*reinterpret_cast<const sockaddr_in*>(from));
                    }
                    peer->srv_expiry = expiry;
                }
            } else {
                readTxt(*peer, name, data, size, offset, length);
                peer->txt_expiry = expiry;
            }
        }
    }

    Peer* findPeer(const std::string& instance) {
        if (const auto found = peers_.find(instance); found != peers_.end()) {
            return &found->second;
        }
        if (peers_.size() >= 1024) {
            return nullptr;
        }
        return &peers_[instance];
    }

    static void readTxt(Peer& peer, const std::string& name, const void* data, std::size_t size,
                        std::size_t offset, std::size_t length) {
        peer.device.device_name = name.substr(0, name.size() - std::string_view(discoveryService).size() - 1);
        peer.device.os = OsType::Unknown;
        peer.device.fingerprint_prefix.clear();
        peer.compatible = false;
        std::array<mdns_record_txt_t, 16> fields{};
        const auto count = mdns_record_parse_txt(data, size, offset, length, fields.data(), fields.size());
        for (std::size_t i = 0; i < count; ++i) {
            const auto key = view(fields[i].key);
            const auto value = view(fields[i].value);
            if (key == "os") {
                peer.device.os = parseOs(value);
            } else if (key == "fp") {
                peer.device.fingerprint_prefix = value;
            } else if (key == "ver") {
                peer.compatible = value == "1";
            } else if (key == "name" && !value.empty()) {
                peer.device.device_name = value;
            }
        }
    }

    Socket socket_;
    Discovery::DeviceCallback callback_;
    std::chrono::milliseconds interval_;
    std::optional<DeviceInfo> advertisement_;
    std::string instance_;
    std::string target_;
    mdns_record_t ptr_{};
    std::array<mdns_record_t, 6> records_{};
    std::array<std::uint32_t, 4096> input_{};
    std::array<std::uint32_t, 512> output_{};
    std::map<std::string, Peer> peers_;
    std::map<std::string, Address> addresses_;
    std::map<std::string, Clock::time_point> published_;
};

class DiscoveryWorker {
public:
    DiscoveryWorker(const Discovery::DeviceCallback& callback, const std::optional<DeviceInfo>& advertisement,
                    std::chrono::milliseconds interval) : interval_(interval) {
        for (const auto& interface : localLanInterfaces(true)) {
            try {
                interfaces_.push_back(std::make_unique<DiscoveryInterface>(interface, callback, advertisement, interval));
            } catch (const std::system_error& error) {
                spdlog::warn("Cannot open mDNS on {} ({}): {}", interface.name, interface.address, error.what());
            }
        }
        if (interfaces_.empty()) {
            try {
                interfaces_.push_back(std::make_unique<DiscoveryInterface>(NetworkInterface{}, callback,
                                                                            advertisement, interval));
            } catch (const std::system_error&) {
                // A machine without a default multicast route can still discover on loopback.
#ifdef __APPLE__
                const NetworkInterface loopback{"lo0", "127.0.0.1"};
#else
                const NetworkInterface loopback{"lo", "127.0.0.1"};
#endif
                interfaces_.push_back(std::make_unique<DiscoveryInterface>(loopback, callback,
                                                                            advertisement, interval));
            }
        }
    }

    void run(std::stop_token stop) {
        std::vector<pollfd> watchers;
        for (const auto& interface : interfaces_) {
            watchers.push_back({interface->fd(), POLLIN, 0});
        }
        auto nextScan = Clock::now();
        auto nextAnnouncement = nextScan;
        while (!stop.stop_requested()) {
            const auto now = Clock::now();
            if (now >= nextAnnouncement) {
                for (const auto& interface : interfaces_) {
                    interface->announce();
                }
                nextAnnouncement = now + std::chrono::seconds(60);
            }
            if (now >= nextScan) {
                for (const auto& interface : interfaces_) {
                    interface->scan(now);
                }
                nextScan = now + interval_;
            }
            const int result = ::poll(watchers.data(), static_cast<nfds_t>(watchers.size()), 100);
            if (result < 0 && errno != EINTR) {
                spdlog::warn("mDNS socket poll failed");
                break;
            }
            if (result > 0) {
                for (std::size_t i = 0; i < watchers.size() && !stop.stop_requested(); ++i) {
                    if (watchers[i].revents & POLLIN) {
                        interfaces_[i]->receive(stop);
                    } else if (watchers[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        spdlog::warn("mDNS socket disabled after poll error");
                        watchers[i].fd = -1;
                    }
                }
            }
        }
        for (const auto& interface : interfaces_) {
            interface->goodbye();
        }
    }

private:
    std::vector<std::unique_ptr<DiscoveryInterface>> interfaces_;
    std::chrono::milliseconds interval_;
};

} // namespace

Discovery::~Discovery() { stop(); }

void Discovery::start(DeviceCallback callback, std::optional<DeviceInfo> advertisement,
                      std::chrono::milliseconds interval) {
    if ((!callback && !advertisement) || interval <= std::chrono::milliseconds::zero() ||
        (advertisement && (advertisement->device_name.empty() || advertisement->device_name.size() > 250 ||
                           advertisement->port == 0 || advertisement->fingerprint_prefix.size() > 64))) {
        throw std::invalid_argument("Invalid mDNS discovery configuration");
    }

    std::jthread finished;
    {
        std::lock_guard lock(mutex_);
        if (worker_.joinable() && (!worker_.get_stop_token().stop_requested() ||
                                   worker_.get_id() == std::this_thread::get_id())) {
            throw std::logic_error("mDNS discovery is already running");
        }
        auto worker = std::make_unique<DiscoveryWorker>(callback, advertisement, interval);
        finished = std::move(worker_);
        worker_ = std::jthread([worker = std::move(worker)](std::stop_token token) {
            try {
                worker->run(token);
            } catch (const std::exception& error) {
                spdlog::warn("mDNS discovery failed: {}", error.what());
            }
        });
    }
}

void Discovery::stop() {
    std::jthread stopping;
    {
        std::lock_guard lock(mutex_);
        worker_.request_stop();
        if (worker_.get_id() != std::this_thread::get_id()) {
            stopping = std::move(worker_);
        }
    }
}

} // namespace lanremote
