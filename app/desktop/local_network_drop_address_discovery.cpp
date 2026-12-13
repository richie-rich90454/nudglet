// SPDX-License-Identifier: GPL-3.0-only
#include "local_network_drop_address_discovery.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

constexpr std::size_t kMaximumInterfaceRecords = 512U;
constexpr std::size_t kMaximumInterfaceNameBytes = 512U;
#if defined(_WIN32)
constexpr ULONG kMaximumAdapterBufferBytes = 4U << 20U;
#endif

struct ParsedAddress {
    std::string canonical;
    LocalDropHostAddressFamily family{LocalDropHostAddressFamily::ipv4};
};

[[nodiscard]] bool private_ipv4(const in_addr& address) noexcept {
    const auto* octets = reinterpret_cast<const unsigned char*>(&address.s_addr);
    return octets[0] == 10U ||
           (octets[0] == 172U && octets[1] >= 16U && octets[1] <= 31U) ||
           (octets[0] == 192U && octets[1] == 168U);
}

[[nodiscard]] bool all_zero(const in6_addr& address) noexcept {
    return std::all_of(address.s6_addr, address.s6_addr + 16,
                       [](unsigned char byte) { return byte == 0U; });
}

[[nodiscard]] bool ipv4_mapped(const in6_addr& address) noexcept {
    for (std::size_t index = 0U; index < 10U; ++index) {
        if (address.s6_addr[index] != 0U) return false;
    }
    return address.s6_addr[10] == 0xFFU && address.s6_addr[11] == 0xFFU;
}

[[nodiscard]] bool parse_and_normalize(std::string_view input, std::uint32_t interface_index,
                                       ParsedAddress& output) {
    if (input.empty() || input.size() > 128U || input.find('\0') != std::string_view::npos ||
        input.find('%') != std::string_view::npos) return false;
    const std::string text(input);

    in_addr ipv4{};
    if (::inet_pton(AF_INET, text.c_str(), &ipv4) == 1) {
        if (!private_ipv4(ipv4)) return false;
        std::array<char, INET_ADDRSTRLEN> rendered{};
        if (::inet_ntop(AF_INET, &ipv4, rendered.data(), static_cast<socklen_t>(rendered.size())) == nullptr)
            return false;
        output = {rendered.data(), LocalDropHostAddressFamily::ipv4};
        return true;
    }

    in6_addr ipv6{};
    if (::inet_pton(AF_INET6, text.c_str(), &ipv6) != 1 || all_zero(ipv6) || ipv4_mapped(ipv6)) return false;
    const bool loopback = ipv6.s6_addr[15] == 1U &&
        std::all_of(ipv6.s6_addr, ipv6.s6_addr + 15,
                    [](unsigned char byte) { return byte == 0U; });
    const bool multicast = ipv6.s6_addr[0] == 0xFFU;
    if (loopback || multicast) return false;

    const bool unique_local = (ipv6.s6_addr[0] & 0xFEU) == 0xFCU;
    const bool link_local = ipv6.s6_addr[0] == 0xFEU && (ipv6.s6_addr[1] & 0xC0U) == 0x80U;
    if (!unique_local && !link_local) return false;
    if (link_local && interface_index == 0U) return false;

    std::array<char, INET6_ADDRSTRLEN> rendered{};
    if (::inet_ntop(AF_INET6, &ipv6, rendered.data(), static_cast<socklen_t>(rendered.size())) == nullptr)
        return false;
    output.canonical = rendered.data();
    if (link_local) output.canonical.append("%").append(std::to_string(interface_index));
    output.family = link_local ? LocalDropHostAddressFamily::ipv6_link_local :
                                 LocalDropHostAddressFamily::ipv6_unique_local;
    return true;
}

[[nodiscard]] bool valid_interface_name(std::string_view name) noexcept {
    return !name.empty() && name.size() <= kMaximumInterfaceNameBytes &&
        name.find('\0') == std::string_view::npos;
}

[[nodiscard]] std::string safe_interface_name(std::string_view name) {
    std::string output;
    output.reserve(std::min(name.size(), kMaximumInterfaceNameBytes));
    static constexpr char hex[] = "0123456789ABCDEF";
    for (const unsigned char byte : name) {
        if (byte < 0x20U || byte == 0x7FU || byte == '@') {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0FU]);
        } else {
            output.push_back(static_cast<char>(byte));
        }
    }
    return output;
}

[[nodiscard]] unsigned family_rank(LocalDropHostAddressFamily family) noexcept {
    switch (family) {
    case LocalDropHostAddressFamily::ipv4: return 0U;
    case LocalDropHostAddressFamily::ipv6_unique_local: return 1U;
    case LocalDropHostAddressFamily::ipv6_link_local: return 2U;
    }
    return std::numeric_limits<unsigned>::max();
}

[[nodiscard]] std::string ipv4_text(const sockaddr_in& address) {
    std::array<char, INET_ADDRSTRLEN> rendered{};
    if (::inet_ntop(AF_INET, &address.sin_addr, rendered.data(), static_cast<socklen_t>(rendered.size())) == nullptr)
        return {};
    return rendered.data();
}

[[nodiscard]] std::string ipv6_text(const sockaddr_in6& address) {
    std::array<char, INET6_ADDRSTRLEN> rendered{};
    if (::inet_ntop(AF_INET6, &address.sin6_addr, rendered.data(), static_cast<socklen_t>(rendered.size())) == nullptr)
        return {};
    return rendered.data();
}

#if defined(_WIN32)
class WinsockLease final {
public:
    WinsockLease() noexcept {
        WSADATA data{};
        status_ = ::WSAStartup(MAKEWORD(2, 2), &data);
        if (status_ == 0) active_ = true;
    }
    ~WinsockLease() { if (active_) (void)::WSACleanup(); }
    [[nodiscard]] int status() const noexcept { return status_; }
private:
    int status_{WSASYSNOTREADY};
    bool active_{};
};

[[nodiscard]] std::string adapter_name(const IP_ADAPTER_ADDRESSES* adapter) {
    if (adapter->FriendlyName != nullptr) {
        const std::wstring_view friendly(adapter->FriendlyName);
        if (!friendly.empty() && friendly.size() <= 512U) {
            const int required = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, friendly.data(),
                static_cast<int>(friendly.size()), nullptr, 0, nullptr, nullptr);
            if (required > 0 && static_cast<std::size_t>(required) <= kMaximumInterfaceNameBytes) {
                std::string result(static_cast<std::size_t>(required), '\0');
                const int written = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, friendly.data(),
                    static_cast<int>(friendly.size()), result.data(), required, nullptr, nullptr);
                if (written == required) return result;
            }
        }
    }
    if (adapter->AdapterName != nullptr) {
        const std::string_view name(adapter->AdapterName,
            std::char_traits<char>::length(adapter->AdapterName));
        if (valid_interface_name(name)) return std::string(name);
    }
    const auto index = adapter->IfIndex != 0U ? adapter->IfIndex : adapter->Ipv6IfIndex;
    return "Interface " + std::to_string(index);
}

[[nodiscard]] bool collect_native_records(std::vector<LocalDropInterfaceAddressRecord>& records) {
    WinsockLease winsock;
    if (winsock.status() != 0) return false;

    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG buffer_size = 16U << 10U;
    std::vector<std::byte> buffer;
    ULONG result = ERROR_BUFFER_OVERFLOW;
    for (unsigned attempt = 0U; attempt < 4U && result == ERROR_BUFFER_OVERFLOW; ++attempt) {
        if (buffer_size == 0U || buffer_size > kMaximumAdapterBufferBytes) return false;
        buffer.resize(buffer_size);
        result = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buffer_size);
        if (result == ERROR_BUFFER_OVERFLOW && buffer_size > kMaximumAdapterBufferBytes) return false;
    }
    if (result == ERROR_NO_DATA) return true;
    if (result != NO_ERROR) return false;

    const auto* adapters = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
    for (const auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        const bool up = adapter->OperStatus == IfOperStatusUp;
        const bool loopback = adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        const std::string name = adapter_name(adapter);
        for (const auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            if (records.size() >= kMaximumInterfaceRecords) return true;
            if (unicast->Address.lpSockaddr == nullptr) continue;
            const auto* socket_address = unicast->Address.lpSockaddr;
            if (socket_address->sa_family == AF_INET && unicast->Address.iSockaddrLength >= sizeof(sockaddr_in)) {
                const auto* address = reinterpret_cast<const sockaddr_in*>(socket_address);
                records.push_back({name, ipv4_text(*address), adapter->IfIndex, up, loopback});
            } else if (socket_address->sa_family == AF_INET6 &&
                       unicast->Address.iSockaddrLength >= sizeof(sockaddr_in6)) {
                const auto* address = reinterpret_cast<const sockaddr_in6*>(socket_address);
                std::uint32_t index = address->sin6_scope_id;
                if (index == 0U) index = adapter->Ipv6IfIndex != 0U ? adapter->Ipv6IfIndex : adapter->IfIndex;
                records.push_back({name, ipv6_text(*address), index, up, loopback});
            }
        }
    }
    return true;
}
#else
[[nodiscard]] bool collect_native_records(std::vector<LocalDropInterfaceAddressRecord>& records) {
    ifaddrs* raw_interfaces{};
    if (::getifaddrs(&raw_interfaces) != 0) return false;
    if (raw_interfaces == nullptr) return true;
    const auto free_interfaces = [](ifaddrs* value) { if (value != nullptr) ::freeifaddrs(value); };
    std::unique_ptr<ifaddrs, decltype(free_interfaces)> interfaces(raw_interfaces, free_interfaces);

    for (const auto* item = interfaces.get(); item != nullptr; item = item->ifa_next) {
        if (records.size() >= kMaximumInterfaceRecords) break;
        if (item->ifa_name == nullptr || item->ifa_addr == nullptr) continue;
        const auto name_length = ::strnlen(item->ifa_name, kMaximumInterfaceNameBytes + 1U);
        if (name_length == 0U || name_length > kMaximumInterfaceNameBytes) continue;
        const std::string name(item->ifa_name, name_length);
        const bool up = (item->ifa_flags & IFF_UP) != 0;
        const bool loopback = (item->ifa_flags & IFF_LOOPBACK) != 0;
        const auto index = static_cast<std::uint32_t>(::if_nametoindex(item->ifa_name));
        if (item->ifa_addr->sa_family == AF_INET) {
            const auto* address = reinterpret_cast<const sockaddr_in*>(item->ifa_addr);
            records.push_back({name, ipv4_text(*address), index, up, loopback});
        } else if (item->ifa_addr->sa_family == AF_INET6) {
            const auto* address = reinterpret_cast<const sockaddr_in6*>(item->ifa_addr);
            const std::uint32_t scope = address->sin6_scope_id != 0U ? address->sin6_scope_id : index;
            records.push_back({name, ipv6_text(*address), scope, up, loopback});
        }
    }
    return true;
}
#endif

} // namespace

std::vector<LocalDropHostAddress> rank_local_drop_host_addresses(
    std::span<const LocalDropInterfaceAddressRecord> records) {
#if defined(_WIN32)
    WinsockLease winsock;
    if (winsock.status() != 0) return {};
#endif
    std::vector<LocalDropHostAddress> addresses;
    addresses.reserve(std::min(records.size(), kMaximumInterfaceRecords));
    for (const auto& record : records) {
        if (addresses.size() >= kMaximumInterfaceRecords) break;
        if (!record.interface_up || record.loopback_interface || !valid_interface_name(record.interface_name)) continue;
        ParsedAddress parsed;
        if (!parse_and_normalize(record.numeric_address, record.interface_index, parsed)) continue;
        LocalDropHostAddress candidate{safe_interface_name(record.interface_name),
                                       std::move(parsed.canonical), parsed.family};
        const auto duplicate = std::find_if(addresses.begin(), addresses.end(), [&candidate](const auto& existing) {
            return existing.interface_name == candidate.interface_name &&
                   existing.numeric_address == candidate.numeric_address;
        });
        if (duplicate == addresses.end()) addresses.push_back(std::move(candidate));
    }
    std::stable_sort(addresses.begin(), addresses.end(), [](const auto& left, const auto& right) {
        return std::tuple{family_rank(left.family), left.interface_name, left.numeric_address} <
               std::tuple{family_rank(right.family), right.interface_name, right.numeric_address};
    });
    return addresses;
}

LocalDropAddressDiscoveryReport discover_local_drop_host_addresses() noexcept {
    LocalDropAddressDiscoveryReport report;
    try {
        std::vector<LocalDropInterfaceAddressRecord> records;
        records.reserve(64U);
        if (!collect_native_records(records)) {
            report.state = LocalDropAddressDiscoveryState::enumeration_unavailable;
            return report;
        }
        report.addresses = rank_local_drop_host_addresses(records);
        report.state = report.addresses.empty() ? LocalDropAddressDiscoveryState::no_usable_address :
                                                  LocalDropAddressDiscoveryState::available;
        return report;
    } catch (const std::bad_alloc&) {
        report.addresses.clear();
        report.state = LocalDropAddressDiscoveryState::enumeration_unavailable;
        return report;
    } catch (...) {
        report.addresses.clear();
        report.state = LocalDropAddressDiscoveryState::enumeration_unavailable;
        return report;
    }
}

} // namespace nudglet::desktop
