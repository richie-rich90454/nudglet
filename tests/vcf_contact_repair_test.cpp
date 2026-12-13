// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/vcf_contact_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::VcfContactRepairOptions;
using nudglet::diagnostics::VcfFindingKind;
using nudglet::diagnostics::repair_vcf_contacts;

[[nodiscard]] bool has_finding(const auto& report, VcfFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) return true;
    }
    return false;
}

[[nodiscard]] std::string make_utf16le(std::string_view ascii) {
    std::string bytes;
    bytes.push_back(static_cast<char>(0xff));
    bytes.push_back(static_cast<char>(0xfe));
    for (const unsigned char byte : ascii) {
        bytes.push_back(static_cast<char>(byte));
        bytes.push_back('\0');
    }
    return bytes;
}

TEST_CASE("VCF repair unfolds lines, preserves vCard fields, and previews conservative normalization") {
    const std::string input =
        "BEGIN:VCARD\r\n"
        "VERSION:4.0\r\n"
        "FN:Jane \r\n"
        " Doe\r\n"
        "EMAIL:jane+tag@EXAMPLE.COM\r\n"
        "TEL;TYPE=cell:(+1) 212-555-0100\r\n"
        "END:VCARD\r\n";

    const auto result = repair_vcf_contacts(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    REQUIRE(report.contacts.size() == 1U);
    REQUIRE(report.contacts[0].formatted_name == "Jane Doe");
    REQUIRE(report.preview_available);
    CHECK(report.normalized_preview.find("EMAIL:jane+tag@example.com\r\n") != std::string::npos);
    CHECK(report.normalized_preview.find("TEL;TYPE=cell:+12125550100\r\n") != std::string::npos);
    CHECK(has_finding(report, VcfFindingKind::folded_line));
    CHECK(has_finding(report, VcfFindingKind::email_normalized));
    CHECK(has_finding(report, VcfFindingKind::phone_normalized));
    CHECK(input.find("EXAMPLE.COM") != std::string::npos); // Source bytes remain caller-owned and unchanged.
}

TEST_CASE("VCF repair decodes vCard 2.1 quoted-printable values using declared charsets") {
    const std::string input =
        "BEGIN:VCARD\r\n"
        "VERSION:2.1\r\n"
        "FN;CHARSET=windows-1252;ENCODING=QUOTED-PRINTABLE:Andr=E9\r\n"
        "END:VCARD\r\n";

    const auto result = repair_vcf_contacts(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    REQUIRE(report.contacts.size() == 1U);
    CHECK(report.contacts[0].formatted_name == "Andr\xC3\xA9");
    REQUIRE(report.preview_available);
    CHECK(report.normalized_preview.find("FN:Andr\xC3\xA9\r\n") != std::string::npos);
    CHECK(report.normalized_preview.find("CHARSET=") == std::string::npos);
    CHECK(report.normalized_preview.find("ENCODING=") == std::string::npos);
}

TEST_CASE("VCF repair creates deterministic duplicate groups and reviewable merge candidates") {
    const std::string input =
        "BEGIN:VCARD\nVERSION:3.0\nFN:Primary\nEMAIL:person@EXAMPLE.COM\nTEL:+1 212 555 0100\nEND:VCARD\n"
        "BEGIN:VCARD\nVERSION:4.0\nFN:Other Name\nEMAIL:person@example.com\nNOTE:Imported note\nEND:VCARD\n";

    const auto result = repair_vcf_contacts(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    REQUIRE(report.merge_suggestions.size() == 1U);
    const auto& suggestion = report.merge_suggestions.front();
    CHECK(suggestion.survivor_contact_index == 1U);
    REQUIRE(suggestion.duplicate_contact_indexes.size() == 1U);
    CHECK(suggestion.duplicate_contact_indexes.front() == 2U);
    CHECK(std::find(suggestion.fields_to_copy.begin(), suggestion.fields_to_copy.end(), "NOTE") !=
          suggestion.fields_to_copy.end());
    CHECK(std::find(suggestion.conflicting_fields.begin(), suggestion.conflicting_fields.end(), "FN") !=
          suggestion.conflicting_fields.end());
    CHECK(suggestion.merged_preview.find("NOTE:Imported note") != std::string::npos);
    CHECK(suggestion.merged_preview.find("FN:") == std::string::npos);
    CHECK(has_finding(report, VcfFindingKind::duplicate_contact));
    CHECK(has_finding(report, VcfFindingKind::conflicting_merge_fields));
}

TEST_CASE("VCF repair converts UTF-16 BOM input to a UTF-8 review preview") {
    const std::string input = make_utf16le("BEGIN:VCARD\r\nVERSION:4.0\r\nFN:Lin\r\nEND:VCARD\r\n");
    const auto result = repair_vcf_contacts(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    CHECK(report.detected_encoding == "UTF-16LE BOM");
    CHECK(report.input_was_converted);
    REQUIRE(report.preview_available);
    CHECK(report.normalized_preview.find("FN:Lin\r\n") != std::string::npos);
    CHECK(has_finding(report, VcfFindingKind::encoding_detected));
}

TEST_CASE("VCF repair reports invalid property UTF-8 without copying it into a preview") {
    std::string input = "BEGIN:VCARD\nVERSION:4.0\nFN:";
    input.push_back(static_cast<char>(0xff));
    input += "\nEND:VCARD\n";
    const auto result = repair_vcf_contacts(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    REQUIRE(report.contacts.size() == 1U);
    CHECK(!report.preview_available);
    CHECK(report.normalized_preview.empty());
    CHECK(has_finding(report, VcfFindingKind::invalid_utf8));
    for (const auto& finding : report.findings) CHECK(finding.explanation.find(static_cast<char>(0xff)) == std::string::npos);
}

TEST_CASE("VCF repair enforces cancellation and configured line bounds") {
    std::stop_source stopped;
    stopped.request_stop();
    const auto cancelled = repair_vcf_contacts("", {}, stopped.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);

    VcfContactRepairOptions options;
    options.maximum_lines = 1U;
    const auto bounded = repair_vcf_contacts("BEGIN:VCARD\nEND:VCARD\n", options);
    REQUIRE(std::holds_alternative<OperationError>(bounded));
    CHECK(std::get<OperationError>(bounded).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("VCF repair leaves incomplete records without an apparently complete preview") {
    const auto result = repair_vcf_contacts("BEGIN:VCARD\nVERSION:4.0\nFN:Missing terminator\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VcfContactRepairReport>(result);
    CHECK(!report.preview_available);
    CHECK(has_finding(report, VcfFindingKind::unmatched_card_boundary));
}

TEST_CASE("VCF repair marks contact and duplicate-comparison caps as incomplete") {
    const std::string cards =
        "BEGIN:VCARD\nVERSION:4.0\nFN:One\nEMAIL:same@example.com\nEND:VCARD\n"
        "BEGIN:VCARD\nVERSION:4.0\nFN:Two\nEMAIL:same@example.com\nEND:VCARD\n"
        "BEGIN:VCARD\nVERSION:4.0\nFN:Three\nEMAIL:same@example.com\nEND:VCARD\n";

    VcfContactRepairOptions contact_options;
    contact_options.maximum_contacts = 1U;
    const auto contact_limited = repair_vcf_contacts(cards, contact_options);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(contact_limited));
    const auto& contact_report = std::get<nudglet::diagnostics::VcfContactRepairReport>(contact_limited);
    CHECK(contact_report.contacts.size() == 1U);
    CHECK(contact_report.contacts_omitted == 2U);
    CHECK(!contact_report.preview_available);

    VcfContactRepairOptions comparison_options;
    comparison_options.maximum_duplicate_comparisons = 1U;
    const auto comparison_limited = repair_vcf_contacts(cards, comparison_options);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VcfContactRepairReport>(comparison_limited));
    const auto& comparison_report = std::get<nudglet::diagnostics::VcfContactRepairReport>(comparison_limited);
    CHECK(comparison_report.duplicate_comparisons == 1U);
    CHECK(comparison_report.duplicate_scan_truncated);
}

} // namespace
