// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/citation_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using nudglet::diagnostics::CitationAuditReport;
using nudglet::diagnostics::CitationFindingKind;
using nudglet::diagnostics::CitationNetworkOptions;
using nudglet::diagnostics::CitationNetworkStatus;
using nudglet::diagnostics::audit_citations;

[[nodiscard]] bool has_finding(const CitationAuditReport& report, CitationFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(), [kind](const auto& finding) {
        return finding.kind == kind;
    });
}

} // namespace

TEST_CASE("Citation Auditor matches only supplied reference data and reports correspondence issues") {
    const std::string source =
        "The claim has citations [1, 2].\n\nReferences\n"
        "[1] Example, A. (2020). Supplied sample title. Sample Journal. DOI: 10.1234/sample-a.\n"
        "[3] Example, B. (2021). Uncited sample title. Sample Journal. DOI: 10.1234/sample-b.\n";

    const auto result = audit_citations(source);

    REQUIRE(std::holds_alternative<CitationAuditReport>(result));
    const auto& report = std::get<CitationAuditReport>(result);
    CHECK(report.input_bytes == source.size());
    CHECK(report.citation_count == 1U);
    CHECK(report.reference_count == 2U);
    CHECK(report.doi_count == 2U);
    CHECK(has_finding(report, CitationFindingKind::missing_reference));
    CHECK(has_finding(report, CitationFindingKind::uncited_reference));
    REQUIRE(report.doi_identifiers.size() == 2U);
    CHECK(report.doi_identifiers[0] == "10.1234/sample-a");
    CHECK(report.doi_identifiers[1] == "10.1234/sample-b");
}

TEST_CASE("Citation Auditor recognizes DOI structure without claiming publication metadata verification") {
    const std::string source = "DOI: 10.1234/fictional-reference.\n";

    const auto result = audit_citations(source);

    REQUIRE(std::holds_alternative<CitationAuditReport>(result));
    const auto& report = std::get<CitationAuditReport>(result);
    REQUIRE(report.doi_identifiers.size() == 1U);
    CHECK(report.doi_identifiers.front() == "10.1234/fictional-reference");
    CHECK(report.findings.empty());
    CHECK(nudglet::diagnostics::is_valid_doi(report.doi_identifiers.front()));
}

TEST_CASE("Citation Auditor enforces text bounds, UTF-8 validity, and cancellation") {
    const std::string invalid_utf8("\xFF", 1U);
    const auto invalid = audit_citations(invalid_utf8);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string excessive(nudglet::diagnostics::kCitationAuditMaximumInputBytes + 1U, 'x');
    const auto oversized = audit_citations(excessive);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized));
    CHECK(std::get<nudglet::OperationError>(oversized).code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = audit_citations("A claim [1].", cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Citation Auditor requires consent and refuses private network targets without connecting") {
    const std::vector<std::string> urls{"http://127.0.0.1/private"};
    const CitationNetworkOptions no_consent{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = false};
    const auto denied = nudglet::diagnostics::check_citation_network_targets({}, urls, no_consent);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(denied));
    CHECK(std::get<nudglet::OperationError>(denied).code == nudglet::OperationErrorCode::permission_denied);

    const CitationNetworkOptions consented{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = true};
    const auto blocked = nudglet::diagnostics::check_citation_network_targets({}, urls, consented);
    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(blocked));
    const auto& checks = std::get<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(blocked);
    REQUIRE(checks.size() == 1U);
    CHECK(checks.front().status == CitationNetworkStatus::blocked_address);
}

TEST_CASE("Citation Auditor honors cancellation before beginning bounded remote checks") {
    const std::vector<std::string> dois{"10.1234/fictional-record"};
    const CitationNetworkOptions options{
        .resolve_dois = true, .check_urls = false, .user_confirmed_network_access = true};
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto result = nudglet::diagnostics::check_citation_network_targets(
        dois, {}, options, cancellation.get_token());

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}
