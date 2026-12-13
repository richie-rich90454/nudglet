// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/public_http_hop.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <stop_token>
#include <string_view>
#include <variant>

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::perform_public_http_hop;

TEST_CASE("public HTTP hops require consent and reject private destinations", "[public-http]") {
    const auto no_consent = perform_public_http_hop("http://127.0.0.1/", false);
    REQUIRE(std::holds_alternative<OperationError>(no_consent));
    REQUIRE(std::get<OperationError>(no_consent).code == OperationErrorCode::permission_denied);

    const auto private_host = perform_public_http_hop("http://127.0.0.1/", true);
    REQUIRE(std::holds_alternative<OperationError>(private_host));
    REQUIRE(std::get<OperationError>(private_host).code == OperationErrorCode::permission_denied);
}

TEST_CASE("public HTTP hops validate URL policy before opening a socket", "[public-http]") {
    const auto credential_url = perform_public_http_hop("https://user:pass@example.org/", true);
    REQUIRE(std::holds_alternative<OperationError>(credential_url));
    REQUIRE(std::get<OperationError>(credential_url).code == OperationErrorCode::invalid_input);

    const auto nonstandard_port = perform_public_http_hop("https://example.org:8443/", true);
    REQUIRE(std::holds_alternative<OperationError>(nonstandard_port));
    REQUIRE(std::get<OperationError>(nonstandard_port).code == OperationErrorCode::invalid_input);

    const auto unbounded_timeout =
        perform_public_http_hop("https://example.org/", true, std::chrono::seconds{16});
    REQUIRE(std::holds_alternative<OperationError>(unbounded_timeout));
    REQUIRE(std::get<OperationError>(unbounded_timeout).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = perform_public_http_hop("https://example.org/", true,
                                                   std::chrono::seconds{1}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    REQUIRE(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}
