// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_drop_transport.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <stop_token>
#include <string>
#include <type_traits>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::NativeLocalDropListener;
using nudglet::diagnostics::NativeLocalDropRecordTransport;

template <typename T>
void require_error(const nudglet::OperationResult<T>& result, OperationErrorCode expected) {
    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == expected);
}

} // namespace

TEST_CASE("native local drop transport rejects names and non-private routes before networking") {
    auto factory = nudglet::platform::make_native_local_drop_transport_factory();
    REQUIRE(factory != nullptr);
    const auto deadline = std::chrono::system_clock::now() + std::chrono::seconds{10};

    SECTION("hostnames never enter name resolution") {
        auto listener = factory->listen("localhost", 0U, deadline);
        require_error(listener, OperationErrorCode::invalid_input);

        auto connection = factory->connect("localhost", 443U, deadline);
        require_error(connection, OperationErrorCode::invalid_input);
    }

    SECTION("public, loopback, unspecified, and multicast addresses are unsupported") {
        auto public_connection = factory->connect("203.0.113.8", 4040U, deadline);
        require_error(public_connection, OperationErrorCode::unsupported);

        auto public_ipv4_connection = factory->connect("8.8.8.8", 4040U, deadline);
        require_error(public_ipv4_connection, OperationErrorCode::unsupported);

        auto carrier_grade_nat_connection = factory->connect("100.64.0.1", 4040U, deadline);
        require_error(carrier_grade_nat_connection, OperationErrorCode::unsupported);

        auto link_local_ipv4_connection = factory->connect("169.254.10.20", 4040U, deadline);
        require_error(link_local_ipv4_connection, OperationErrorCode::unsupported);

        auto loopback_connection = factory->connect("127.0.0.1", 4040U, deadline);
        require_error(loopback_connection, OperationErrorCode::unsupported);

        auto wildcard_listener = factory->listen("0.0.0.0", 0U, deadline);
        require_error(wildcard_listener, OperationErrorCode::unsupported);

        auto multicast_connection = factory->connect("ff02::1", 4040U, deadline);
        require_error(multicast_connection, OperationErrorCode::unsupported);

        auto public_ipv6_connection = factory->connect("2001:db8::1", 4040U, deadline);
        require_error(public_ipv6_connection, OperationErrorCode::unsupported);

        auto mapped_ipv6_connection = factory->connect("::ffff:10.1.2.3", 4040U, deadline);
        require_error(mapped_ipv6_connection, OperationErrorCode::unsupported);
    }

    SECTION("link-local IPv6 requires an explicit numeric interface index") {
        auto unscoped = factory->connect("fe80::1", 4040U, deadline);
        require_error(unscoped, OperationErrorCode::invalid_input);

        auto named_scope = factory->connect("fe80::1%Ethernet", 4040U, deadline);
        require_error(named_scope, OperationErrorCode::unsupported);

        auto malformed_scope = factory->connect("fe80::1%1%2", 4040U, deadline);
        require_error(malformed_scope, OperationErrorCode::unsupported);
    }

    SECTION("malformed literals and missing destination ports are rejected before networking") {
        auto not_an_address = factory->connect("10.1.2", 4040U, deadline);
        require_error(not_an_address, OperationErrorCode::invalid_input);

        auto no_port = factory->connect("10.1.2.3", 0U, deadline);
        require_error(no_port, OperationErrorCode::invalid_input);

        const std::string embedded_nul{"10.1.2.3\0.example", 17U};
        auto nul_address = factory->connect(embedded_nul, 4040U, deadline);
        require_error(nul_address, OperationErrorCode::invalid_input);

        const std::string oversized_address(
            nudglet::diagnostics::kLocalDropMaximumEndpointBytes + 1U, '1');
        auto oversized = factory->connect(oversized_address, 4040U, deadline);
        require_error(oversized, OperationErrorCode::invalid_input);
    }

    SECTION("cancellation is returned before socket creation") {
        std::stop_source source;
        source.request_stop();
        auto connection = factory->connect("10.1.2.3", 4040U, deadline, source.get_token());
        require_error(connection, OperationErrorCode::cancelled);
    }

    SECTION("expired connect deadline returns without attempting a connection") {
        auto connection = factory->connect("10.1.2.3", 4040U,
                                           std::chrono::system_clock::now() - std::chrono::seconds{1});
        require_error(connection, OperationErrorCode::io_error);
    }
}

TEST_CASE("native local drop transport framing limits are represented by the platform interface") {
    // These compile-time assertions keep the transport test bound to the same public contract
    // as the secure pairing and transfer layers without opening an external network socket.
    STATIC_REQUIRE(nudglet::diagnostics::kLocalDropMaximumPairingRecordBytes == 512U);
    STATIC_REQUIRE(nudglet::diagnostics::kLocalDropMaximumEncryptedRecordBytes == (256U << 10U) + 256U);
    STATIC_REQUIRE(std::is_abstract_v<NativeLocalDropListener>);
    STATIC_REQUIRE(std::is_abstract_v<NativeLocalDropRecordTransport>);
}
