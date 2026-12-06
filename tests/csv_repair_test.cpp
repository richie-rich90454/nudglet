// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/csv_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::CsvFindingKind;
using nudglet::diagnostics::CsvRepairOptions;
using nudglet::diagnostics::CsvRepairReport;
using nudglet::diagnostics::repair_csv;

[[nodiscard]] bool has_finding(const CsvRepairReport& report, CsvFindingKind kind,
                               std::size_t row_number = 0U) {
    return std::any_of(report.findings.begin(), report.findings.end(), [&](const auto& finding) {
        return finding.kind == kind && (row_number == 0U || finding.row_number == row_number);
    });
}

TEST_CASE("CSV repair produces row-level previews without applying ambiguous edits") {
    std::string input = "name,value\r\nalpha,1\r\nbeta\r\n";
    const auto original = input;
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK(input == original);
    CHECK(report.preview_text == original);
    CHECK(report.delimiter == ',');
    REQUIRE(report.rows.size() == 3U);
    CHECK(report.rows[0].original_text == "name,value\r\n");
    CHECK(report.rows[2].physical_line_start == 3U);
    CHECK(report.rows[2].field_count == 1U);
    CHECK(report.rows[2].original_text == "beta\r\n");
    REQUIRE(report.rows[2].suggested_text.has_value());
    CHECK(*report.rows[2].suggested_text == "beta,\r\n");
    CHECK(report.rows[2].suggestion_reason.find("missing data is unknown") != std::string::npos);
    CHECK(has_finding(report, CsvFindingKind::incorrect_field_count, 3U));
    CHECK(report.candidate_count == 1U);
}

TEST_CASE("CSV repair preserves valid quoted embedded newlines as one logical row") {
    const std::string input = "id,note\n1,\"first line\nsecond line\"\n2,plain\n";
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    REQUIRE(report.rows.size() == 3U);
    CHECK(report.rows[1].field_count == 2U);
    CHECK(report.rows[1].physical_line_start == 2U);
    CHECK(report.rows[1].physical_line_end == 3U);
    CHECK(report.rows[1].contains_embedded_newline);
    CHECK(report.rows[1].original_text == "1,\"first line\nsecond line\"\n");
    CHECK(has_finding(report, CsvFindingKind::embedded_newline, 2U));
    CHECK_FALSE(has_finding(report, CsvFindingKind::incorrect_field_count, 2U));
}

TEST_CASE("CSV repair identifies broken quoting and leaves the source row unchanged") {
    const std::string input = "id,note\n1,\"unfinished\n2,still inside\n";
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    REQUIRE(report.rows.size() == 2U);
    CHECK(report.rows[1].physical_line_start == 2U);
    CHECK(report.rows[1].physical_line_end == 4U);
    CHECK_FALSE(report.rows[1].structurally_valid);
    CHECK_FALSE(report.rows[1].suggested_text.has_value());
    CHECK(report.rows[1].original_text == "1,\"unfinished\n2,still inside\n");
    CHECK(has_finding(report, CsvFindingKind::broken_quoting, 2U));
}

TEST_CASE("CSV repair detects a likely inconsistent row delimiter") {
    const std::string input = "id;name\n1;alpha\n2,beta\n";
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK(report.delimiter == ';');
    CHECK(report.delimiter_was_detected);
    REQUIRE(report.rows.size() == 3U);
    CHECK(report.rows[2].field_count == 1U);
    CHECK(has_finding(report, CsvFindingKind::inconsistent_delimiter, 3U));
    CHECK(has_finding(report, CsvFindingKind::incorrect_field_count, 3U));
    CHECK_FALSE(report.rows[2].suggested_text.has_value());
}

TEST_CASE("CSV repair diagnoses empty and duplicate header names, including escaped quotes") {
    const std::string input = "id,\"b\"\"c\",\"b\"\"c\",\r\n1,x,x,y\n";
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK(has_finding(report, CsvFindingKind::malformed_header, 1U));
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == CsvFindingKind::malformed_header;
          }) == 2);
    CHECK(report.rows[0].original_text == "id,\"b\"\"c\",\"b\"\"c\",\r\n");
}

TEST_CASE("CSV repair reports ambiguous delimiter detection and supports explicit delimiters") {
    const std::string input = "a,b;c\n1,2;3\n";
    const auto detected = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(detected));
    const auto& ambiguous = std::get<CsvRepairReport>(detected);
    CHECK(ambiguous.delimiter_detection_ambiguous);
    CHECK(has_finding(ambiguous, CsvFindingKind::delimiter_detection_ambiguous));

    CsvRepairOptions options;
    options.delimiter = ';';
    const auto explicit_result = repair_csv(input, options);
    REQUIRE(std::holds_alternative<CsvRepairReport>(explicit_result));
    CHECK(std::get<CsvRepairReport>(explicit_result).delimiter == ';');
    CHECK_FALSE(std::get<CsvRepairReport>(explicit_result).delimiter_was_detected);

    CsvRepairOptions tab_options;
    tab_options.delimiter = '\t';
    const auto tab_result = repair_csv("a\tb\n1\t2\n", tab_options);
    REQUIRE(std::holds_alternative<CsvRepairReport>(tab_result));
    CHECK(std::get<CsvRepairReport>(tab_result).rows.front().field_count == 2U);
}

TEST_CASE("CSV repair removes a UTF-8 BOM only from the preview and reports unsupported wide encodings") {
    std::string input = "\xEF\xBB\xBF";
    input += "id,value\n1,2\n";
    const auto original = input;
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK(input == original);
    CHECK(report.preview_text == "id,value\n1,2\n");
    CHECK(report.rows.front().original_text == original.substr(0U, original.find('\n') + 1U));
    CHECK(has_finding(report, CsvFindingKind::utf8_bom, 1U));

    const std::string utf16{"\xFF\xFEi\0d\0,\0v\0", 10U};
    const auto unsupported = repair_csv(utf16);
    REQUIRE(std::holds_alternative<CsvRepairReport>(unsupported));
    const auto& unsupported_report = std::get<CsvRepairReport>(unsupported);
    CHECK(unsupported_report.parsing_skipped);
    CHECK(unsupported_report.preview_text == utf16);
    CHECK(unsupported_report.rows.empty());
    CHECK(has_finding(unsupported_report, CsvFindingKind::unsupported_encoding_bom));

    const std::string no_bom_wide{"i\0d\0,\0v\0\n\0", 10U};
    const auto suspicious = repair_csv(no_bom_wide);
    REQUIRE(std::holds_alternative<CsvRepairReport>(suspicious));
    CHECK(std::get<CsvRepairReport>(suspicious).parsing_skipped);
    CHECK(has_finding(std::get<CsvRepairReport>(suspicious), CsvFindingKind::suspicious_nul_byte));
}

TEST_CASE("CSV repair reports invalid UTF-8 at byte and row locations without converting it") {
    std::string input = "id,value\n";
    input.push_back(static_cast<char>(0xC3));
    input += "x,1\n";
    const auto original = input;
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK_FALSE(report.valid_utf8);
    CHECK(input == original);
    CHECK(report.preview_text == original);
    const auto invalid =
        std::find_if(report.findings.begin(), report.findings.end(),
                     [](const auto& finding) { return finding.kind == CsvFindingKind::invalid_utf8; });
    REQUIRE(invalid != report.findings.end());
    CHECK(invalid->byte_offset == 9U);
    CHECK(invalid->byte_length == 1U);
    CHECK(invalid->row_number == 2U);
    CHECK(invalid->physical_line_start == 2U);

    std::string invalid_short_row = "a,b\n";
    invalid_short_row.push_back(static_cast<char>(0xFF));
    invalid_short_row += "\n";
    const auto invalid_suggestion = repair_csv(invalid_short_row);
    REQUIRE(std::holds_alternative<CsvRepairReport>(invalid_suggestion));
    CHECK_FALSE(std::get<CsvRepairReport>(invalid_suggestion).rows[1].suggested_text.has_value());
}

TEST_CASE("CSV repair findings are deterministic") {
    const std::string input = "id,id,\n1\n2,3,4\n";
    const auto first = repair_csv(input);
    const auto second = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(first));
    REQUIRE(std::holds_alternative<CsvRepairReport>(second));
    const auto& left = std::get<CsvRepairReport>(first);
    const auto& right = std::get<CsvRepairReport>(second);
    REQUIRE(left.findings.size() == right.findings.size());
    REQUIRE(left.rows.size() == right.rows.size());
    for (std::size_t index = 0U; index < left.findings.size(); ++index) {
        CHECK(left.findings[index].kind == right.findings[index].kind);
        CHECK(left.findings[index].byte_offset == right.findings[index].byte_offset);
        CHECK(left.findings[index].byte_length == right.findings[index].byte_length);
        CHECK(left.findings[index].row_number == right.findings[index].row_number);
        CHECK(left.findings[index].explanation == right.findings[index].explanation);
    }
    for (std::size_t index = 0U; index < left.rows.size(); ++index) {
        CHECK(left.rows[index].original_text == right.rows[index].original_text);
        CHECK(left.rows[index].suggested_text == right.rows[index].suggested_text);
    }
}

TEST_CASE("CSV repair enforces input, field, delimiter, and cancellation bounds") {
    const std::string oversized(nudglet::diagnostics::kCsvRepairMaximumInputBytes + 1U, 'x');
    CHECK(std::holds_alternative<OperationError>(repair_csv(oversized)));

    const std::string too_many_fields(nudglet::diagnostics::kCsvRepairMaximumFieldsPerRow, ',');
    CHECK(std::holds_alternative<OperationError>(repair_csv(too_many_fields)));

    const std::string too_many_rows(nudglet::diagnostics::kCsvRepairMaximumRows + 1U, '\n');
    CHECK(std::holds_alternative<OperationError>(repair_csv(too_many_rows)));

    CsvRepairOptions invalid_delimiter;
    invalid_delimiter.delimiter = '"';
    CHECK(std::holds_alternative<OperationError>(repair_csv("a,b\n", invalid_delimiter)));

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = repair_csv("a,b\n1,2\n", {}, stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("CSV repair bounds stored quoting findings") {
    std::string input = "name,value\nvalue";
    input.append(nudglet::diagnostics::kCsvRepairMaximumFindings + 10U, '"');
    input += "\n";
    const auto result = repair_csv(input);

    REQUIRE(std::holds_alternative<CsvRepairReport>(result));
    const auto& report = std::get<CsvRepairReport>(result);
    CHECK(report.findings.size() <= nudglet::diagnostics::kCsvRepairMaximumFindings);
    CHECK(report.findings_truncated);
}

} // namespace
