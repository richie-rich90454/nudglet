// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/jsonl_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::JsonlFindingKind;
using nudglet::diagnostics::JsonlRecordState;
using nudglet::diagnostics::JsonlRepairReport;
using nudglet::diagnostics::repair_jsonl;

[[nodiscard]] bool has_finding(const JsonlRepairReport& report, JsonlFindingKind kind,
                               std::size_t line_number = 0U) {
    return std::any_of(report.findings.begin(), report.findings.end(), [&](const auto& finding) {
        return finding.kind == kind && (line_number == 0U || finding.line_number == line_number);
    });
}

TEST_CASE("JSONL repair independently validates records and preserves source line endings") {
    const std::string input = "{\"id\":1}\r\n{\"id\":2}\n{\"id\":3}";
    const auto original = input;
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK(input == original);
    CHECK(report.source_preview == original);
    CHECK(report.input_bytes == input.size());
    CHECK(report.valid_record_count == 3U);
    CHECK(report.invalid_record_count == 0U);
    REQUIRE(report.records.size() == 3U);
    CHECK(report.records[0].original_text == "{\"id\":1}\r\n");
    CHECK(report.records[1].original_text == "{\"id\":2}\n");
    CHECK(report.records[2].original_text == "{\"id\":3}");
    CHECK(report.records[0].byte_offset == 0U);
    CHECK(report.records[1].byte_offset == 10U);
    CHECK(report.records[1].top_level_type == "object");
    CHECK(report.records[1].object_keys == std::vector<std::string>{"id"});
}

TEST_CASE("JSONL repair recovers valid records around invalid and truncated lines") {
    const std::string input = "{\"id\":1}\n{bad json}\n{\"id\":\n{\"id\":4}\n";
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    REQUIRE(report.records.size() == 4U);
    CHECK(report.records[0].state == JsonlRecordState::valid);
    CHECK(report.records[1].state == JsonlRecordState::invalid_json);
    CHECK(report.records[2].state == JsonlRecordState::truncated);
    CHECK(report.records[3].state == JsonlRecordState::valid);
    CHECK(report.valid_record_count == 2U);
    CHECK(report.invalid_record_count == 2U);
    CHECK(has_finding(report, JsonlFindingKind::invalid_json, 2U));
    CHECK(has_finding(report, JsonlFindingKind::truncated_record, 3U));
    CHECK_FALSE(report.records[1].candidate_text.has_value());
    CHECK_FALSE(report.records[2].candidate_text.has_value());
    CHECK(report.records[3].original_text == "{\"id\":4}\n");
}

TEST_CASE("JSONL repair recognizes incomplete literal and number tokens as truncated records") {
    const auto result = repair_jsonl("tru\n1e+\n{\"id\":1}\n");

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    REQUIRE(report.records.size() == 3U);
    CHECK(report.records[0].state == JsonlRecordState::truncated);
    CHECK(report.records[1].state == JsonlRecordState::truncated);
    CHECK(report.records[2].state == JsonlRecordState::valid);
    CHECK(has_finding(report, JsonlFindingKind::truncated_record, 1U));
    CHECK(has_finding(report, JsonlFindingKind::truncated_record, 2U));
}

TEST_CASE("JSONL repair identifies a recoverable extra delimiter as an unapplied candidate") {
    const std::string input = "{\"id\":1,}\r\n{\"id\":2},\n";
    const auto original = input;
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK(input == original);
    REQUIRE(report.records.size() == 2U);
    CHECK(report.records[0].state == JsonlRecordState::invalid_json);
    REQUIRE(report.records[0].candidate_text.has_value());
    CHECK(*report.records[0].candidate_text == "{\"id\":1}\r\n");
    CHECK(report.records[0].candidate_reason.find("Removing one explicit delimiter") != std::string::npos);
    CHECK(report.records[1].state == JsonlRecordState::invalid_json);
    REQUIRE(report.records[1].candidate_text.has_value());
    CHECK(*report.records[1].candidate_text == "{\"id\":2}\n");
    CHECK(report.candidate_count == 2U);
    CHECK(has_finding(report, JsonlFindingKind::extra_delimiter, 1U));

    const auto ambiguous = repair_jsonl("{\"id\":1}, {\"id\":2}\n");
    REQUIRE(std::holds_alternative<JsonlRepairReport>(ambiguous));
    const auto& ambiguous_report = std::get<JsonlRepairReport>(ambiguous);
    CHECK(has_finding(ambiguous_report, JsonlFindingKind::extra_delimiter, 1U));
    CHECK_FALSE(ambiguous_report.records[0].candidate_text.has_value());
}

TEST_CASE("JSONL repair withholds candidates when distinct delimiter removals are valid") {
    const auto result = repair_jsonl("{\"a\":1, , \"b\":2}\n");

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    REQUIRE(report.records.size() == 1U);
    CHECK(report.records[0].state == JsonlRecordState::invalid_json);
    CHECK(has_finding(report, JsonlFindingKind::extra_delimiter, 1U));
    CHECK_FALSE(report.records[0].candidate_text.has_value());
    CHECK(report.candidate_count == 0U);
    const auto finding = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& item) {
        return item.kind == JsonlFindingKind::extra_delimiter;
    });
    REQUIRE(finding != report.findings.end());
    CHECK(finding->explanation.find("repair is ambiguous") != std::string::npos);
}

TEST_CASE("JSONL repair reports blank lines as possible missing records without synthesizing data") {
    const std::string input = "{\"id\":1}\r\n \t\r\n{\"id\":2}\r\n";
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    REQUIRE(report.records.size() == 3U);
    CHECK(report.records[1].state == JsonlRecordState::empty);
    CHECK(report.records[1].original_text == " \t\r\n");
    CHECK(has_finding(report, JsonlFindingKind::missing_record, 2U));
    CHECK(report.records[2].state == JsonlRecordState::valid);
    CHECK_FALSE(report.records.back().original_text.empty());
}

TEST_CASE("JSONL repair compares top-level types and object field sets without guessing edits") {
    const std::string input = "{\"a\":1,\"b\":2}\n{\"b\":3,\"a\":4}\n{\"a\":5}\n[]\n";
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK_FALSE(has_finding(report, JsonlFindingKind::inconsistent_schema, 2U));
    CHECK(has_finding(report, JsonlFindingKind::inconsistent_schema, 3U));
    CHECK(has_finding(report, JsonlFindingKind::inconsistent_schema, 4U));
    CHECK_FALSE(report.records[2].candidate_text.has_value());
}

TEST_CASE("JSONL repair pinpoints invalid UTF-8 and continues with later lines") {
    std::string input = "{\"id\":1}\n{\"id\":\"";
    input.push_back(static_cast<char>(0xC3));
    input += "x\"}\n{\"id\":3}\n";
    const auto original = input;
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK(input == original);
    CHECK(report.source_preview == original);
    REQUIRE(report.records.size() == 3U);
    CHECK(report.records[0].state == JsonlRecordState::valid);
    CHECK(report.records[1].state == JsonlRecordState::invalid_encoding);
    CHECK(report.records[2].state == JsonlRecordState::valid);
    const auto finding = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& item) {
        return item.kind == JsonlFindingKind::invalid_utf8;
    });
    REQUIRE(finding != report.findings.end());
    CHECK(finding->line_number == 2U);
    CHECK(finding->byte_offset == input.find(static_cast<char>(0xC3)));
    CHECK(finding->byte_length == 1U);
}

TEST_CASE("JSONL repair retains a UTF-8 BOM and skips unsupported wide encodings") {
    std::string input = "\xEF\xBB\xBF{\"id\":1}\n";
    const auto result = repair_jsonl(input);
    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK(report.source_preview == input);
    CHECK(report.records[0].state == JsonlRecordState::valid);
    CHECK(has_finding(report, JsonlFindingKind::utf8_bom, 1U));

    const std::string bom_candidate_input = "\xEF\xBB\xBF{\"id\":1,}\r\n";
    const auto bom_candidate = repair_jsonl(bom_candidate_input);
    REQUIRE(std::holds_alternative<JsonlRepairReport>(bom_candidate));
    const auto& bom_candidate_report = std::get<JsonlRepairReport>(bom_candidate);
    REQUIRE(bom_candidate_report.records[0].candidate_text.has_value());
    CHECK(*bom_candidate_report.records[0].candidate_text == "\xEF\xBB\xBF{\"id\":1}\r\n");

    const std::string utf16{"\xFF\xFE{\0}\0", 6U};
    const auto wide = repair_jsonl(utf16);
    REQUIRE(std::holds_alternative<JsonlRepairReport>(wide));
    const auto& wide_report = std::get<JsonlRepairReport>(wide);
    CHECK(wide_report.parsing_skipped);
    CHECK(wide_report.source_preview == utf16);
    CHECK(wide_report.records.empty());
    CHECK(has_finding(wide_report, JsonlFindingKind::unsupported_encoding));
}

TEST_CASE("JSONL repair findings and candidates are deterministic") {
    const std::string input = "{\"a\":1,}\r\n{bad}\n{\"b\":2}\n";
    const auto first = repair_jsonl(input);
    const auto second = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(first));
    REQUIRE(std::holds_alternative<JsonlRepairReport>(second));
    const auto& left = std::get<JsonlRepairReport>(first);
    const auto& right = std::get<JsonlRepairReport>(second);
    REQUIRE(left.findings.size() == right.findings.size());
    REQUIRE(left.records.size() == right.records.size());
    for (std::size_t index = 0U; index < left.findings.size(); ++index) {
        CHECK(left.findings[index].kind == right.findings[index].kind);
        CHECK(left.findings[index].line_number == right.findings[index].line_number);
        CHECK(left.findings[index].byte_offset == right.findings[index].byte_offset);
        CHECK(left.findings[index].byte_length == right.findings[index].byte_length);
        CHECK(left.findings[index].explanation == right.findings[index].explanation);
    }
    for (std::size_t index = 0U; index < left.records.size(); ++index) {
        CHECK(left.records[index].original_text == right.records[index].original_text);
        CHECK(left.records[index].candidate_text == right.records[index].candidate_text);
    }
}

TEST_CASE("JSONL repair enforces input, record, candidate, and cancellation bounds") {
    const std::string oversized(nudglet::diagnostics::kJsonlRepairMaximumInputBytes + 1U, ' ');
    CHECK(std::holds_alternative<OperationError>(repair_jsonl(oversized)));

    const std::string oversized_line(nudglet::diagnostics::kJsonlRepairMaximumLineBytes + 1U, ' ');
    CHECK(std::holds_alternative<OperationError>(repair_jsonl(oversized_line)));

    const std::string too_many_records(nudglet::diagnostics::kJsonlRepairMaximumRecords + 1U, '\n');
    CHECK(std::holds_alternative<OperationError>(repair_jsonl(too_many_records)));

    std::string many_candidates;
    many_candidates.reserve(nudglet::diagnostics::kJsonlRepairMaximumCandidates * 12U);
    for (std::size_t index = 0U; index < nudglet::diagnostics::kJsonlRepairMaximumCandidates + 1U; ++index) {
        many_candidates += "{\"x\":1,}\n";
    }
    const auto bounded = repair_jsonl(many_candidates);
    REQUIRE(std::holds_alternative<JsonlRepairReport>(bounded));
    const auto& bounded_report = std::get<JsonlRepairReport>(bounded);
    CHECK(bounded_report.candidate_count == nudglet::diagnostics::kJsonlRepairMaximumCandidates);
    CHECK(bounded_report.candidates_truncated);
    CHECK(bounded_report.candidate_preview_bytes <= nudglet::diagnostics::kJsonlRepairMaximumCandidateBytes);

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = repair_jsonl("{\"id\":1}\n", stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}

TEST_CASE("JSONL repair rejects deep JSON before recursive parsing and continues later records") {
    const auto depth = nudglet::diagnostics::kJsonlRepairMaximumJsonDepth + 1U;
    std::string input(depth, '[');
    input += '0';
    input.append(depth, ']');
    input += "\n{\"after\":true}\n";

    const auto result = repair_jsonl(input);
    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    REQUIRE(report.records.size() == 2U);
    CHECK(report.records[0].state == nudglet::diagnostics::JsonlRecordState::resource_limit);
    CHECK(report.records[1].state == nudglet::diagnostics::JsonlRecordState::valid);
    CHECK(report.valid_record_count == 1U);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().kind == nudglet::diagnostics::JsonlFindingKind::nesting_limit);
}

TEST_CASE("JSONL repair bounds accumulated findings") {
    std::string input;
    input.reserve(nudglet::diagnostics::kJsonlRepairMaximumFindings * 5U);
    for (std::size_t index = 0U; index < nudglet::diagnostics::kJsonlRepairMaximumFindings + 1U; ++index) {
        input += "bad\n";
    }
    const auto result = repair_jsonl(input);

    REQUIRE(std::holds_alternative<JsonlRepairReport>(result));
    const auto& report = std::get<JsonlRepairReport>(result);
    CHECK(report.findings.size() == nudglet::diagnostics::kJsonlRepairMaximumFindings);
    CHECK(report.findings_truncated);
    CHECK(report.records.size() == nudglet::diagnostics::kJsonlRepairMaximumFindings + 1U);
}

} // namespace
