// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/terminology_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <variant>

using nudglet::OperationError;
using nudglet::diagnostics::TerminologyFindingKind;
using nudglet::diagnostics::TerminologyGlossary;
using nudglet::diagnostics::audit_terminology;

TEST_CASE("Terminology Auditor handles technical punctuation and product name variants") {
    TerminologyGlossary exact_terms;
    exact_terms.terms.push_back({"C#", {}, true});
    exact_terms.terms.push_back({"C++", {}, true});
    exact_terms.known_abbreviations.push_back("API");

    const auto technical = audit_terminology("The C# and C++ APIs are used here.", exact_terms);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(technical));
    const auto& technical_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(technical);
    CHECK(technical_report.findings.empty());

    TerminologyGlossary names;
    names.terms.push_back({"OpenAI", {"Open AI"}, true});
    const auto name_variant = audit_terminology("Our Open Ai release is ready.", names);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(name_variant));
    const auto& name_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(name_variant);
    REQUIRE(name_report.findings.size() == 1U);
    CHECK(name_report.findings.front().kind == TerminologyFindingKind::inconsistent_term);
    CHECK(name_report.findings.front().found_text == "Open Ai");
    CHECK(name_report.findings.front().preferred_term == "OpenAI");
}

TEST_CASE("Terminology Auditor classifies Unicode case expansions as capitalization") {
    TerminologyGlossary glossary;
    glossary.terms.push_back({"straße", {}, true});

    const auto result = audit_terminology("STRASSE", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TerminologyAuditReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().kind == TerminologyFindingKind::capitalization);
    CHECK(report.findings.front().byte_offset == 0U);
    CHECK(report.findings.front().byte_length == 7U);
}

TEST_CASE("Terminology Auditor reports glossary conflicts and bounded abbreviation findings") {
    TerminologyGlossary glossary;
    glossary.terms.push_back({"email", {"e-mail"}, true});
    glossary.known_abbreviations = {"JSON"};

    const auto conflict = audit_terminology("Use email and e-mail with JSON.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(conflict));
    const auto& conflict_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(conflict);
    REQUIRE(conflict_report.findings.size() == 2U);
    CHECK(conflict_report.findings[0].kind == TerminologyFindingKind::conflicting_term);
    CHECK(conflict_report.findings[1].kind == TerminologyFindingKind::conflicting_term);

    const auto abbreviation = audit_terminology("The API returns JSON.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(abbreviation));
    const auto& abbreviation_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(abbreviation);
    REQUIRE(abbreviation_report.findings.size() == 1U);
    CHECK(abbreviation_report.findings.front().kind == TerminologyFindingKind::undefined_abbreviation);
    CHECK(abbreviation_report.findings.front().found_text == "API");
    CHECK(abbreviation_report.findings.front().explanation.find("API") == std::string::npos);
}

TEST_CASE("Terminology glossary validation errors do not echo private glossary terms") {
    TerminologyGlossary glossary;
    glossary.terms.push_back({"private-product-name", {}, true});
    glossary.terms.push_back({"PRIVATE-PRODUCT-NAME", {}, true});

    const auto result = audit_terminology("No findings.", glossary);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).message.find("private-product-name") == std::string::npos);
}
