// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTableRescueHardMaximumCandidates = 1'000U;
inline constexpr std::size_t kTableRescueHardMaximumRowsOrColumns = 2'000U;
inline constexpr std::size_t kTableRescueHardMaximumCellsPerCandidate = 100'000U;
inline constexpr std::size_t kTableRescueHardMaximumTotalCells = 500'000U;
inline constexpr std::size_t kTableRescueHardMaximumTextBytesPerCell = 1U << 20U;
inline constexpr std::size_t kTableRescueHardMaximumTotalTextBytes = 64U << 20U;
inline constexpr std::size_t kTableRescueHardMaximumSourceReferenceBytes = 4U << 10U;
inline constexpr std::size_t kTableRescueHardMaximumBoundaries = 2'001U;
inline constexpr std::size_t kTableRescueHardMaximumMergeCandidates = 10'000U;
inline constexpr std::size_t kTableRescueHardMaximumIssues = 10'000U;
inline constexpr std::size_t kTableRescueHardMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kTableRescueHardMaximumRasterPixels = 16'000'000U;
inline constexpr std::uint32_t kTableRescueHardMaximumRasterDimension = 16'384U;
inline constexpr std::size_t kTableRescueHardMaximumRasterBytes = 64U << 20U;
inline constexpr std::size_t kTableRescueHardMaximumExportBytes = 64U << 20U;

enum class TableRescueSourceKind { pdf_document, scanned_document_raster, screenshot, image_report };
enum class TableRescueNumericConvention {
    automatic,
    decimal_point_group_comma,
    decimal_comma_group_point,
    decimal_point_group_space,
    decimal_comma_group_space,
    decimal_point_no_grouping,
    decimal_comma_no_grouping
};
enum class TableRescueCellKind {
    empty,
    text,
    integer,
    decimal,
    percentage,
    identifier,
    ambiguous_numeric
};
enum class TableRescueIssueKind {
    missing_provider_confidence,
    missing_boundary_evidence,
    ragged_row_padded,
    column_hint_mismatch,
    numeric_locale_ambiguous,
    malformed_boundary_order,
    low_cell_confidence,
    missing_cell_geometry,
    header_row_uncertain,
    merge_or_missing_cell_ambiguous,
    invalid_merge_hint,
    insufficient_table_shape
};
enum class TableRescueIssueSeverity { information, warning };
enum class TableRescueMergeEvidenceKind { provider_hint, ragged_row_tail };
enum class TableRescueExportFormat { csv, tsv, json };

struct TableRescueRect {
    // Coordinates are in the source coordinate system (normally PDF points or raster pixels).
    double x{};
    double y{};
    double width{};
    double height{};
};

struct TableRescueBoundaryEvidence {
    std::optional<double> position;
    double confidence{};
};

struct TableRescueCellEvidence {
    // Source text exactly as returned by the caller's PDF extractor or OCR provider.
    std::string display_text;
    std::optional<TableRescueRect> source_bounds;
    std::optional<double> extraction_confidence;
};

struct TableRescueMergeHint {
    // One-based inclusive cell range from a caller-provided table/OCR boundary detector.
    std::size_t first_row{};
    std::size_t last_row{};
    std::size_t first_column{};
    std::size_t last_column{};
    double confidence{};
    std::string evidence;
};

struct TableRescueCandidateEvidence {
    std::string source_reference;
    std::size_t page_number{}; // Zero means unknown; otherwise one-based.
    TableRescueSourceKind source_kind{TableRescueSourceKind::pdf_document};
    std::vector<std::vector<TableRescueCellEvidence>> rows;
    std::size_t expected_column_count{};
    std::vector<TableRescueBoundaryEvidence> row_boundaries;
    std::vector<TableRescueBoundaryEvidence> column_boundaries;
    std::optional<std::size_t> header_row_hint; // One-based.
    std::optional<double> extraction_confidence;
    TableRescueNumericConvention numeric_convention{TableRescueNumericConvention::automatic};
    std::vector<TableRescueMergeHint> merge_hints;
};

struct TableRescueCell {
    std::size_t row{}; // One-based.
    std::size_t column{}; // One-based.
    std::string source_display_text; // Immutable exact copy from evidence; empty for padded cells.
    std::string editable_text;
    std::optional<TableRescueRect> source_bounds;
    std::optional<double> extraction_confidence;
    std::optional<std::string> canonical_numeric;
    TableRescueCellKind value_kind{TableRescueCellKind::empty};
    bool source_present{};
    bool header{};
    bool merged_cell_candidate{};
    bool edited{};
    std::string interpretation_explanation;
};

struct TableRescueMergeCandidate {
    std::size_t first_row{};
    std::size_t last_row{};
    std::size_t first_column{};
    std::size_t last_column{};
    double confidence{};
    TableRescueMergeEvidenceKind evidence_kind{TableRescueMergeEvidenceKind::provider_hint};
    // A merge hint is always review-only. A ragged tail can also mean failed extraction.
    std::string explanation;
};

struct TableRescueIssue {
    TableRescueIssueKind kind{TableRescueIssueKind::insufficient_table_shape};
    TableRescueIssueSeverity severity{TableRescueIssueSeverity::information};
    std::optional<std::size_t> row;
    std::optional<std::size_t> column;
    std::string explanation;
};

struct TableRescueCandidate {
    std::string source_reference;
    std::size_t page_number{};
    TableRescueSourceKind source_kind{TableRescueSourceKind::pdf_document};
    TableRescueNumericConvention numeric_convention{TableRescueNumericConvention::automatic};
    std::size_t rank{};
    std::size_t row_count{};
    std::size_t column_count{};
    std::vector<TableRescueCell> cells; // Rectangular, row-major matrix.
    std::vector<TableRescueMergeCandidate> merged_cell_candidates;
    std::optional<std::size_t> header_row_candidate;
    bool header_row_manually_selected{};
    double confidence_score{}; // A structural ranking heuristic, not a probability.
    double provider_confidence_component{};
    double boundary_confidence_component{};
    double structural_completeness_component{};
    double boundary_coverage_component{};
    double table_shape_component{};
    std::vector<TableRescueIssue> issues;
};

struct TableRescueReport {
    std::uint32_t schema_version{1U};
    std::vector<TableRescueCandidate> candidates; // Kept in provider order; rank is one-based.
    std::vector<std::size_t> candidate_indexes_by_rank;
    std::string confidence_formula{
        "0.40*provider_confidence + 0.25*((boundary_confidence+boundary_coverage)/2) + "
        "0.25*structural_completeness + 0.10*table_shape"};
    std::vector<std::string> unsupported_coverage;
    std::size_t source_cells_received{};
    std::size_t normalized_cells{};
    std::size_t text_bytes_received{}; // Cell display text plus caller-supplied merge evidence.
    std::size_t issues_emitted{};
    std::size_t merge_candidates_emitted{};
    std::size_t issue_limit{};
    bool issues_truncated{};
    bool merge_candidates_truncated{};
};

struct TableRescueOptions {
    std::size_t maximum_candidates{100U};
    std::size_t maximum_rows_or_columns{1'000U};
    std::size_t maximum_cells_per_candidate{20'000U};
    std::size_t maximum_total_cells{100'000U};
    std::size_t maximum_text_bytes_per_cell{64U << 10U};
    std::size_t maximum_total_text_bytes{16U << 20U};
    std::size_t maximum_source_reference_bytes{1U << 10U};
    std::size_t maximum_boundaries{1'001U};
    std::size_t maximum_merge_candidates{2'000U};
    std::size_t maximum_issues{2'000U};
    std::size_t maximum_export_bytes{16U << 20U};
    std::size_t maximum_source_bytes{128U << 20U};
    std::size_t maximum_raster_pixels{8'000'000U};
};

struct TableRescueSourceView {
    std::string_view source_reference;
    TableRescueSourceKind source_kind{TableRescueSourceKind::pdf_document};
    // PDF bytes are borrowed and passed only to the configured evidence provider.
    std::span<const std::byte> document_bytes;
    // Optional decoded RGB24 raster for screenshot/scan providers. The core does not decode it.
    std::span<const std::uint8_t> rgb24;
    std::uint32_t raster_width{};
    std::uint32_t raster_height{};
    std::size_t raster_row_stride{};
};

// Providers must be explicitly configured by the caller. A PDF provider may use a local PDF text
// or table extractor; raster providers may use local OCR and boundary detection. This core has no
// built-in PDF parser, renderer, or OCR engine and validates every returned candidate before use.
using TableRescueEvidenceProvider = std::function<OperationResult<std::vector<TableRescueCandidateEvidence>>(
    const TableRescueSourceView& source, std::size_t maximum_candidates, std::size_t maximum_total_cells,
    std::stop_token cancellation)>;

[[nodiscard]] OperationResult<TableRescueReport>
rank_table_rescue_candidates(std::span<const TableRescueCandidateEvidence> evidence,
                             const TableRescueOptions& options = {},
                             std::stop_token cancellation = {});

[[nodiscard]] OperationResult<TableRescueReport>
rescue_table_source(const TableRescueSourceView& source, const TableRescueEvidenceProvider& provider,
                    const TableRescueOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] OperationResult<bool>
edit_table_rescue_cell(TableRescueReport& report, std::size_t candidate_index,
                       std::size_t row, std::size_t column, std::string corrected_text);

[[nodiscard]] OperationResult<bool>
set_table_rescue_numeric_convention(TableRescueReport& report, std::size_t candidate_index,
                                    TableRescueNumericConvention convention);

[[nodiscard]] OperationResult<bool>
set_table_rescue_header_row(TableRescueReport& report, std::size_t candidate_index,
                            std::optional<std::size_t> row);

[[nodiscard]] OperationResult<std::string>
export_table_rescue_candidate(const TableRescueReport& report, std::size_t candidate_index,
                              TableRescueExportFormat format,
                              const TableRescueOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(TableRescueSourceKind kind) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueNumericConvention convention) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueCellKind kind) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueIssueKind kind) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueIssueSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueMergeEvidenceKind kind) noexcept;
[[nodiscard]] std::string_view to_string(TableRescueExportFormat format) noexcept;

} // namespace nudglet::diagnostics
