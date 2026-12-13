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

inline constexpr std::size_t kScreenTableHardMaximumImageBytes = 64U << 20U;
inline constexpr std::size_t kScreenTableHardMaximumPixels = 16'000'000U;
inline constexpr std::uint32_t kScreenTableHardMaximumDimension = 16'384U;
inline constexpr std::size_t kScreenTableHardMaximumCells = 100'000U;
inline constexpr std::size_t kScreenTableHardMaximumRowsOrColumns = 2'000U;
inline constexpr std::size_t kScreenTableHardMaximumCellTextBytes = 1U << 20U;
inline constexpr std::size_t kScreenTableHardMaximumTotalOcrBytes = 16U << 20U;
inline constexpr std::size_t kScreenTableHardMaximumFindings = 10'000U;
inline constexpr std::size_t kScreenTableHardMaximumExportBytes = 64U << 20U;

struct ScreenTableRect {
    // Pixel coordinates in the complete image, with a half-open extent.
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
};

struct ScreenTableImageView {
    // Caller-owned, already-decoded packed RGB24 pixels. The buffer remains borrowed and must
    // stay alive through extraction and any OCR callback invocation.
    std::span<const std::uint8_t> rgb24;
    std::uint32_t width{};
    std::uint32_t height{};
    // Bytes between rows; zero means tightly packed RGB24.
    std::size_t row_stride{};
};

struct ScreenTableRgb24Crop {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Tightly packed, top-down RGB24 pixels owned by this crop.
    std::vector<std::uint8_t> rgb24;
};

// Copies a crop into a tightly packed RGB24 image under caller-selected limits. This is shared
// by local OCR adapters so they never need to hand a full screenshot to an OCR worker for one cell.
[[nodiscard]] OperationResult<ScreenTableRgb24Crop> copy_screen_table_rgb24_crop(
    const ScreenTableImageView& image, ScreenTableRect region,
    std::uint32_t maximum_dimension = kScreenTableHardMaximumDimension,
    std::size_t maximum_pixels = kScreenTableHardMaximumPixels,
    std::size_t maximum_output_bytes = kScreenTableHardMaximumImageBytes);

struct ScreenTableInput {
    ScreenTableImageView image;
    // The caller explicitly selects a table crop; no screen capture or crop-selection UI occurs
    // in this core. Returned cell rectangles use coordinates in image, not crop-local coordinates.
    ScreenTableRect selected_region;
};

enum class ScreenTableAxisMethod { ruled_lines, whitespace_bands, selected_region_only };
enum class ScreenTableCellValueKind { empty, text, integer, decimal, percentage };
enum class ScreenTableFindingKind {
    no_rule_lines,
    whitespace_boundaries_used,
    ocr_failed,
    ocr_output_limit,
    merged_cell_candidate,
    header_row_candidate
};
enum class ScreenTableFindingSeverity { information, warning };
enum class ScreenTableExportFormat { csv, tsv, json };

struct ScreenTableCell {
    // One-based row and column indexes, in row-major order in ScreenTableReport::cells.
    std::size_t row{};
    std::size_t column{};
    ScreenTableRect pixel_region;
    // Editable UTF-8 OCR/manual text. Numeric parsing never replaces this original display text.
    std::string text;
    std::optional<double> numeric_value;
    ScreenTableCellValueKind value_kind{ScreenTableCellValueKind::empty};
    bool header{};
    bool merged_cell_candidate{};
    bool edited{};
};

struct ScreenTableMergedCellCandidate {
    // One-based inclusive bounds describing a possible merged rectangular cell.
    std::size_t first_row{};
    std::size_t last_row{};
    std::size_t first_column{};
    std::size_t last_column{};
    // The candidate is inferred from a rule that appears in neighboring segments but is absent
    // from this segment. It is a review hint, not a definitive merge assertion.
    std::string evidence;
};

struct ScreenTableFinding {
    ScreenTableFindingKind kind{ScreenTableFindingKind::no_rule_lines};
    ScreenTableFindingSeverity severity{ScreenTableFindingSeverity::information};
    std::optional<std::size_t> row;
    std::optional<std::size_t> column;
    // Fixed diagnostic text; never includes OCR text, pixels, paths, or callback error messages.
    std::string explanation;
};

struct ScreenTableReport {
    std::uint32_t schema_version{1U};
    ScreenTableRect selected_region;
    std::size_t row_count{};
    std::size_t column_count{};
    std::vector<ScreenTableCell> cells;
    std::vector<ScreenTableMergedCellCandidate> merged_cell_candidates;
    std::optional<std::size_t> header_row_candidate;
    bool header_row_manually_selected{};
    ScreenTableAxisMethod row_boundary_method{ScreenTableAxisMethod::selected_region_only};
    ScreenTableAxisMethod column_boundary_method{ScreenTableAxisMethod::selected_region_only};
    std::size_t ocr_cells_attempted{};
    std::size_t ocr_cells_failed{};
    std::size_t ocr_bytes_accepted{};
    bool ocr_configured{};
    bool ocr_output_limited{};
    std::size_t findings_omitted{};
    std::vector<ScreenTableFinding> findings;
};

// The callback receives the original RGB24 image and a half-open cell rectangle in full-image
// coordinates. It must be a caller-configured local OCR implementation; this core never starts,
// installs, or contacts an OCR service. Returned text must be UTF-8 and fit within maximum_output_bytes.
using ScreenTableOcrCallback = std::function<OperationResult<std::string>(
    const ScreenTableImageView& image, ScreenTableRect cell_region, std::size_t maximum_output_bytes,
    std::stop_token cancellation)>;

struct ScreenTableExtractionOptions {
    std::uint8_t dark_pixel_threshold{180U};
    double minimum_rule_coverage{0.72};
    double maximum_blank_band_coverage{0.002};
    std::size_t minimum_cell_width_px{12U};
    std::size_t minimum_cell_height_px{8U};
    std::size_t minimum_column_gap_px{8U};
    std::size_t minimum_row_gap_px{3U};
    std::size_t maximum_cells{20'000U};
    std::size_t maximum_rows_or_columns{1'000U};
    std::size_t maximum_cell_text_bytes{64U << 10U};
    std::size_t maximum_total_ocr_bytes{4U << 20U};
    std::size_t maximum_findings{1'000U};
    ScreenTableOcrCallback ocr;
};

struct ScreenTableExportOptions {
    std::size_t maximum_output_bytes{16U << 20U};
};

// Finds strong ruling lines first, then uses sufficiently wide blank bands where a ruling is
// absent. Partial rules are used to retain separators that disappear across a possible merged
// cell. All OCR remains optional and injected. The function reads only the selected crop and
// returns an editable in-memory cell matrix; it never changes the image or writes a file.
[[nodiscard]] OperationResult<ScreenTableReport>
extract_screen_table(const ScreenTableInput& input, const ScreenTableExtractionOptions& options = {},
                     std::stop_token cancellation = {});

// Replaces one cell's editable UTF-8 text, reparses its value kind, and refreshes the heuristic
// first-row header candidate unless the caller has explicitly selected or cleared a header row.
// Row and column indexes are one-based.
[[nodiscard]] OperationResult<bool> edit_screen_table_cell(ScreenTableReport& report, std::size_t row,
                                                           std::size_t column, std::string text);

// Marks one one-based row as headers, or explicitly clears header designation with std::nullopt.
// The manual choice remains in effect when cells are subsequently edited.
[[nodiscard]] OperationResult<bool> set_screen_table_header_row(ScreenTableReport& report,
                                                                std::optional<std::size_t> row);

[[nodiscard]] OperationResult<std::string>
export_screen_table(const ScreenTableReport& report, ScreenTableExportFormat format,
                    const ScreenTableExportOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ScreenTableAxisMethod method) noexcept;
[[nodiscard]] std::string_view to_string(ScreenTableCellValueKind kind) noexcept;
[[nodiscard]] std::string_view to_string(ScreenTableFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(ScreenTableFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(ScreenTableExportFormat format) noexcept;

} // namespace nudglet::diagnostics
