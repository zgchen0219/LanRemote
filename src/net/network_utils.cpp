#include "net/network_utils.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <utility>

#if defined(__APPLE__)
#include <net/route.h>
#include <netinet6/in6_var.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>
#elif defined(__linux__)
#include <fstream>
#include <linux/if_addr.h>
#include <map>
#include <sstream>
#endif

namespace lanremote {
namespace {

std::optional<std::uint32_t> ipv4(std::string_view text) {
    if (text.find('\0') != std::string_view::npos) return std::nullopt;
    in_addr address{};
    if (inet_pton(AF_INET, std::string(text).c_str(), &address) != 1) return std::nullopt;
    return ntohl(address.s_addr);
}

bool privateAddress(std::uint32_t ip) {
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}

bool fakeIp(std::uint32_t ip) { return (ip >> 17) == 0x6309; }

bool physical(const NetworkInterface& interface) {
    constexpr std::array prefixes{"docker", "veth", "br-", "virbr", "utun", "Meta", "awdl", "llw", "anpi"};
    return !(interface.flags & IFF_POINTOPOINT) &&
        std::ranges::none_of(prefixes, [&](std::string_view prefix) { return interface.name.starts_with(prefix); });
}

bool usable(const NetworkInterface& interface, bool multicast, bool strict) {
    const auto ip = ipv4(interface.address);
    if (!(interface.flags & IFF_UP) || (interface.flags & IFF_LOOPBACK) ||
        (multicast && !(interface.flags & IFF_MULTICAST)) || !ip ||
        (*ip >> 24) == 127 || *ip == 0 || (*ip >> 28) == 0xe) {
        return false;
    }
    return !strict || (physical(interface) && (*ip >> 16) != 0xa9fe && !fakeIp(*ip));
}

std::string addressText(const sockaddr* address) {
    if (!address) return {};
    std::array<char, INET6_ADDRSTRLEN> text{};
    if (address->sa_family == AF_INET) {
        inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(address)->sin_addr, text.data(), text.size());
    } else if (address->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr, text.data(), text.size());
    }
    return text.data();
}

#if defined(__APPLE__)
Ipv6AddressState ipv6State(const ifaddrs& entry) {
    const int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) return Ipv6AddressState::Unusable;
    in6_ifreq request{};
    strlcpy(request.ifr_name, entry.ifa_name, sizeof(request.ifr_name));
    request.ifr_ifru.ifru_addr = *reinterpret_cast<const sockaddr_in6*>(entry.ifa_addr);
    const int status = ioctl(fd, SIOCGIFAFLAG_IN6, &request);
    close(fd);
    if (status < 0 ||
        (request.ifr_ifru.ifru_flags6 & (IN6_IFF_DEPRECATED | IN6_IFF_TENTATIVE | IN6_IFF_DUPLICATED))) {
        return Ipv6AddressState::Unusable;
    }
    return request.ifr_ifru.ifru_flags6 & IN6_IFF_TEMPORARY ? Ipv6AddressState::Temporary : Ipv6AddressState::Stable;
}
#elif defined(__linux__)
using Ipv6Flags = std::map<std::pair<std::string, std::string>, unsigned>;

Ipv6Flags readIpv6Flags() {
    std::ifstream input("/proc/net/if_inet6");
    Ipv6Flags result;
    std::string address, name;
    unsigned index{}, prefix{}, scope{}, flags{};
    while (input >> address >> std::hex >> index >> prefix >> scope >> flags >> name) {
        if (address.size() != 32) continue;
        std::string expanded = address.substr(0, 4);
        for (std::size_t pos = 4; pos < address.size(); pos += 4) {
            expanded += ':';
            expanded.append(address, pos, 4);
        }
        sockaddr_in6 endpoint{};
        endpoint.sin6_family = AF_INET6;
        if (inet_pton(AF_INET6, expanded.c_str(), &endpoint.sin6_addr) == 1) {
            result[{name, addressText(reinterpret_cast<const sockaddr*>(&endpoint))}] = flags;
        }
    }
    return result;
}

Ipv6AddressState ipv6State(const Ipv6Flags& all, const NetworkInterface& interface) {
    const auto found = all.find({interface.name, interface.address});
    // Linux reports failed DAD as DADFAILED.
    if (found == all.end() || (found->second & (IFA_F_DEPRECATED | IFA_F_TENTATIVE | IFA_F_DADFAILED))) {
        return Ipv6AddressState::Unusable;
    }
    return found->second & IFA_F_TEMPORARY ? Ipv6AddressState::Temporary : Ipv6AddressState::Stable;
}
#endif

std::vector<NetworkInterface> localInterfaces(bool ipv6) {
    ifaddrs* entries{};
    if (getifaddrs(&entries) != 0) return {};
    const std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> owner(entries, freeifaddrs);
#if defined(__linux__)
    const auto ipv6Flags = ipv6 ? readIpv6Flags() : Ipv6Flags{};
#endif
    std::vector<NetworkInterface> all;
    for (auto* entry = entries; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr) continue;
        const auto family = entry->ifa_addr->sa_family;
        if (family != AF_INET && (!ipv6 || family != AF_INET6)) continue;
        auto address = addressText(entry->ifa_addr);
        if (address.empty()) continue;
        NetworkInterface interface{entry->ifa_name, std::move(address), entry->ifa_flags,
                                   addressText(entry->ifa_netmask)};
        if (family == AF_INET6) {
#if defined(__APPLE__)
            interface.ipv6_state = ipv6State(*entry);
#elif defined(__linux__)
            interface.ipv6_state = ipv6State(ipv6Flags, interface);
#endif
        }
        all.push_back(std::move(interface));
    }
    return all;
}

} // namespace

std::vector<NetworkInterface> selectLanInterfaces(const std::vector<NetworkInterface>& interfaces, bool multicast) {
    std::vector<NetworkInterface> selected;
    std::ranges::copy_if(interfaces, std::back_inserter(selected), [&](const auto& item) {
        return usable(item, multicast, true);
    });
    if (selected.empty() && !multicast) {
        std::ranges::copy_if(interfaces, std::back_inserter(selected), [&](const auto& item) {
            return usable(item, multicast, false);
        });
    }
    std::stable_sort(selected.begin(), selected.end(), [](const auto& a, const auto& b) {
        return privateAddress(*ipv4(a.address)) > privateAddress(*ipv4(b.address));
    });
    return selected;
}

std::vector<NetworkInterface> localLanInterfaces(bool multicast) {
    return selectLanInterfaces(localInterfaces(false), multicast);
}

std::vector<NetworkInterface> selectGlobalIpv6Interfaces(const std::vector<NetworkInterface>& interfaces) {
    std::vector<NetworkInterface> selected;
    std::ranges::copy_if(interfaces, std::back_inserter(selected), [](const auto& item) {
        in6_addr address{};
        return (item.flags & IFF_UP) && !(item.flags & IFF_LOOPBACK) && physical(item) &&
            item.ipv6_state != Ipv6AddressState::Unusable &&
            inet_pton(AF_INET6, item.address.c_str(), &address) == 1 && (address.s6_addr[0] & 0xe0) == 0x20;
    });
    std::ranges::stable_sort(selected, {}, &NetworkInterface::ipv6_state);
    return selected;
}

std::vector<NetworkInterface> localGlobalIpv6Interfaces() {
    return selectGlobalIpv6Interfaces(localInterfaces(true));
}

std::string primaryPhysicalInterfaceName(const std::vector<NetworkInterface>& interfaces) {
    std::vector<NetworkInterface> ipv4Candidates;
    std::ranges::copy_if(interfaces, std::back_inserter(ipv4Candidates), [](const auto& item) {
        return usable(item, false, true);
    });
    std::stable_sort(ipv4Candidates.begin(), ipv4Candidates.end(), [](const auto& a, const auto& b) {
        const bool aRunning = (a.flags & IFF_RUNNING) != 0;
        const bool bRunning = (b.flags & IFF_RUNNING) != 0;
        if (aRunning != bRunning) return aRunning > bRunning;
        return privateAddress(*ipv4(a.address)) > privateAddress(*ipv4(b.address));
    });
    if (!ipv4Candidates.empty()) {
        return ipv4Candidates.front().name;
    }
    const auto ipv6Candidates = selectGlobalIpv6Interfaces(interfaces);
    if (!ipv6Candidates.empty()) {
        return ipv6Candidates.front().name;
    }
    return {};
}

namespace {

bool isEligiblePhysical(const std::vector<NetworkInterface>& interfaces, std::string_view name) {
    return std::ranges::any_of(interfaces, [&](const auto& item) {
        if (item.name != name) return false;
        if (usable(item, false, true)) return true;
        in6_addr addr{};
        return (item.flags & IFF_UP) && !(item.flags & IFF_LOOPBACK) && physical(item) &&
            item.ipv6_state != Ipv6AddressState::Unusable &&
            inet_pton(AF_INET6, item.address.c_str(), &addr) == 1 && (addr.s6_addr[0] & 0xe0) == 0x20;
    });
}

std::string defaultRoutePhysicalInterface(const std::vector<NetworkInterface>& interfaces) {
#if defined(__linux__)
    std::ifstream routeFile("/proc/net/route");
    std::string line;
    std::getline(routeFile, line); // header
    std::vector<std::pair<int, std::string>> defaults;
    while (std::getline(routeFile, line)) {
        std::istringstream iss(line);
        std::string iface, dest, gw, mask;
        unsigned flags = 0;
        int refcnt = 0, use = 0, metric = 0;
        if (!(iss >> iface >> dest >> gw >> std::hex >> flags >> std::dec >> refcnt >> use >> metric >> mask)) {
            continue;
        }
        if (dest == "00000000" && mask == "00000000" && isEligiblePhysical(interfaces, iface)) {
            defaults.emplace_back(metric, std::move(iface));
        }
    }
    std::stable_sort(defaults.begin(), defaults.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    if (!defaults.empty()) {
        return defaults.front().second;
    }
#elif defined(__APPLE__)
    std::array<int, 6> mib{CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0};
    std::size_t size = 0;
    if (::sysctl(mib.data(), static_cast<unsigned>(mib.size()), nullptr, &size, nullptr, 0) == 0 && size > 0) {
        std::vector<char> buffer(size);
        if (::sysctl(mib.data(), static_cast<unsigned>(mib.size()), buffer.data(), &size, nullptr, 0) == 0) {
            auto roundUp = [](std::size_t len) -> std::size_t {
                return len > 0 ? (1 + ((len - 1) | (sizeof(std::uint32_t) - 1))) : sizeof(std::uint32_t);
            };
            std::size_t offset = 0;
            while (offset + sizeof(rt_msghdr) <= size) {
                const auto* rtm = reinterpret_cast<const rt_msghdr*>(buffer.data() + offset);
                if (rtm->rtm_msglen == 0 || offset + rtm->rtm_msglen > size) break;
                if ((rtm->rtm_flags & RTF_UP) && (rtm->rtm_flags & RTF_GATEWAY) && (rtm->rtm_addrs & RTA_DST)) {
                    const char* cursor = buffer.data() + offset + sizeof(rt_msghdr);
                    const char* end = buffer.data() + offset + rtm->rtm_msglen;
                    const sockaddr_in* dst = nullptr;
                    const sockaddr_in* mask = nullptr;
                    for (int bit = 0; bit < RTAX_MAX && cursor < end; ++bit) {
                        if (!(rtm->rtm_addrs & (1 << bit))) continue;
                        const auto* sa = reinterpret_cast<const sockaddr*>(cursor);
                        if (bit == RTAX_DST && sa->sa_family == AF_INET) {
                            dst = reinterpret_cast<const sockaddr_in*>(sa);
                        } else if (bit == RTAX_NETMASK && sa->sa_family == AF_INET) {
                            mask = reinterpret_cast<const sockaddr_in*>(sa);
                        }
                        cursor += roundUp(sa->sa_len);
                    }
                    const bool isDefault = dst && dst->sin_addr.s_addr == 0 && (!mask || mask->sin_addr.s_addr == 0);
                    if (isDefault && rtm->rtm_index != 0) {
                        std::array<char, IF_NAMESIZE> ifname{};
                        if (::if_indextoname(rtm->rtm_index, ifname.data()) &&
                            isEligiblePhysical(interfaces, ifname.data())) {
                            return std::string(ifname.data());
                        }
                    }
                }
                offset += rtm->rtm_msglen;
            }
        }
    }
#else
    (void)interfaces;
#endif
    return {};
}

} // namespace

std::string primaryPhysicalInterfaceName() {
    const auto all = localInterfaces(true);
    if (auto routed = defaultRoutePhysicalInterface(all); !routed.empty()) {
        return routed;
    }
    return primaryPhysicalInterfaceName(all);
}

bool isSamePrivateSubnet(std::string_view local_ipv4, std::string_view netmask, std::string_view peer_ipv4) {
    const auto local = ipv4(local_ipv4);
    const auto peer = ipv4(peer_ipv4);
    const auto mask = ipv4(netmask);
    if (!local || !peer || !mask || !*mask || !privateAddress(*local) || !privateAddress(*peer)) return false;
    const std::uint32_t hosts = ~*mask;
    return (hosts & (hosts + 1u)) == 0 && (*local & *mask) == (*peer & *mask);
}

bool isLocalLanPeer(std::string_view peer_ipv4) {
    return std::ranges::any_of(localInterfaces(false), [&](const auto& interface) {
        return usable(interface, false, true) && isSamePrivateSubnet(interface.address, interface.netmask, peer_ipv4);
    });
}

ProxyRiskInfo detectTunnelProxyRisk(const std::vector<NetworkInterface>& interfaces) {
    ProxyRiskInfo risk;
    for (const auto& interface : interfaces) {
        if (!(interface.flags & IFF_UP) || (interface.flags & IFF_LOOPBACK)) continue;
        const auto ip = ipv4(interface.address);
        in6_addr address{};
        const bool routedV6 = inet_pton(AF_INET6, interface.address.c_str(), &address) == 1 &&
            interface.ipv6_state != Ipv6AddressState::Unusable && !IN6_IS_ADDR_UNSPECIFIED(&address) &&
            !IN6_IS_ADDR_LOOPBACK(&address) && !IN6_IS_ADDR_LINKLOCAL(&address) && !IN6_IS_ADDR_MULTICAST(&address);
        const bool routedV4 = ip && *ip != 0 && (*ip >> 24) != 127 && (*ip >> 16) != 0xa9fe && (*ip >> 28) < 0xe;
        if ((ip && fakeIp(*ip)) || ((interface.name.starts_with("utun") || interface.name == "Meta") && (routedV4 || routedV6))) {
            risk.suspicious_interfaces.push_back(interface.name);
        }
    }
    auto& names = risk.suspicious_interfaces;
    std::ranges::sort(names);
    names.erase(std::unique(names.begin(), names.end()), names.end());
    risk.suspected_tun_proxy = !names.empty();
    return risk;
}

ProxyRiskInfo detectTunnelProxyRisk() {
    return detectTunnelProxyRisk(localInterfaces(true));
}

} // namespace lanremote
