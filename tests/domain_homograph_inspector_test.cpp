// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/domain_homograph_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::DomainHomographConfidence;
using nudglet::diagnostics::DomainHomographFinding;
using nudglet::diagnostics::DomainHomographFindingKind;
using nudglet::diagnostics::DomainHomographOptions;
using nudglet::diagnostics::DomainHomographReport;
using nudglet::diagnostics::inspect_domain_homograph;

[[nodiscard]] bool has_finding(const DomainHomographReport& report,
                               DomainHomographFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const DomainHomographFinding& finding) { return finding.kind == kind; });
}

[[nodiscard]] const DomainHomographFinding* find_finding(const DomainHomographReport& report,
                                                         DomainHomographFindingKind kind) {
    const auto found = std::find_if(report.findings.begin(), report.findings.end(),
                                    [kind](const DomainHomographFinding& finding) {
                                        return finding.kind == kind;
                                    });
    return found == report.findings.end() ? nullptr : &*found;
}

} // namespace

TEST_CASE("Domain Homograph Inspector normalizes an ordinary ASCII domain without a threat claim") {
    const auto result = inspect_domain_homograph("WWW.Example.COM.");
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));

    const auto& report = std::get<DomainHomographReport>(result);
    CHECK(report.input_domain == "WWW.Example.COM.");
    CHECK(report.unicode_domain == "www.example.com.");
    CHECK(report.ascii_domain == "www.example.com.");
    CHECK_FALSE(report.contains_internationalized_labels);
    CHECK_FALSE(report.input_contains_punycode);
    CHECK(report.labels.size() == 3U);
    CHECK(report.labels[1].unicode_label == "example");
    CHECK(report.labels[1].ascii_label == "example");
    CHECK(report.labels[1].scripts == std::vector<std::string>{"Latn"});
    CHECK_FALSE(report.visual_skeleton_is_ascii_domain_candidate);
    CHECK(report.findings.empty());
}

TEST_CASE("Domain Homograph Inspector reports Unicode and Punycode forms for IDN labels") {
    const auto unicode_result = inspect_domain_homograph("bücher.example");
    REQUIRE(std::holds_alternative<DomainHomographReport>(unicode_result));
    const auto& unicode_report = std::get<DomainHomographReport>(unicode_result);
    CHECK(unicode_report.unicode_domain == "bücher.example");
    CHECK(unicode_report.ascii_domain == "xn--bcher-kva.example");
    CHECK(unicode_report.contains_internationalized_labels);
    CHECK_FALSE(unicode_report.input_contains_punycode);
    REQUIRE(unicode_report.labels.size() == 2U);
    CHECK(unicode_report.labels[0].unicode_label == "bücher");
    CHECK(unicode_report.labels[0].ascii_label == "xn--bcher-kva");
    CHECK(unicode_report.labels[0].contains_non_ascii);
    CHECK_FALSE(unicode_report.labels[0].was_punycode_in_input);
    CHECK(has_finding(unicode_report, DomainHomographFindingKind::internationalized_label));

    const auto punycode_result = inspect_domain_homograph("XN--BCHER-KVA.example");
    REQUIRE(std::holds_alternative<DomainHomographReport>(punycode_result));
    const auto& punycode_report = std::get<DomainHomographReport>(punycode_result);
    CHECK(punycode_report.unicode_domain == unicode_report.unicode_domain);
    CHECK(punycode_report.ascii_domain == unicode_report.ascii_domain);
    CHECK(punycode_report.input_contains_punycode);
    CHECK(punycode_report.labels[0].was_punycode_in_input);
    CHECK(has_finding(punycode_report, DomainHomographFindingKind::punycode_input_label));
    CHECK_FALSE(has_finding(punycode_report, DomainHomographFindingKind::internationalized_label));
}

TEST_CASE("Domain Homograph Inspector finds mixed scripts and an ASCII skeleton candidate") {
    // The second character is CYRILLIC SMALL LETTER A, while the remaining letters are Latin.
    const auto result = inspect_domain_homograph("pаypal.example");
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));
    const auto& report = std::get<DomainHomographReport>(result);

    REQUIRE(report.labels.size() == 2U);
    CHECK(report.labels[0].scripts == std::vector<std::string>{"Cyrl", "Latn"});
    CHECK(report.labels[0].has_mixed_scripts);
    CHECK(has_finding(report, DomainHomographFindingKind::mixed_scripts));
    CHECK(has_finding(report, DomainHomographFindingKind::confusable_character));
    CHECK(report.visual_skeleton == "paypal.exarnple"); // UTS #39 folds m to rn
    CHECK(report.visual_skeleton_is_ascii_domain_candidate);
    const auto* candidate = find_finding(report, DomainHomographFindingKind::ascii_skeleton_candidate);
    REQUIRE(candidate != nullptr);
    CHECK(candidate->confidence == DomainHomographConfidence::high);
    CHECK(candidate->detail == "paypal.exarnple");
    CHECK(candidate->explanation.find("not evidence") != std::string::npos);
}

TEST_CASE("Domain Homograph Inspector compares UTS 39 skeletons with a caller supplied reference") {
    DomainHomographOptions options;
    options.comparison_domain = "paypal.example";
    const auto result = inspect_domain_homograph("раypal.example", options);
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));

    const auto& report = std::get<DomainHomographReport>(result);
    REQUIRE(report.comparison.has_value());
    CHECK(report.comparison->reference_unicode_domain == "paypal.example");
    CHECK(report.comparison->reference_ascii_domain == "paypal.example");
    CHECK_FALSE(report.comparison->domains_identical);
    CHECK(report.comparison->skeletons_match);
    const auto* match = find_finding(report, DomainHomographFindingKind::matching_reference_skeleton);
    REQUIRE(match != nullptr);
    CHECK(match->confidence == DomainHomographConfidence::high);
    CHECK(match->explanation.find("does not show") != std::string::npos);

    const auto identical_result = inspect_domain_homograph("PAYPAL.example", options);
    REQUIRE(std::holds_alternative<DomainHomographReport>(identical_result));
    const auto& identical = std::get<DomainHomographReport>(identical_result);
    REQUIRE(identical.comparison.has_value());
    CHECK(identical.comparison->domains_identical);
    CHECK(identical.comparison->skeletons_match);
    CHECK_FALSE(has_finding(identical, DomainHomographFindingKind::matching_reference_skeleton));
}

TEST_CASE("Domain Homograph Inspector does not call common Japanese script combinations mixed") {
    const auto result = inspect_domain_homograph("東京かな.example");
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));

    const auto& report = std::get<DomainHomographReport>(result);
    REQUIRE(report.labels.size() == 2U);
    CHECK(report.labels[0].scripts == std::vector<std::string>{"Hani", "Hira"});
    CHECK_FALSE(report.labels[0].has_mixed_scripts);
    CHECK_FALSE(has_finding(report, DomainHomographFindingKind::mixed_scripts));
    CHECK(report.contains_internationalized_labels);
}

TEST_CASE("Domain Homograph Inspector recognizes IDNA dot mappings and terminal root dots") {
    const auto result = inspect_domain_homograph("example。com.");
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));
    const auto& report = std::get<DomainHomographReport>(result);
    CHECK(report.unicode_domain == "example.com.");
    CHECK(report.ascii_domain == "example.com.");
    REQUIRE(report.labels.size() == 2U);
    CHECK(report.labels[1].unicode_label == "com");
}

TEST_CASE("Domain Homograph Inspector rejects malformed inputs and IDNA violations") {
    const auto url = inspect_domain_homograph("https://example.com/path");
    REQUIRE(std::holds_alternative<OperationError>(url));
    CHECK(std::get<OperationError>(url).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<OperationError>(url).message.find("bare domain") != std::string::npos);

    for (const auto invalid_domain : {"", "example..com", "-example.com", "example-.com",
                                      "xn--a-.com", "a_b.example", "example.com:443"}) {
        const auto result = inspect_domain_homograph(invalid_domain);
        INFO("domain: " << invalid_domain);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(std::get<OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    }

    const std::string invalid_utf8{"bad\xFFname.example", 16U};
    const auto invalid_utf8_result = inspect_domain_homograph(invalid_utf8);
    REQUIRE(std::holds_alternative<OperationError>(invalid_utf8_result));
    CHECK(std::get<OperationError>(invalid_utf8_result).message.find("invalid UTF-8") != std::string::npos);

    const auto too_large = inspect_domain_homograph(
        std::string(nudglet::diagnostics::kDomainHomographMaximumDomainBytes + 1U, 'a'));
    REQUIRE(std::holds_alternative<OperationError>(too_large));
    CHECK(std::get<OperationError>(too_large).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Domain Homograph Inspector rejects comparison domains that fail IDNA validation") {
    DomainHomographOptions options;
    options.comparison_domain = "not a domain";
    const auto result = inspect_domain_homograph("example.com", options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<OperationError>(result).message.find("comparison domain") != std::string::npos);
}

TEST_CASE("Domain Homograph Inspector reports heuristic confidence without declaring maliciousness") {
    const auto result = inspect_domain_homograph("pаypal.example");
    REQUIRE(std::holds_alternative<DomainHomographReport>(result));
    const auto& report = std::get<DomainHomographReport>(result);
    for (const auto& finding : report.findings) {
        CHECK(finding.confidence != DomainHomographConfidence::low);
        CHECK(finding.explanation.find("is malicious") == std::string::npos);
        CHECK(finding.explanation.find("malicious domain") == std::string::npos);
    }
    const auto* mixed = find_finding(report, DomainHomographFindingKind::mixed_scripts);
    REQUIRE(mixed != nullptr);
    CHECK(mixed->confidence == DomainHomographConfidence::medium);
    CHECK(mixed->label_index == 0U);
    CHECK(mixed->unicode_domain_byte_offset.has_value());
    CHECK(nudglet::diagnostics::to_string(mixed->kind) == "mixed_scripts");
    CHECK(nudglet::diagnostics::to_string(mixed->confidence) == "medium");
}

