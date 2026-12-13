// SPDX-License-Identifier: GPL-3.0-only
#include "table_rescue_raster_adapter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace diag = nudglet::diagnostics;

[[nodiscard]] OperationError adapter_error(OperationErrorCode code, const char* message) {
    return {code, message};
}

[[nodiscard]] std::string_view axis_method_name(diag::ScreenTableAxisMethod method) noexcept {
    return diag::to_string(method);
}

[[nodiscard]] bool is_raster_kind(diag::TableRescueSourceKind kind) noexcept {
    switch (kind) {
    case diag::TableRescueSourceKind::scanned_document_raster:
    case diag::TableRescueSourceKind::screenshot:
    case diag::TableRescueSourceKind::image_report:
        return true;
    case diag::TableRescueSourceKind::pdf_document:
        return false;
    }
    return false;
}

void append_count(std::string& output, std::size_t value) {
    output.append(std::to_string(value));
}

[[nodiscard]] std::vector<std::string> coverage_for(const diag::ScreenTableReport& report) {
    std::vector<std::string> notes;
    notes.reserve(5U);

    std::string segmentation = "Selected crop segmentation found ";
    append_count(segmentation, report.row_count);
    segmentation.append(" rows and ");
    append_count(segmentation, report.column_count);
    segmentation.append(" columns. Row boundaries: ");
    segmentation.append(axis_method_name(report.row_boundary_method));
    segmentation.append("; column boundaries: ");
    segmentation.append(axis_method_name(report.column_boundary_method));
    segmentation.append(".");
    notes.push_back(std::move(segmentation));

    std::string ocr = report.ocr_configured
        ? "Caller-configured OCR callback was available; attempted "
        : "No OCR callback was configured; attempted ";
    append_count(ocr, report.ocr_cells_attempted);
    ocr.append(" cells, ");
    append_count(ocr, report.ocr_cells_failed);
    ocr.append(" failed, and ");
    append_count(ocr, report.ocr_bytes_accepted);
    ocr.append(" text bytes were accepted. OCR output limit ");
    ocr.append(report.ocr_output_limited ? "was reached." : "was not reached.");
    notes.push_back(std::move(ocr));

    notes.emplace_back(
        "The OCR callback returns text without confidence values; candidate and per-cell extraction confidence remain unknown.");
    notes.emplace_back(
        "Boundary positions are taken directly from segmented cell rectangles. Boundary confidence is neutral (0.5) because the segmenter supplies no calibration.");
    notes.emplace_back(
        "Possible merged cells are segmentation hints for review, not confirmed merges; segmentation findings contain categories and counts only.");

    constexpr auto finding_kind_count =
        static_cast<std::size_t>(diag::ScreenTableFindingKind::header_row_candidate) + 1U;
    std::array<std::size_t, finding_kind_count> findings{};
    for (const auto& finding : report.findings) {
        const auto index = static_cast<std::size_t>(finding.kind);
        if (index < findings.size()) ++findings[index];
    }
    std::string finding_counts = "Segmentation finding counts: ";
    for (std::size_t index = 0U; index < findings.size(); ++index) {
        if (index != 0U) finding_counts.append(", ");
        finding_counts.append(diag::to_string(static_cast<diag::ScreenTableFindingKind>(index)));
        finding_counts.push_back('=');
        append_count(finding_counts, findings[index]);
    }
    finding_counts.append("; omitted findings: ");
    append_count(finding_counts, report.findings_omitted);
    finding_counts.push_back('.');
    notes.push_back(std::move(finding_counts));
    return notes;
}

} // namespace

OperationResult<TableRescueRasterAdapterResult> adapt_table_rescue_raster(
    const diag::TableRescueSourceView& source,
    diag::ScreenTableRect selected_region,
    const diag::ScreenTableOcrCallback& ocr,
    std::size_t maximum_candidates,
    std::size_t maximum_total_cells,
    diag::ScreenTableExtractionOptions segmentation_options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return adapter_error(OperationErrorCode::cancelled,
                             "Raster table evidence extraction was cancelled.");
    }
    if (!is_raster_kind(source.source_kind) || !source.document_bytes.empty() ||
        source.source_reference.empty() ||
        source.source_reference.size() > diag::kTableRescueHardMaximumSourceReferenceBytes) {
        return adapter_error(OperationErrorCode::invalid_input,
                             "Raster table source metadata is invalid or exceeds its limit.");
    }
    if (maximum_candidates == 0U || maximum_candidates > diag::kTableRescueHardMaximumCandidates ||
        maximum_total_cells == 0U ||
        maximum_total_cells > diag::kTableRescueHardMaximumCellsPerCandidate) {
        return adapter_error(OperationErrorCode::invalid_input,
                             "Raster table evidence limits are outside supported bounds.");
    }

    segmentation_options.maximum_cells = std::min({
        segmentation_options.maximum_cells, maximum_total_cells,
        diag::kScreenTableHardMaximumCells});
    segmentation_options.maximum_rows_or_columns = std::min(
        segmentation_options.maximum_rows_or_columns,
        diag::kScreenTableHardMaximumRowsOrColumns);
    segmentation_options.maximum_cell_text_bytes = std::min(
        segmentation_options.maximum_cell_text_bytes,
        diag::kScreenTableHardMaximumCellTextBytes);
    segmentation_options.maximum_total_ocr_bytes = std::min(
        segmentation_options.maximum_total_ocr_bytes,
        diag::kScreenTableHardMaximumTotalOcrBytes);
    segmentation_options.maximum_findings = std::min(
        segmentation_options.maximum_findings,
        diag::kScreenTableHardMaximumFindings);
    // OCR must always come from the application caller; ignore any callback carried by generic
    // segmentation options so this adapter cannot silently select another OCR implementation.
    segmentation_options.ocr = ocr;

    const diag::ScreenTableInput input{
        diag::ScreenTableImageView{source.rgb24, source.raster_width, source.raster_height,
                                   source.raster_row_stride},
        selected_region};
    auto extracted = diag::extract_screen_table(input, segmentation_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&extracted); error != nullptr) {
        const auto code = cancellation.stop_requested() ? OperationErrorCode::cancelled : error->code;
        return adapter_error(code, code == OperationErrorCode::cancelled
            ? "Raster table evidence extraction was cancelled."
            : "Raster segmentation or local OCR could not complete; source paths and recognized text are omitted.");
    }
    if (cancellation.stop_requested()) {
        return adapter_error(OperationErrorCode::cancelled,
                             "Raster table evidence extraction was cancelled.");
    }

    auto screen = std::get<diag::ScreenTableReport>(std::move(extracted));
    if (screen.row_count == 0U || screen.column_count == 0U ||
        screen.cells.size() != screen.row_count * screen.column_count ||
        screen.column_count > diag::kTableRescueHardMaximumRowsOrColumns ||
        screen.row_count > diag::kTableRescueHardMaximumRowsOrColumns) {
        return adapter_error(OperationErrorCode::invalid_input,
                             "Raster segmentation returned a table outside adapter bounds.");
    }

    TableRescueRasterAdapterResult result;
    result.coverage_notes = coverage_for(screen);

    diag::TableRescueCandidateEvidence candidate;
    candidate.source_reference = std::string(source.source_reference);
    candidate.source_kind = source.source_kind;
    candidate.expected_column_count = screen.column_count;
    candidate.header_row_hint = screen.header_row_candidate;
    candidate.numeric_convention = diag::TableRescueNumericConvention::automatic;
    candidate.rows.resize(screen.row_count);
    for (auto& row : candidate.rows) row.resize(screen.column_count);

    for (std::size_t index = 0U; index < screen.cells.size(); ++index) {
        if ((index & 0x3ffU) == 0U && cancellation.stop_requested()) {
            return adapter_error(OperationErrorCode::cancelled,
                                 "Raster table evidence extraction was cancelled.");
        }
        const auto& cell = screen.cells[index];
        if (cell.row == 0U || cell.row > screen.row_count || cell.column == 0U ||
            cell.column > screen.column_count ||
            (cell.row - 1U) * screen.column_count + (cell.column - 1U) != index) {
            return adapter_error(OperationErrorCode::invalid_input,
                                 "Raster segmentation returned inconsistent cell coordinates.");
        }
        auto& mapped = candidate.rows[cell.row - 1U][cell.column - 1U];
        mapped.display_text = cell.text;
        mapped.source_bounds = diag::TableRescueRect{
            static_cast<double>(cell.pixel_region.x),
            static_cast<double>(cell.pixel_region.y),
            static_cast<double>(cell.pixel_region.width),
            static_cast<double>(cell.pixel_region.height)};
        // ScreenTableOcrCallback exposes no calibrated confidence, so leave the optional unset.
    }

    candidate.row_boundaries.reserve(screen.row_count + 1U);
    for (std::size_t row = 0U; row < screen.row_count; ++row) {
        const auto& first_cell = screen.cells[row * screen.column_count];
        candidate.row_boundaries.push_back({static_cast<double>(first_cell.pixel_region.y), 0.5});
    }
    const auto& last_row_last_cell = screen.cells.back();
    candidate.row_boundaries.push_back({
        static_cast<double>(last_row_last_cell.pixel_region.y + last_row_last_cell.pixel_region.height),
        0.5});

    candidate.column_boundaries.reserve(screen.column_count + 1U);
    for (std::size_t column = 0U; column < screen.column_count; ++column) {
        const auto& first_row_cell = screen.cells[column];
        candidate.column_boundaries.push_back({static_cast<double>(first_row_cell.pixel_region.x), 0.5});
    }
    const auto& first_row_last_cell = screen.cells[screen.column_count - 1U];
    candidate.column_boundaries.push_back({
        static_cast<double>(first_row_last_cell.pixel_region.x + first_row_last_cell.pixel_region.width),
        0.5});

    candidate.merge_hints.reserve(std::min(screen.merged_cell_candidates.size(),
                                           diag::kTableRescueHardMaximumMergeCandidates));
    for (const auto& merge : screen.merged_cell_candidates) {
        if (cancellation.stop_requested()) {
            return adapter_error(OperationErrorCode::cancelled,
                                 "Raster table evidence extraction was cancelled.");
        }
        if (candidate.merge_hints.size() >= diag::kTableRescueHardMaximumMergeCandidates) break;
        candidate.merge_hints.push_back({merge.first_row, merge.last_row,
            merge.first_column, merge.last_column, 0.5,
            "Screen-to-Table detected a possible missing grid segment; review against the source."});
    }
    result.candidates.push_back(std::move(candidate));
    return result;
}

} // namespace nudglet::desktop
