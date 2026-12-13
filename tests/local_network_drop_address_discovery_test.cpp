// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/local_network_drop_address_discovery.h"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

namespace {

using nudglet::desktop::LocalDropHostAddressFamily;
using nudglet::desktop::LocalDropInterfaceAddressRecord;
using nudglet::desktop::rank_local_drop_host_addresses;

} // namespace

TEST_CASE("Local Drop address candidates are private, usable, and ranked by connection preference") {
    const std::vector<LocalDropInterfaceAddressRecord> records{
        {"Wi-Fi", "fe80::20", 7U, true, false},
        {"Wi-Fi", "fd12:3456::20", 7U, true, false},
        {"Ethernet", "192.168.1.20", 4U, true, false},
        {"Ethernet", "10.4.0.12", 4U, true, false},
        {"Ethernet", "10.4.0.12", 4U, true, false},
        {"Loopback", "192.168.9.2", 1U, true, true},
        {"Down", "10.9.0.1", 9U, false, false},
        {"Wi-Fi", "203.0.113.4", 7U, true, false},
        {"Wi-Fi", "100.64.0.1", 7U, true, false},
        {"Wi-Fi", "169.254.10.20", 7U, true, false},
        {"Wi-Fi", "127.0.0.1", 7U, true, false},
        {"Wi-Fi", "0.0.0.0", 7U, true, false},
        {"Wi-Fi", "224.0.0.1", 7U, true, false},
        {"Wi-Fi", "2001:db8::1", 7U, true, false},
        {"Wi-Fi", "::", 7U, true, false},
        {"Wi-Fi", "::1", 7U, true, false},
        {"Wi-Fi", "ff02::1", 7U, true, false},
        {"Wi-Fi", "::ffff:192.168.1.20", 7U, true, false},
        {"Wi-Fi", "fe80::21", 0U, true, false},
        {"Wi-Fi", "fd12:3456::20", 7U, true, false},
    };

    const auto addresses = rank_local_drop_host_addresses(records);
    REQUIRE(addresses.size() == 4U);
    CHECK(addresses[0].family == LocalDropHostAddressFamily::ipv4);
    CHECK(addresses[0].numeric_address == "10.4.0.12");
    CHECK(addresses[1].family == LocalDropHostAddressFamily::ipv4);
    CHECK(addresses[1].numeric_address == "192.168.1.20");
    CHECK(addresses[2].family == LocalDropHostAddressFamily::ipv6_unique_local);
    CHECK(addresses[2].numeric_address == "fd12:3456::20");
    CHECK(addresses[3].family == LocalDropHostAddressFamily::ipv6_link_local);
    CHECK(addresses[3].numeric_address == "fe80::20%7");
}

TEST_CASE("Local Drop address discovery filtering safely yields no candidate for unusable interfaces") {
    const std::vector<LocalDropInterfaceAddressRecord> records{
        {"", "10.0.0.4", 1U, true, false},
        {"Wi-Fi", "fe80::1", 0U, true, false},
        {"Wi-Fi", "10.0.0.4%1", 1U, true, false},
        {"Wi-Fi", "fd00::2", 1U, false, false},
        {"lo", "fd00::3", 1U, true, true},
    };
    CHECK(rank_local_drop_host_addresses(records).empty());
    CHECK(rank_local_drop_host_addresses({}).empty());
}

TEST_CASE("Local Drop address labels escape controls before desktop display") {
    const std::vector<LocalDropInterfaceAddressRecord> records{
        {"Wi-Fi\n@host", "192.168.1.20", 7U, true, false},
    };
    const auto addresses = rank_local_drop_host_addresses(records);
    REQUIRE(addresses.size() == 1U);
    CHECK(addresses.front().interface_name == "Wi-Fi\\x0A\\x40host");
}
