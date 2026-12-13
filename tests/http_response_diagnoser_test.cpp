// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/http_response_diagnoser.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::diagnose_http_response;
using nudglet::diagnostics::HttpResponseDiagnoserInput;
using nudglet::diagnostics::HttpResponseDiagnoserOptions;
using nudglet::diagnostics::HttpResponseDiagnoserReport;
using nudglet::diagnostics::HttpResponseExternalFailure;
using nudglet::diagnostics::HttpResponseFindingKind;

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

[[nodiscard]] bool has_kind(const HttpResponseDiagnoserReport& report, HttpResponseFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

[[nodiscard]] HttpResponseDiagnoserInput response_input(std::string_view message) {
    HttpResponseDiagnoserInput input;
    input.response_message = message;
    return input;
}

} // namespace

TEST_CASE("HTTP Response Diagnoser checks expected status and detects a truncated body offline") {
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 12\r\nContent-Type: application/json\r\n\r\n{\"id\":1}";
    auto input = response_input(response);
    HttpResponseDiagnoserOptions options;
    options.expected_statuses = {201, 204};

    const auto report = value_of(diagnose_http_response(input, options));

    CHECK_FALSE(report.network_access_performed);
    CHECK(report.response_status == 200);
    CHECK(report.response_version == "HTTP/1.1");
    CHECK(has_kind(report, HttpResponseFindingKind::unexpected_status));
    CHECK(has_kind(report, HttpResponseFindingKind::payload_truncated));
    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::content_type_body_mismatch));
    const auto truncated = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == HttpResponseFindingKind::payload_truncated;
    });
    REQUIRE(truncated != report.findings.end());
    CHECK(truncated->expected_bytes == 12U);
    CHECK(truncated->observed_bytes == 8U);
}

TEST_CASE("HTTP Response Diagnoser uses conservative body signatures without retaining contents") {
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nX-Api-Key: secret-value\r\n\r\n<!doctype html><title>private body</title>";

    const auto report = value_of(diagnose_http_response(response_input(response)));

    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().kind == HttpResponseFindingKind::content_type_body_mismatch);
    CHECK(report.findings.front().header_name == "content-type");
    CHECK(report.findings.front().detail.find("private body") == std::string::npos);
    CHECK(report.findings.front().detail.find("secret-value") == std::string::npos);
}

TEST_CASE("HTTP Response Diagnoser summarizes redirects without retaining path or query values") {
    const std::string response =
        "HTTP/1.1 302 Found\r\nLocation: https://user:password@cdn.example.test/private/customer-123?token=secret#frag\r\n\r\n";

    const auto report = value_of(diagnose_http_response(response_input(response)));

    REQUIRE(report.findings.size() == 1U);
    const auto& finding = report.findings.front();
    CHECK(finding.kind == HttpResponseFindingKind::redirect_target);
    CHECK(finding.header_name == "location");
    REQUIRE(finding.safe_location.has_value());
    CHECK(finding.safe_location->absolute);
    CHECK(finding.safe_location->scheme == "https");
    CHECK(finding.safe_location->host == "cdn.example.test");
    CHECK(finding.safe_location->path_segment_count == 2U);
    CHECK(finding.safe_location->has_query);
    CHECK(finding.safe_location->has_fragment);
    CHECK(finding.detail.find("password") == std::string::npos);
    CHECK(finding.detail.find("customer-123") == std::string::npos);
    CHECK(finding.detail.find("secret") == std::string::npos);
}

TEST_CASE("HTTP Response Diagnoser reports missing and non-redirect locations") {
    const auto missing = value_of(diagnose_http_response(response_input("HTTP/1.1 301 Moved\r\n\r\n")));
    CHECK(has_kind(missing, HttpResponseFindingKind::redirect_missing_location));

    const auto unexpected = value_of(diagnose_http_response(
        response_input("HTTP/1.1 200 OK\r\nLocation: ../next?private=1\r\n\r\n")));
    CHECK(has_kind(unexpected, HttpResponseFindingKind::location_without_redirect));
    for (const auto& finding : unexpected.findings) {
        CHECK(finding.detail.find("private") == std::string::npos);
    }

    const auto malformed = value_of(diagnose_http_response(response_input(
        "HTTP/1.1 302 Found\r\nLocation: https://example.test/private data?token=secret\r\n\r\n")));
    CHECK(has_kind(malformed, HttpResponseFindingKind::invalid_location));
    for (const auto& finding : malformed.findings) {
        CHECK(finding.detail.find("private data") == std::string::npos);
        CHECK(finding.detail.find("secret") == std::string::npos);
    }
}

TEST_CASE("HTTP Response Diagnoser handles duplicate and malformed headers without values") {
    const std::string response = "HTTP/1.1 200 OK\r\nX-Mode: first-secret\r\nX-Mode: second-secret\r\nBad Header: value-secret\r\n\r\nok";

    const auto report = value_of(diagnose_http_response(response_input(response)));

    CHECK(has_kind(report, HttpResponseFindingKind::inconsistent_header));
    CHECK(has_kind(report, HttpResponseFindingKind::malformed_header));
    for (const auto& finding : report.findings) {
        CHECK(finding.detail.find("first-secret") == std::string::npos);
        CHECK(finding.detail.find("second-secret") == std::string::npos);
        CHECK(finding.detail.find("value-secret") == std::string::npos);
    }
}

TEST_CASE("HTTP Response Diagnoser does not treat repeatable Set-Cookie fields as duplicates") {
    const std::string response =
        "HTTP/1.1 200 OK\r\nSet-Cookie: session=private-one\r\n"
        "Set-Cookie: preference=private-two\r\n\r\nok";

    const auto report = value_of(diagnose_http_response(response_input(response)));

    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::duplicate_header));
    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::inconsistent_header));
    for (const auto& finding : report.findings) {
        CHECK(finding.detail.find("private-one") == std::string::npos);
        CHECK(finding.detail.find("private-two") == std::string::npos);
    }
}

TEST_CASE("HTTP Response Diagnoser evaluates supplied preflight CORS context safely") {
    const std::string request =
        "OPTIONS /private-resource HTTP/1.1\r\nHost: api.example.test\r\nOrigin: https://app.example.test\r\n"
        "Access-Control-Request-Method: DELETE\r\nAccess-Control-Request-Headers: x-api-key, x-private\r\n\r\n";
    const std::string response =
        "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Credentials: true\r\nAccess-Control-Allow-Methods: GET, POST\r\n"
        "Access-Control-Allow-Headers: x-api-key\r\n\r\n";
    HttpResponseDiagnoserInput input;
    input.request_message = request;
    input.response_message = response;

    const auto report = value_of(diagnose_http_response(input));

    CHECK(report.request_method == "OPTIONS");
    CHECK(has_kind(report, HttpResponseFindingKind::cors_credentials_wildcard));
    CHECK(has_kind(report, HttpResponseFindingKind::cors_method_mismatch));
    CHECK(has_kind(report, HttpResponseFindingKind::cors_header_mismatch));
    for (const auto& finding : report.findings) {
        CHECK(finding.detail.find("app.example.test") == std::string::npos);
        CHECK(finding.detail.find("x-private") == std::string::npos);
    }
}

TEST_CASE("HTTP Response Diagnoser validates explicit CORS origin and cache variance") {
    auto input = response_input(
        "HTTP/1.1 200 OK\r\nAccess-Control-Allow-Origin: https://other.example.test\r\n\r\nbody");
    HttpResponseDiagnoserOptions options;
    options.cors_request = nudglet::diagnostics::HttpResponseCorsRequest{
        "https://app.example.test", std::nullopt, {}, false};

    const auto report = value_of(diagnose_http_response(input, options));

    CHECK(has_kind(report, HttpResponseFindingKind::cors_origin_mismatch));
    CHECK(has_kind(report, HttpResponseFindingKind::cors_cache_variance_missing));
    CHECK(report.findings.front().detail.find("app.example.test") == std::string::npos);
}

TEST_CASE("HTTP Response Diagnoser compares CORS origins using scheme and host case and default ports") {
    auto input = response_input(
        "HTTP/1.1 200 OK\r\nAccess-Control-Allow-Origin: HTTPS://APP.EXAMPLE.TEST:443\r\n"
        "Vary: Accept, Origin\r\n\r\nbody");
    HttpResponseDiagnoserOptions options;
    options.cors_request = nudglet::diagnostics::HttpResponseCorsRequest{
        "https://app.example.test", std::nullopt, {}, false};

    const auto report = value_of(diagnose_http_response(input, options));

    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::cors_origin_mismatch));
    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::cors_cache_variance_missing));
}

TEST_CASE("HTTP Response Diagnoser detects compression and transfer framing conflicts") {
    const std::string encoded =
        "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: 3\r\n"
        "Transfer-Encoding: chunked, gzip\r\n\r\nabc";

    const auto report = value_of(diagnose_http_response(response_input(encoded)));

    CHECK(has_kind(report, HttpResponseFindingKind::content_encoding_inconsistent));
    CHECK(has_kind(report, HttpResponseFindingKind::inconsistent_header));
    CHECK(has_kind(report, HttpResponseFindingKind::malformed_transfer_encoding));
}

TEST_CASE("HTTP Response Diagnoser accepts conservative gzip and zlib deflate signatures") {
    const std::string gzip_body("\x1f\x8b", 2U);
    const std::string gzip_message =
        "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Type: application/json\r\n\r\n" + gzip_body;
    const auto gzip_report = value_of(diagnose_http_response(response_input(gzip_message)));
    CHECK_FALSE(has_kind(gzip_report, HttpResponseFindingKind::content_encoding_inconsistent));
    CHECK_FALSE(has_kind(gzip_report, HttpResponseFindingKind::content_type_body_mismatch));

    const std::string deflate_body("\x78\x9c", 2U);
    const std::string deflate_message =
        "HTTP/1.1 200 OK\r\nContent-Encoding: deflate\r\n\r\n" + deflate_body;
    const auto deflate_report = value_of(diagnose_http_response(response_input(deflate_message)));
    CHECK_FALSE(has_kind(deflate_report, HttpResponseFindingKind::content_encoding_inconsistent));
}

TEST_CASE("HTTP Response Diagnoser checks chunked body framing and completion") {
    const std::string valid =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\ntest\r\n0\r\n\r\n";
    const auto valid_report = value_of(diagnose_http_response(response_input(valid)));
    CHECK_FALSE(has_kind(valid_report, HttpResponseFindingKind::payload_truncated));
    CHECK_FALSE(has_kind(valid_report, HttpResponseFindingKind::malformed_transfer_encoding));

    const std::string truncated =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n8\r\nshort";
    const auto truncated_report = value_of(diagnose_http_response(response_input(truncated)));
    CHECK(has_kind(truncated_report, HttpResponseFindingKind::payload_truncated));
}

TEST_CASE("HTTP Response Diagnoser reports explicitly supplied TLS and transport failures") {
    HttpResponseDiagnoserInput input;
    input.external_failure = HttpResponseExternalFailure::tls_certificate;

    const auto report = value_of(diagnose_http_response(input));

    CHECK_FALSE(report.network_access_performed);
    CHECK(has_kind(report, HttpResponseFindingKind::tls_failure));
    CHECK_FALSE(has_kind(report, HttpResponseFindingKind::transport_failure));
}

TEST_CASE("HTTP Response Diagnoser rejects HTTP/2 and malformed message boundaries") {
    const auto http2 = diagnose_http_response(response_input("HTTP/2 200\r\n\r\n"));
    CHECK(std::holds_alternative<OperationError>(http2));
    CHECK(error_of(http2).code == OperationErrorCode::invalid_input);

    const auto no_separator = diagnose_http_response(response_input("HTTP/1.1 200 OK\n\nbody"));
    CHECK(std::holds_alternative<OperationError>(no_separator));

    const auto pseudoheader = value_of(diagnose_http_response(
        response_input("HTTP/1.1 200 OK\r\n:status: 200\r\n\r\n")));
    CHECK(has_kind(pseudoheader, HttpResponseFindingKind::malformed_header));
}

TEST_CASE("HTTP Response Diagnoser applies bounded input and cancellation checks") {
    const std::string oversized_message =
        "HTTP/1.1 200 OK\r\n\r\n" +
        std::string(nudglet::diagnostics::kHttpResponseDiagnoserMaximumBodyBytes + 1U, 'a');
    auto oversized = response_input(oversized_message);
    const auto too_large = diagnose_http_response(oversized);
    CHECK(std::holds_alternative<OperationError>(too_large));

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = diagnose_http_response(response_input("HTTP/1.1 200 OK\r\n\r\n"), {}, stop.get_token());
    CHECK(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}

TEST_CASE("HTTP Response Diagnoser enforces header line and count limits") {
    std::string too_many = "HTTP/1.1 200 OK\r\n";
    for (std::size_t index = 0U; index <= nudglet::diagnostics::kHttpResponseDiagnoserMaximumHeaders; ++index) {
        too_many += "X-Header-" + std::to_string(index) + ": value\r\n";
    }
    too_many += "\r\n";
    const auto too_many_result = diagnose_http_response(response_input(too_many));
    CHECK(std::holds_alternative<OperationError>(too_many_result));

    const std::string too_long = "HTTP/1.1 200 OK\r\nX-Long: " +
                                 std::string(nudglet::diagnostics::kHttpResponseDiagnoserMaximumLineBytes, 'x') +
                                 "\r\n\r\n";
    const auto too_long_result = diagnose_http_response(response_input(too_long));
    CHECK(std::holds_alternative<OperationError>(too_long_result));
}

TEST_CASE("HTTP Response Diagnoser flags response bodies forbidden by status or HEAD") {
    const auto no_content = value_of(diagnose_http_response(
        response_input("HTTP/1.1 204 No Content\r\nContent-Length: 1\r\n\r\nx")));
    CHECK(has_kind(no_content, HttpResponseFindingKind::response_body_forbidden));

    HttpResponseDiagnoserInput input;
    const std::string request = "HEAD / HTTP/1.1\r\nHost: example.test\r\n\r\n";
    const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nunexpected";
    input.request_message = request;
    input.response_message = response;
    const auto head = value_of(diagnose_http_response(input));
    CHECK(has_kind(head, HttpResponseFindingKind::response_body_forbidden));
    CHECK_FALSE(has_kind(head, HttpResponseFindingKind::payload_truncated));

    input.response_message = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const auto head_metadata = value_of(diagnose_http_response(input));
    CHECK_FALSE(has_kind(head_metadata, HttpResponseFindingKind::payload_truncated));

    const auto not_modified = value_of(diagnose_http_response(
        response_input("HTTP/1.1 304 Not Modified\r\nContent-Length: 24\r\n\r\n")));
    CHECK_FALSE(has_kind(not_modified, HttpResponseFindingKind::payload_truncated));
}

TEST_CASE("HTTP Response Diagnoser enforces HTTP/1.1 Host requirements on supplied requests") {
    HttpResponseDiagnoserInput input;
    const std::string request = "GET / HTTP/1.1\r\n\r\n";
    const std::string response = "HTTP/1.1 200 OK\r\n\r\n";
    input.request_message = request;
    input.response_message = response;

    const auto report = value_of(diagnose_http_response(input));

    const auto host_finding = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.header_name == "host";
    });
    REQUIRE(host_finding != report.findings.end());
    CHECK(host_finding->kind == HttpResponseFindingKind::inconsistent_header);
}

TEST_CASE("HTTP Response Diagnoser JSON export omits sensitive values and gates redirect hostnames") {
    const std::string response =
        "HTTP/1.1 302 Found\r\nLocation: https://private.example.test/customer-123?token=secret\r\n"
        "X-Api-Key: header-secret\r\n\r\nbody-secret";
    const auto report = value_of(diagnose_http_response(response_input(response)));

    const auto private_json = nudglet::diagnostics::serialize_http_response_diagnoser_report_json(report);
    CHECK(private_json.find("private.example.test") == std::string::npos);
    CHECK(private_json.find("customer-123") == std::string::npos);
    CHECK(private_json.find("token=secret") == std::string::npos);
    CHECK(private_json.find("header-secret") == std::string::npos);
    CHECK(private_json.find("body-secret") == std::string::npos);
    CHECK(private_json.find("\"host\": null") != std::string::npos);

    const auto hostname_json = nudglet::diagnostics::serialize_http_response_diagnoser_report_json(report, true);
    CHECK(hostname_json.find("private.example.test") != std::string::npos);
    CHECK(hostname_json.find("customer-123") == std::string::npos);
    CHECK(hostname_json.find("token=secret") == std::string::npos);
    CHECK(hostname_json.find("header-secret") == std::string::npos);
    CHECK(hostname_json.find("body-secret") == std::string::npos);
}

