// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/network_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;

std::string valid_request() {
    return Json{{"protocol_version", nudglet::workers::kNetworkWorkerProtocolVersion},
                {"operation", "public_http_hop"},
                {"url", "https://example.org/article?q=value"},
                {"network_consent", true}}
        .dump();
}

std::string valid_hop() {
    return Json{{"protocol_version", nudglet::workers::kNetworkWorkerProtocolVersion},
                {"status_code", 301},
                {"location", "https://example.org/next"}}
        .dump();
}

} // namespace

TEST_CASE("Network worker request requires explicit boolean consent") {
    const auto accepted = nudglet::workers::decode_network_worker_hop_request(valid_request());
    REQUIRE(std::holds_alternative<nudglet::workers::NetworkWorkerHopRequest>(accepted));
    CHECK(std::get<nudglet::workers::NetworkWorkerHopRequest>(accepted).url ==
          "https://example.org/article?q=value");

    const auto rejects = [](const Json& value) {
        const auto decoded = nudglet::workers::decode_network_worker_hop_request(value.dump());
        REQUIRE(std::holds_alternative<nudglet::OperationError>(decoded));
        return std::get<nudglet::OperationError>(decoded).code;
    };
    SECTION("absent consent is never implied") {
        auto value = Json::parse(valid_request());
        value.erase("network_consent");
        CHECK(rejects(value) == nudglet::OperationErrorCode::permission_denied);
    }
    SECTION("false consent is rejected") {
        auto value = Json::parse(valid_request());
        value["network_consent"] = false;
        CHECK(rejects(value) == nudglet::OperationErrorCode::permission_denied);
    }
    SECTION("non-boolean consent is rejected") {
        auto value = Json::parse(valid_request());
        value["network_consent"] = "true";
        CHECK(rejects(value) == nudglet::OperationErrorCode::permission_denied);
    }
}

TEST_CASE("Network worker request validates shape, version, operation, and URL bounds") {
    const auto rejects = [](const Json& value) {
        return std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_network_worker_hop_request(value.dump()));
    };
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_request());
        value["protocol_version"] = 2U;
        CHECK(rejects(value));
    }
    SECTION("unsupported operation") {
        auto value = Json::parse(valid_request());
        value["operation"] = "list_entries";
        CHECK(rejects(value));
    }
    SECTION("extra member") {
        auto value = Json::parse(valid_request());
        value["archive_path"] = "C:/input.zip";
        CHECK(rejects(value));
    }
    SECTION("missing URL") {
        auto value = Json::parse(valid_request());
        value.erase("url");
        CHECK(rejects(value));
    }
    SECTION("empty URL") {
        auto value = Json::parse(valid_request());
        value["url"] = "";
        CHECK(rejects(value));
    }
    SECTION("over-long URL") {
        auto value = Json::parse(valid_request());
        value["url"] = std::string(nudglet::workers::kNetworkWorkerMaximumUrlBytes + 1U, 'a');
        CHECK(rejects(value));
    }
    SECTION("NUL byte in URL") {
        auto value = Json::parse(valid_request());
        value["url"] = std::string("https://example.org/\0tail", 25U);
        CHECK(rejects(value));
    }
}

TEST_CASE("Network worker request rejects duplicate members and malformed envelopes") {
    const auto duplicate = std::string{
        R"({"protocol_version":1,"operation":"public_http_hop","url":"https://example.org/",)"} +
        R"("url":"https://example.net/","network_consent":true})";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_network_worker_hop_request(duplicate)));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_network_worker_hop_request("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_network_worker_hop_request("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::workers::decode_network_worker_hop_request(
        std::string(nudglet::workers::kNetworkWorkerMaximumRequestBytes + 1U, ' '))));
}

TEST_CASE("Network worker hop response validates status and sanitized location") {
    const auto with_location = nudglet::workers::decode_network_worker_hop(valid_hop());
    REQUIRE(std::holds_alternative<nudglet::workers::NetworkWorkerHop>(with_location));
    CHECK(std::get<nudglet::workers::NetworkWorkerHop>(with_location).status_code == 301);
    REQUIRE(std::get<nudglet::workers::NetworkWorkerHop>(with_location).location.has_value());
    CHECK(*std::get<nudglet::workers::NetworkWorkerHop>(with_location).location ==
          "https://example.org/next");

    const auto no_status = nudglet::workers::decode_network_worker_hop(
        Json{{"protocol_version", nudglet::workers::kNetworkWorkerProtocolVersion},
             {"status_code", 0},
             {"location", nullptr}}
            .dump());
    REQUIRE(std::holds_alternative<nudglet::workers::NetworkWorkerHop>(no_status));
    CHECK(std::get<nudglet::workers::NetworkWorkerHop>(no_status).status_code == 0);
    CHECK_FALSE(std::get<nudglet::workers::NetworkWorkerHop>(no_status).location.has_value());
}

TEST_CASE("Network worker hop response rejects unsupported status and malformed locations") {
    const auto rejects = [](const Json& value) {
        return std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_network_worker_hop(value.dump()));
    };
    SECTION("status below the HTTP range") {
        auto value = Json::parse(valid_hop());
        value["status_code"] = 99;
        CHECK(rejects(value));
    }
    SECTION("status above the HTTP range") {
        auto value = Json::parse(valid_hop());
        value["status_code"] = 600;
        CHECK(rejects(value));
    }
    SECTION("empty location") {
        auto value = Json::parse(valid_hop());
        value["location"] = "";
        CHECK(rejects(value));
    }
    SECTION("over-long location") {
        auto value = Json::parse(valid_hop());
        value["location"] = std::string(nudglet::workers::kNetworkWorkerMaximumLocationBytes + 1U, 'a');
        CHECK(rejects(value));
    }
    SECTION("control byte in location") {
        auto value = Json::parse(valid_hop());
        value["location"] = "https://example.org/\u0001";
        CHECK(rejects(value));
    }
    SECTION("location of an unsupported type") {
        auto value = Json::parse(valid_hop());
        value["location"] = 42;
        CHECK(rejects(value));
    }
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_hop());
        value["protocol_version"] = 2U;
        CHECK(rejects(value));
    }
}

TEST_CASE("Network worker hop response rejects duplicate members and malformed envelopes") {
    const auto duplicate = std::string{
        R"({"protocol_version":1,"status_code":200,"status_code":204,"location":null})"};
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_network_worker_hop(duplicate)));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_network_worker_hop("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::workers::decode_network_worker_hop("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::workers::decode_network_worker_hop(
        std::string(nudglet::workers::kNetworkWorkerMaximumReportBytes + 1U, ' '))));
}
