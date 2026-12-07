#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lanremote {
enum class Ipv6AddressState : std::uint8_t { Stable, Temporary, Unusable };

struct NetworkInterface {
    std::string name;
    std::string address;
    unsigned flags{};
    std::string netmask{};
    Ipv6AddressState ipv6_state{Ipv6AddressState::Stable};
};
std::vector<NetworkInterface> selectLanInterfaces(const std::vector<NetworkInterface>& interfaces, bool multicast);
std::vector<NetworkInterface> localLanInterfaces(bool multicast);
std::vector<NetworkInterface> selectGlobalIpv6Interfaces(const std::vector<NetworkInterface>& interfaces);
std::vector<NetworkInterface> localGlobalIpv6Interfaces();
std::string primaryPhysicalInterfaceName(const std::vector<NetworkInterface>& interfaces);
std::string primaryPhysicalInterfaceName();
bool isSamePrivateSubnet(std::string_view local_ipv4, std::string_view netmask, std::string_view peer_ipv4);
bool isLocalLanPeer(std::string_view peer_ipv4);

struct ProxyRiskInfo {
    bool suspected_tun_proxy{};
    std::vector<std::string> suspicious_interfaces;
};

ProxyRiskInfo detectTunnelProxyRisk(const std::vector<NetworkInterface>& interfaces);
ProxyRiskInfo detectTunnelProxyRisk();
}
