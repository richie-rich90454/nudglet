// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_authentication_analyzer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::EmailAuthenticationOptions;
using nudglet::diagnostics::EmailAuthenticationReport;
using nudglet::diagnostics::analyze_email_authentication_headers;

EmailAuthenticationReport report_of(const auto& result) {
    REQUIRE(std::holds_alternative<EmailAuthenticationReport>(result));
    return std::get<EmailAuthenticationReport>(result);
}

OperationError error_of(const auto& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Email authentication analyzer reports supplied SPF, DKIM, and DMARC claims without identities") {
    constexpr std::string_view headers =
        "From: Display Name <private-user@news.example>\r\n"
        "Authentication-Results: mx.example; spf=pass smtp.mailfrom=private-user@news.example; "
        "dkim=pass header.d=news.example; dmarc=pass header.from=news.example\r\n"
        "Subject: private-user@private.example must not appear in the report\r\n"
        "\r\nbody is ignored";

    const auto report = report_of(analyze_email_authentication_headers(headers));
    CHECK(report.header_count == 3U);
    REQUIRE(report.from_domains == std::vector<std::string>{"news.example"});
    REQUIRE(report.reported_results.size() == 3U);
    CHECK(report.reported_results[0].mechanism == "spf");
    CHECK(report.reported_results[0].result == "pass");
    CHECK(report.reported_results[0].identity_domain == "news.example");
    CHECK(report.reported_results[0].authserv_id == "mx.example");
    CHECK(report.reported_results[1].mechanism == "dkim");
    CHECK(report.reported_results[1].from_alignment == nudglet::diagnostics::EmailDomainAlignment::exact);
    CHECK(report.reported_results[2].mechanism == "dmarc");
    CHECK(report.reported_results[2].from_alignment == nudglet::diagnostics::EmailDomainAlignment::exact);
    CHECK(report.evidence_scope.find("no DNS lookup") != std::string::npos);

    std::string returned_text = report.evidence_scope;
    for (const auto& domain : report.from_domains) returned_text.append(domain);
    for (const auto& result : report.reported_results) {
        returned_text.append(result.mechanism).append(result.result).append(result.authserv_id)
            .append(result.identity_domain);
    }
    for (const auto& finding : report.findings) returned_text.append(finding.code).append(finding.message);
    CHECK(returned_text.find("private-user") == std::string::npos);
    CHECK(returned_text.find("private.example") == std::string::npos);
}

TEST_CASE("Email authentication analyzer extracts only parsed Received hosts and identifies chain candidates") {
    constexpr std::string_view headers =
        "From: sender@sample.example\n"
        "Received: from edge.sample.example by mx.sample.example; Tue, 1 Jan 2024 00:00:00 +0000\n"
        "Received: from relay.other.example by gateway.sample.example; Tue, 1 Jan 2024 00:00:00 +0000\n"
        "Authentication-Results: mx.sample.example; spf=fail smtp.mailfrom=sender@sample.example\n"
        "\n";
    const auto report = report_of(analyze_email_authentication_headers(headers));
    REQUIRE(report.received_hops.size() == 2U);
    CHECK(report.received_hops[0].from_host == "edge.sample.example");
    CHECK(report.received_hops[0].by_host == "mx.sample.example");
    CHECK(report.received_hops[1].from_host == "relay.other.example");
    CHECK(report.received_chain_has_inconsistencies);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.code == "received_chain_mismatch";
    }));
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.message.find("sender@") != std::string::npos;
    }));
}

TEST_CASE("Email authentication analyzer handles missing claims, malformed fields, and truncation") {
    const auto missing = report_of(analyze_email_authentication_headers(
        "malformed header line\nFrom: sender@example.test\n\n"));
    CHECK(std::any_of(missing.findings.begin(), missing.findings.end(), [](const auto& finding) {
        return finding.code == "authentication_results_missing";
    }));
    CHECK(std::any_of(missing.findings.begin(), missing.findings.end(), [](const auto& finding) {
        return finding.code == "malformed_header_field";
    }));
    CHECK(missing.reported_results.empty());

    EmailAuthenticationOptions bounded;
    bounded.maximum_results = 1U;
    const auto truncated = report_of(analyze_email_authentication_headers(
        "From: sender@example.test\n"
        "Authentication-Results: mx.example; spf=pass smtp.mailfrom=sender@example.test; "
        "dkim=fail header.d=example.test\n\n", bounded));
    CHECK(truncated.reported_results.size() == 1U);
    CHECK(truncated.results_truncated == 1U);
    CHECK(std::any_of(truncated.findings.begin(), truncated.findings.end(), [](const auto& finding) {
        return finding.code == "reported_results_truncated";
    }));

    EmailAuthenticationOptions invalid;
    invalid.maximum_input_bytes = 0U;
    const auto invalid_result = error_of(analyze_email_authentication_headers("From: x@example.test\n", invalid));
    CHECK(invalid_result.code == OperationErrorCode::invalid_input);
}

TEST_CASE("Email authentication analyzer enforces input bounds and cancellation") {
    EmailAuthenticationOptions small;
    small.maximum_input_bytes = 8U;
    small.maximum_header_line_bytes = 8U;
    const auto too_large = error_of(analyze_email_authentication_headers("From: x@example.test\n", small));
    CHECK(too_large.code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = error_of(analyze_email_authentication_headers(
        "From: x@example.test\n", {}, cancellation.get_token()));
    CHECK(cancelled.code == OperationErrorCode::cancelled);
}

} // namespace
