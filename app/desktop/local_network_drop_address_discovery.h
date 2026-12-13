// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace nudglet::desktop {

enum class LocalDropHostAddressFamily { ipv4, ipv6_unique_local, ipv6_link_local };

// A numeric address as reported for one local adapter. Interface state is carried separately
// so filtering and ordering can be covered without depending on the machine's live adapters.
struct LocalDropInterfaceAddressRecord {
    std::string interface_name;
    std::string numeric_address;
    std::uint32_t interface_index{};
    bool interface_up{};
    bool loopback_interface{};
};

struct LocalDropHostAddress {
    std::string interface_name;
    std::string numeric_address;
    LocalDropHostAddressFamily family{LocalDropHostAddressFamily::ipv4};
};

enum class LocalDropAddressDiscoveryState { available, no_usable_address, enumeration_unavailable };

struct LocalDropAddressDiscoveryReport {
    LocalDropAddressDiscoveryState state{LocalDropAddressDiscoveryState::enumeration_unavailable};
    std::vector<LocalDropHostAddress> addresses;
};

// Filters to RFC 1918 IPv4, IPv6 ULA, and scoped IPv6 link-local unicast addresses, then ranks
// RFC 1918 IPv4 first, ULA second, and link-local IPv6 third. The returned endpoint text is
// numeric only and compatible with the local-drop transport's scope syntax.
[[nodiscard]] std::vector<LocalDropHostAddress> rank_local_drop_host_addresses(
    std::span<const LocalDropInterfaceAddressRecord> records);

// Enumerates up, non-loopback adapters using native OS APIs. Enumeration failure is represented
// as a report state so callers can keep an explicit address override usable.
[[nodiscard]] LocalDropAddressDiscoveryReport discover_local_drop_host_addresses() noexcept;

} // namespace nudglet::desktop
