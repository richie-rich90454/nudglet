// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/table_rescue.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::TableRescueCandidateEvidence;
using nudglet::diagnostics::TableRescueCellEvidence;
using nudglet::diagnostics::TableRescueCellKind;
using nudglet::diagnostics::TableRescueExportFormat;
using nudglet::diagnostics::TableRescueMergeEvidenceKind;
using nudglet::diagnostics::TableRescueNumericConvention;
using nudglet::diagnostics::TableRescueOptions;
using nudglet::diagnostics::TableRescueReport;
using nudglet::diagnostics::TableRescueIssueKind;
using nudglet::diagnostics::TableRescueSourceKind;
using nudglet::diagnostics::TableRescueSourceView;
using nudglet::diagnostics::edit_table_rescue_cell;
using nudglet::diagnostics::export_table_rescue_candidate;
using nudglet::diagnostics::rank_table_rescue_candidates;
using nudglet::diagnostics::rescue_table_source;
using nudglet::diagnostics::set_table_rescue_header_row;
using nudglet::diagnostics::set_table_rescue_numeric_convention;

TableRescueReport report_of(const OperationResult<TableRescueReport>& result) {
    REQUIRE(std::holds_alternative<TableRescueReport>(result));
    return std::get<TableRescueReport>(result);
}

OperationError error_of(const OperationResult<TableRescueReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string string_of(const OperationResult<std::string>& result) {
    REQUIRE(std::holds_alternative<std::string>(result));
    return std::get<std::string>(result);
}

TableRescueCandidateEvidence candidate(
    std::string reference,
    std::initializer_list<std::initializer_list<std::string_view>> rows,
    TableRescueNumericConvention convention = TableRescueNumericConvention::automatic,
    double confidence = 0.8) {
    TableRescueCandidateEvidence value;
    value.source_reference = std::move(reference);
    value.numeric_convention = convention;
    value.extraction_confidence = confidence;
    for (const auto& source_row : rows) {
        std::vector<TableRescueCellEvidence> row;
        row.reserve(source_row.size());
        for (const auto text : source_row) row.push_back(TableRescueCellEvidence{std::string(text), {}, 0.9});
        value.rows.push_back(std::move(row));
    }
    return value;
}

TEST_CASE("Table Rescue normalizes ragged evidence without claiming merged cells") {
    auto source = candidate("report.pdf#page=4", {
        {"Name", "Value", "Count"},
        {"Alpha", "1,234.50"},
    });
    source.expected_column_count = 3U;
    source.header_row_hint = 1U;
    source.merge_hints.push_back({1U, 1U, 1U, 2U, 0.72, "A caller detected a spanning heading."});

    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    const auto report = report_of(rank_table_rescue_candidates(inputs));
    REQUIRE(report.candidates.size() == 1U);
    const auto& table = report.candidates.front();
    REQUIRE(table.row_count == 2U);
    REQUIRE(table.column_count == 3U);
    REQUIRE(table.cells.size() == 6U);
    CHECK(table.cells[0].header);
    CHECK(table.cells[1].header);
    CHECK(table.cells[2].header);
    CHECK(table.cells[3].source_display_text == "Alpha");
    CHECK(table.cells[4].source_display_text == "1,234.50");
    CHECK(table.cells[5].source_display_text.empty());
    CHECK_FALSE(table.cells[5].source_present);
    CHECK(table.cells[4].value_kind == TableRescueCellKind::ambiguous_numeric);
    CHECK(table.merged_cell_candidates.size() == 2U);
    CHECK(table.merged_cell_candidates[0].evidence_kind == TableRescueMergeEvidenceKind::provider_hint);
    CHECK(table.merged_cell_candidates[1].evidence_kind == TableRescueMergeEvidenceKind::ragged_row_tail);
    CHECK(table.issues.size() >= 2U);
    CHECK(table.confidence_score >= 0.0);
    CHECK(table.confidence_score <= 1.0);
    CHECK_FALSE(report.confidence_formula.empty());
    CHECK(std::any_of(report.unsupported_coverage.begin(), report.unsupported_coverage.end(),
                      [](const auto& note) { return note.find("PDF parsing") != std::string::npos; }));
    CHECK(report.normalized_cells == 6U);
    CHECK(report.source_cells_received == 5U);
}

TEST_CASE("Table Rescue keeps numeric display text exact and applies an explicit locale") {
    auto source = candidate("ledger.pdf#page=2", {
        {"Total", " 1,234.50 "},
        {"Tax", "-2,345.7"},
    });
    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    auto report = report_of(rank_table_rescue_candidates(inputs));
    REQUIRE(report.candidates.front().cells[1].value_kind == TableRescueCellKind::ambiguous_numeric);

    REQUIRE(std::holds_alternative<bool>(set_table_rescue_numeric_convention(
        report, 0U, TableRescueNumericConvention::decimal_point_group_comma)));
    auto& first = report.candidates.front().cells[1];
    CHECK(first.source_display_text == " 1,234.50 ");
    CHECK(first.editable_text == " 1,234.50 ");
    REQUIRE(first.canonical_numeric.has_value());
    CHECK(*first.canonical_numeric == "1234.50");
    CHECK(std::none_of(report.candidates[0].issues.begin(), report.candidates[0].issues.end(),
                       [](const auto& issue) {
                           return issue.kind == nudglet::diagnostics::TableRescueIssueKind::numeric_locale_ambiguous;
                       }));

    REQUIRE(std::holds_alternative<bool>(edit_table_rescue_cell(report, 0U, 2U, 2U, "-2,346.75")));
    const auto& corrected = report.candidates.front().cells[3];
    CHECK(corrected.source_display_text == "-2,345.7");
    CHECK(corrected.editable_text == "-2,346.75");
    CHECK(corrected.edited);
    REQUIRE(corrected.canonical_numeric.has_value());
    CHECK(*corrected.canonical_numeric == "-2346.75");

    const auto csv = string_of(export_table_rescue_candidate(report, 0U, TableRescueExportFormat::csv));
    CHECK(csv.find(" 1,234.50 ") != std::string::npos);
    CHECK(csv.find("-2,346.75") != std::string::npos);
    const auto json = string_of(export_table_rescue_candidate(report, 0U, TableRescueExportFormat::json));
    CHECK(json.find("\"source_display_text\":\"-2,345.7\"") != std::string::npos);
    CHECK(json.find("\"text\":\"-2,346.75\"") != std::string::npos);
    CHECK(json.find("\"canonical_numeric\":\"-2346.75\"") != std::string::npos);
}

TEST_CASE("Table Rescue handles decimal-comma locales and leaves malformed grouping as text") {
    auto source = candidate("europe.csv#page=1", {
        {"Revenue", "1.234,50"},
        {"Bad grouping", "1.23.4,50"},
    }, TableRescueNumericConvention::decimal_comma_group_point);
    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    const auto report = report_of(rank_table_rescue_candidates(inputs));
    const auto& table = report.candidates.front();
    REQUIRE(table.cells[1].canonical_numeric.has_value());
    CHECK(*table.cells[1].canonical_numeric == "1234.50");
    CHECK(table.cells[1].source_display_text == "1.234,50");
    CHECK(table.cells[3].value_kind == TableRescueCellKind::text);
    CHECK_FALSE(table.cells[3].canonical_numeric.has_value());

    const auto space_group_source = candidate("space.csv#page=1", {
        {"Total", "12 345,75"},
        {"Other", "0,25"},
    }, TableRescueNumericConvention::decimal_comma_group_space);
    const std::array<TableRescueCandidateEvidence, 1U> space_group_inputs{space_group_source};
    const auto space_report = report_of(rank_table_rescue_candidates(space_group_inputs));
    REQUIRE(space_report.candidates[0].cells[1].canonical_numeric.has_value());
    CHECK(*space_report.candidates[0].cells[1].canonical_numeric == "12345.75");
}

TEST_CASE("Table Rescue ranks candidates using provider and boundary evidence") {
    auto uncertain = candidate("same.pdf#page=1", {{"A", "B"}, {"1", "2"}},
                               TableRescueNumericConvention::automatic, 0.2);
    auto well_supported = candidate("same.pdf#page=2", {{"A", "B"}, {"1", "2"}},
                                     TableRescueNumericConvention::automatic, 0.95);
    for (double position : {0.0, 1.0, 2.0}) {
        well_supported.row_boundaries.push_back({position, 0.98});
        well_supported.column_boundaries.push_back({position, 0.98});
    }
    const std::array<TableRescueCandidateEvidence, 2U> inputs{uncertain, well_supported};
    const auto report = report_of(rank_table_rescue_candidates(inputs));
    REQUIRE(report.candidate_indexes_by_rank.size() == 2U);
    CHECK(report.candidate_indexes_by_rank[0] == 1U);
    CHECK(report.candidates[1].rank == 1U);
    CHECK(report.candidates[0].rank == 2U);
    CHECK(report.candidates[1].confidence_score > report.candidates[0].confidence_score);
    CHECK(report.candidates[1].provider_confidence_component == 0.95);
    CHECK(report.candidates[1].boundary_confidence_component > 0.9);

    auto malformed = candidate("same.pdf#page=3", {{"A", "B"}, {"1", "2"}});
    malformed.row_boundaries = {{0.0, 0.9}, {1.0, 0.9}, {1.0, 0.9}};
    const std::array<TableRescueCandidateEvidence, 1U> malformed_inputs{malformed};
    const auto malformed_report = report_of(rank_table_rescue_candidates(malformed_inputs));
    CHECK(std::any_of(malformed_report.candidates[0].issues.begin(),
                      malformed_report.candidates[0].issues.end(), [](const auto& issue) {
                          return issue.kind == TableRescueIssueKind::malformed_boundary_order;
                      }));
}

TEST_CASE("Table Rescue allows manual header changes and exports quoted delimiters") {
    const auto source = candidate("table.pdf#page=1", {{"A,B", "C"}, {"x", "y"}});
    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    auto report = report_of(rank_table_rescue_candidates(inputs));
    REQUIRE(std::holds_alternative<bool>(set_table_rescue_header_row(report, 0U, 2U)));
    CHECK(report.candidates[0].header_row_manually_selected);
    CHECK_FALSE(report.candidates[0].cells[0].header);
    CHECK(report.candidates[0].cells[2].header);

    const auto csv = string_of(export_table_rescue_candidate(report, 0U, TableRescueExportFormat::csv));
    CHECK(csv.starts_with("\"A,B\",C\r\n"));
    CHECK(std::holds_alternative<OperationError>(set_table_rescue_header_row(report, 0U, 3U)));
}

TEST_CASE("Table Rescue invokes only an explicit provider and passes bounded source views") {
    const std::array<std::byte, 4U> pdf_bytes{};
    const TableRescueSourceView source{"input.pdf", TableRescueSourceKind::pdf_document,
                                       pdf_bytes, {}, 0U, 0U, 0U};
    std::size_t called = 0U;
    bool saw_expected_source = false;
    bool saw_nonzero_limits = false;
    const auto provider = [&called, &saw_expected_source, &saw_nonzero_limits](
                                    const TableRescueSourceView& view, std::size_t max_candidates,
                                    std::size_t max_cells, std::stop_token) ->
                                    OperationResult<std::vector<TableRescueCandidateEvidence>> {
        ++called;
        saw_expected_source = view.document_bytes.size() == 4U;
        saw_nonzero_limits = max_candidates > 0U && max_cells > 0U;
        auto value = candidate(std::string(view.source_reference), {{"Q", "R"}, {"3", "4"}});
        return std::vector<TableRescueCandidateEvidence>{std::move(value)};
    };
    const auto report = report_of(rescue_table_source(source, provider));
    CHECK(called == 1U);
    CHECK(saw_expected_source);
    CHECK(saw_nonzero_limits);
    CHECK(report.candidates[0].source_kind == TableRescueSourceKind::pdf_document);
    CHECK(std::holds_alternative<OperationError>(rescue_table_source(source, {})));
    CHECK(error_of(rescue_table_source(source, {})).code == OperationErrorCode::unsupported);
    const auto failed_provider = [](const TableRescueSourceView&, std::size_t, std::size_t,
                                    std::stop_token) -> OperationResult<std::vector<TableRescueCandidateEvidence>> {
        return OperationError{OperationErrorCode::io_error, "SECRET document text"};
    };
    const auto failed = error_of(rescue_table_source(source, failed_provider));
    CHECK(failed.code == OperationErrorCode::io_error);
    CHECK(failed.message.find("SECRET") == std::string::npos);

    std::stop_source stop;
    stop.request_stop();
    called = 0U;
    const auto cancelled = rescue_table_source(source, provider, {}, stop.get_token());
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
    CHECK(called == 0U);
}

TEST_CASE("Table Rescue rejects malformed evidence and configured resource overages") {
    auto source = candidate("small.pdf#page=1", {{"long"}, {"x"}});
    TableRescueOptions options;
    options.maximum_text_bytes_per_cell = 3U;
    options.maximum_total_text_bytes = 32U;
    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    CHECK(error_of(rank_table_rescue_candidates(inputs, options)).code == OperationErrorCode::invalid_input);

    source = candidate("small.pdf#page=1", {{"A", "B"}, {"1", "2"}});
    source.row_boundaries.push_back({1.0, 1.1});
    const std::array<TableRescueCandidateEvidence, 1U> bad_confidence{source};
    CHECK(error_of(rank_table_rescue_candidates(bad_confidence)).code == OperationErrorCode::invalid_input);

    options = {};
    options.maximum_cells_per_candidate = 3U;
    const std::array<TableRescueCandidateEvidence, 1U> too_wide{candidate(
        "small.pdf#page=1", {{"A", "B"}, {"1", "2"}})};
    CHECK(error_of(rank_table_rescue_candidates(too_wide, options)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Table Rescue validates raster dimensions and stops ranking on cancellation") {
    std::vector<std::uint8_t> rgb(4U * 3U * 3U, 128U);
    const TableRescueSourceView raster{"scan.png", TableRescueSourceKind::screenshot, {}, rgb,
                                       4U, 3U, 12U};
    const auto provider = [](const TableRescueSourceView& view, std::size_t, std::size_t,
                             std::stop_token) -> OperationResult<std::vector<TableRescueCandidateEvidence>> {
        if (view.rgb24.size() != 36U)
            return OperationError{OperationErrorCode::invalid_input, "bad raster seam"};
        auto value = candidate("scan.png", {{"H"}, {"v"}});
        return std::vector<TableRescueCandidateEvidence>{std::move(value)};
    };
    CHECK(report_of(rescue_table_source(raster, provider)).candidates.size() == 1U);
    auto invalid_raster = raster;
    invalid_raster.raster_row_stride = 11U;
    CHECK(error_of(rescue_table_source(invalid_raster, provider)).code == OperationErrorCode::invalid_input);

    const std::array<TableRescueCandidateEvidence, 1U> inputs{candidate(
        "cancel.pdf#page=1", {{"A", "B"}, {"1", "2"}})};
    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = rank_table_rescue_candidates(inputs, {}, stop.get_token());
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}

TEST_CASE("Table Rescue enforces output size limits") {
    const auto source = candidate("table.pdf#page=1", {{"wide value", "other"}, {"a", "b"}});
    const std::array<TableRescueCandidateEvidence, 1U> inputs{source};
    const auto report = report_of(rank_table_rescue_candidates(inputs));
    TableRescueOptions options;
    options.maximum_export_bytes = 8U;
    const auto result = export_table_rescue_candidate(report, 0U, TableRescueExportFormat::csv, options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::invalid_input);
}

} // namespace
