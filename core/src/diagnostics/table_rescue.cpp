// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/table_rescue.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError make_error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index]);
        if (lead <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t count = 0U;
        std::uint32_t code_point = 0U;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            count = 2U;
            code_point = static_cast<std::uint32_t>(lead & 0x1fU);
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            count = 3U;
            code_point = static_cast<std::uint32_t>(lead & 0x0fU);
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            count = 4U;
            code_point = static_cast<std::uint32_t>(lead & 0x07U);
        } else {
            return false;
        }
        if (count > value.size() - index) return false;
        for (std::size_t offset = 1U; offset < count; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(continuation & 0x3fU);
        }
        if ((count == 3U && code_point < 0x800U) || (count == 4U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU) {
            return false;
        }
        index += count;
    }
    return true;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    const auto is_space = [](char character) {
        return character == ' ' || character == '\t' || character == '\r' ||
               character == '\n' || character == '\f' || character == '\v';
    };
    while (!value.empty() && is_space(value.front())) value.remove_prefix(1U);
    while (!value.empty() && is_space(value.back())) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] bool digits_only(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](char character) {
        return character >= '0' && character <= '9';
    });
}

struct NumberInterpretation {
    TableRescueCellKind kind{TableRescueCellKind::text};
    std::optional<std::string> canonical;
    std::string explanation;
};

[[nodiscard]] NumberInterpretation interpret_numeric(std::string_view display,
                                                      TableRescueNumericConvention convention) {
    const auto trimmed = trim_ascii(display);
    if (trimmed.empty())
        return NumberInterpretation{TableRescueCellKind::empty, std::nullopt, {}};

    std::string_view number = trimmed;
    bool percentage = false;
    if (number.back() == '%') {
        percentage = true;
        number.remove_suffix(1U);
        number = trim_ascii(number);
    }
    if (number.empty()) return {};
    std::size_t sign_offset = 0U;
    if (number.front() == '+' || number.front() == '-') sign_offset = 1U;
    if (sign_offset == number.size()) return {};
    const auto unsigned_number = number.substr(sign_offset);
    const bool only_integer_digits = digits_only(unsigned_number);
    if (convention == TableRescueNumericConvention::automatic) {
        if (only_integer_digits) {
            if (!percentage && unsigned_number.size() > 1U && unsigned_number.front() == '0') {
                return NumberInterpretation{TableRescueCellKind::identifier, std::nullopt,
                                            "Leading zeroes are preserved as an identifier."};
            }
            return NumberInterpretation{
                percentage ? TableRescueCellKind::percentage : TableRescueCellKind::integer,
                std::string(number) + (percentage ? "%" : ""), {}};
        }
        const bool numeric_characters = std::all_of(unsigned_number.begin(), unsigned_number.end(),
            [](char character) {
                return (character >= '0' && character <= '9') || character == ',' || character == '.' ||
                       character == ' ' || character == '\'' || character == '\t';
            });
        if (!numeric_characters || std::none_of(unsigned_number.begin(), unsigned_number.end(),
                                                [](char character) {
                                                    return character == ',' || character == '.' ||
                                                           character == ' ' || character == '\'';
                                                })) {
            return NumberInterpretation{TableRescueCellKind::text, std::nullopt, {}};
        }
        return NumberInterpretation{
            TableRescueCellKind::ambiguous_numeric, std::nullopt,
            "Numeric punctuation can mark decimals or digit grouping; choose a locale before normalization."};
    }

    char decimal_separator = '.';
    char group_separator = ',';
    switch (convention) {
    case TableRescueNumericConvention::decimal_point_group_comma:
        decimal_separator = '.';
        group_separator = ',';
        break;
    case TableRescueNumericConvention::decimal_comma_group_point:
        decimal_separator = ',';
        group_separator = '.';
        break;
    case TableRescueNumericConvention::decimal_point_group_space:
        decimal_separator = '.';
        group_separator = ' ';
        break;
    case TableRescueNumericConvention::decimal_comma_group_space:
        decimal_separator = ',';
        group_separator = ' ';
        break;
    case TableRescueNumericConvention::decimal_point_no_grouping:
        decimal_separator = '.';
        group_separator = '\0';
        break;
    case TableRescueNumericConvention::decimal_comma_no_grouping:
        decimal_separator = ',';
        group_separator = '\0';
        break;
    case TableRescueNumericConvention::automatic:
        break;
    }

    const auto decimal_at = unsigned_number.find(decimal_separator);
    if (decimal_at != std::string_view::npos &&
        unsigned_number.find(decimal_separator, decimal_at + 1U) != std::string_view::npos) return {};
    const auto integer_part = unsigned_number.substr(0U, decimal_at == std::string_view::npos
                                                             ? unsigned_number.size() : decimal_at);
    const auto fraction = decimal_at == std::string_view::npos
                              ? std::string_view{} : unsigned_number.substr(decimal_at + 1U);
    if (decimal_at != std::string_view::npos && !digits_only(fraction)) return {};
    if (decimal_at == std::string_view::npos && !fraction.empty()) return {};
    if (integer_part.empty() && fraction.empty()) return {};

    std::string integer_digits;
    const auto first_group_separator = group_separator == '\0'
                                           ? std::string_view::npos
                                           : integer_part.find(group_separator);
    const auto first_group = integer_part.substr(0U, first_group_separator == std::string_view::npos
                                                          ? integer_part.size() : first_group_separator);
    if (!first_group.empty() && !digits_only(first_group)) return {};
    if (first_group.empty() && !integer_part.empty()) return {};
    if (first_group_separator != std::string_view::npos &&
        (first_group.empty() || first_group.size() > 3U)) return {};
    integer_digits.append(first_group);
    std::size_t group_begin = first_group_separator == std::string_view::npos
                                  ? integer_part.size() : first_group_separator + 1U;
    while (group_begin < integer_part.size()) {
        const auto next_separator = integer_part.find(group_separator, group_begin);
        const auto group = integer_part.substr(group_begin, next_separator == std::string_view::npos
                                                               ? integer_part.size() - group_begin
                                                               : next_separator - group_begin);
        if (group.size() != 3U || !digits_only(group)) return {};
        integer_digits.append(group);
        group_begin = next_separator == std::string_view::npos
                          ? integer_part.size() : next_separator + 1U;
    }
    if (integer_part.empty()) integer_digits = "0";
    if (decimal_at == std::string_view::npos && integer_digits.empty()) return {};

    const bool has_grouping = first_group_separator != std::string_view::npos;
    if (group_separator != '\0' &&
        std::any_of(integer_part.begin(), integer_part.end(), [group_separator](char character) {
            return character == ',' || character == '.' || character == '\'' || character == ' ';
        }) && !has_grouping) {
        return {};
    }
    std::string canonical;
    canonical.reserve(number.size() + 1U);
    if (sign_offset != 0U) canonical.push_back(number.front());
    canonical.append(integer_digits);
    if (decimal_at != std::string_view::npos) {
        canonical.push_back('.');
        canonical.append(fraction);
    }
    if (percentage) canonical.push_back('%');
    if (!has_grouping && decimal_at == std::string_view::npos &&
        integer_digits.size() > 1U && integer_digits.front() == '0' && !percentage) {
        return NumberInterpretation{TableRescueCellKind::identifier, std::nullopt,
                                    "Leading zeroes are preserved as an identifier."};
    }
    return NumberInterpretation{
        percentage ? TableRescueCellKind::percentage
                   : (decimal_at == std::string_view::npos ? TableRescueCellKind::integer
                                                            : TableRescueCellKind::decimal),
        std::move(canonical), {}};
}

void apply_interpretation(TableRescueCell& cell, TableRescueNumericConvention convention) {
    const auto interpreted = interpret_numeric(cell.editable_text, convention);
    cell.value_kind = interpreted.kind;
    cell.canonical_numeric = interpreted.canonical;
    cell.interpretation_explanation = interpreted.explanation;
}

[[nodiscard]] bool valid_options(const TableRescueOptions& options) noexcept {
    return options.maximum_candidates > 0U &&
           options.maximum_candidates <= kTableRescueHardMaximumCandidates &&
           options.maximum_rows_or_columns > 0U &&
           options.maximum_rows_or_columns <= kTableRescueHardMaximumRowsOrColumns &&
           options.maximum_cells_per_candidate > 0U &&
           options.maximum_cells_per_candidate <= kTableRescueHardMaximumCellsPerCandidate &&
           options.maximum_total_cells > 0U &&
           options.maximum_total_cells <= kTableRescueHardMaximumTotalCells &&
           options.maximum_text_bytes_per_cell > 0U &&
           options.maximum_text_bytes_per_cell <= kTableRescueHardMaximumTextBytesPerCell &&
           options.maximum_total_text_bytes > 0U &&
           options.maximum_total_text_bytes <= kTableRescueHardMaximumTotalTextBytes &&
           options.maximum_source_reference_bytes > 0U &&
           options.maximum_source_reference_bytes <= kTableRescueHardMaximumSourceReferenceBytes &&
           options.maximum_boundaries > 0U &&
           options.maximum_boundaries <= kTableRescueHardMaximumBoundaries &&
           options.maximum_merge_candidates <= kTableRescueHardMaximumMergeCandidates &&
           options.maximum_issues <= kTableRescueHardMaximumIssues &&
           options.maximum_export_bytes > 0U &&
           options.maximum_export_bytes <= kTableRescueHardMaximumExportBytes &&
           options.maximum_source_bytes > 0U &&
           options.maximum_source_bytes <= kTableRescueHardMaximumInputBytes &&
           options.maximum_raster_pixels > 0U &&
           options.maximum_raster_pixels <= kTableRescueHardMaximumRasterPixels;
}

void add_issue(TableRescueReport& report, TableRescueCandidate& candidate,
               const TableRescueOptions& options, TableRescueIssueKind kind,
               TableRescueIssueSeverity severity, std::string explanation,
               std::optional<std::size_t> row = std::nullopt,
               std::optional<std::size_t> column = std::nullopt) {
    if (report.issues_emitted >= options.maximum_issues) {
        report.issues_truncated = true;
        return;
    }
    candidate.issues.push_back(TableRescueIssue{kind, severity, row, column, std::move(explanation)});
    ++report.issues_emitted;
}

void refresh_numeric_issues(TableRescueReport& report, TableRescueCandidate& candidate) {
    const auto old_size = candidate.issues.size();
    std::erase_if(candidate.issues, [](const TableRescueIssue& issue) {
        return issue.kind == TableRescueIssueKind::numeric_locale_ambiguous;
    });
    const auto removed = old_size - candidate.issues.size();
    report.issues_emitted = removed <= report.issues_emitted ? report.issues_emitted - removed : 0U;
    for (const auto& cell : candidate.cells) {
        if (cell.value_kind != TableRescueCellKind::ambiguous_numeric) continue;
        if (report.issues_emitted >= report.issue_limit) {
            report.issues_truncated = true;
            break;
        }
        candidate.issues.push_back(TableRescueIssue{
            TableRescueIssueKind::numeric_locale_ambiguous,
            TableRescueIssueSeverity::warning, cell.row, cell.column,
            cell.interpretation_explanation});
        ++report.issues_emitted;
    }
}

struct BoundaryQuality {
    double confidence{0.5};
    double coverage{0.5};
    bool malformed_order{};
};

[[nodiscard]] BoundaryQuality evaluate_boundaries(
    const std::vector<TableRescueBoundaryEvidence>& boundaries, std::size_t expected_count) {
    if (boundaries.empty()) return {};
    double confidence_sum = 0.0;
    bool malformed = false;
    std::optional<double> previous;
    for (const auto& boundary : boundaries) {
        confidence_sum += boundary.confidence;
        if (boundary.position.has_value()) {
            if (previous.has_value() && *boundary.position <= *previous) malformed = true;
            previous = boundary.position;
        }
    }
    const double confidence = confidence_sum / static_cast<double>(boundaries.size());
    const double coverage = expected_count == 0U ? 0.0
        : std::min(1.0, static_cast<double>(boundaries.size()) / static_cast<double>(expected_count));
    return BoundaryQuality{malformed ? confidence * 0.5 : confidence, coverage, malformed};
}

[[nodiscard]] bool valid_rect(const TableRescueRect& rect) noexcept {
    return std::isfinite(rect.x) && std::isfinite(rect.y) &&
           std::isfinite(rect.width) && std::isfinite(rect.height) &&
           rect.width > 0.0 && rect.height > 0.0;
}

[[nodiscard]] bool valid_source_kind(TableRescueSourceKind kind) noexcept {
    switch (kind) {
    case TableRescueSourceKind::pdf_document:
    case TableRescueSourceKind::scanned_document_raster:
    case TableRescueSourceKind::screenshot:
    case TableRescueSourceKind::image_report:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_numeric_convention(TableRescueNumericConvention convention) noexcept {
    switch (convention) {
    case TableRescueNumericConvention::automatic:
    case TableRescueNumericConvention::decimal_point_group_comma:
    case TableRescueNumericConvention::decimal_comma_group_point:
    case TableRescueNumericConvention::decimal_point_group_space:
    case TableRescueNumericConvention::decimal_comma_group_space:
    case TableRescueNumericConvention::decimal_point_no_grouping:
    case TableRescueNumericConvention::decimal_comma_no_grouping:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_cell_kind(TableRescueCellKind kind) noexcept {
    switch (kind) {
    case TableRescueCellKind::empty:
    case TableRescueCellKind::text:
    case TableRescueCellKind::integer:
    case TableRescueCellKind::decimal:
    case TableRescueCellKind::percentage:
    case TableRescueCellKind::identifier:
    case TableRescueCellKind::ambiguous_numeric:
        return true;
    }
    return false;
}

[[nodiscard]] std::optional<OperationError>
validate_evidence(const TableRescueCandidateEvidence& evidence, const TableRescueOptions& options,
                  std::size_t& cells, std::size_t& text_bytes, std::stop_token cancellation) {
    switch (evidence.source_kind) {
    case TableRescueSourceKind::pdf_document:
    case TableRescueSourceKind::scanned_document_raster:
    case TableRescueSourceKind::screenshot:
    case TableRescueSourceKind::image_report:
        break;
    default:
        return make_error(OperationErrorCode::invalid_input, "A table candidate has an unknown source kind.");
    }
    switch (evidence.numeric_convention) {
    case TableRescueNumericConvention::automatic:
    case TableRescueNumericConvention::decimal_point_group_comma:
    case TableRescueNumericConvention::decimal_comma_group_point:
    case TableRescueNumericConvention::decimal_point_group_space:
    case TableRescueNumericConvention::decimal_comma_group_space:
    case TableRescueNumericConvention::decimal_point_no_grouping:
    case TableRescueNumericConvention::decimal_comma_no_grouping:
        break;
    default:
        return make_error(OperationErrorCode::invalid_input, "A table candidate has an unknown numeric convention.");
    }
    if (evidence.source_reference.empty() ||
        evidence.source_reference.size() > options.maximum_source_reference_bytes ||
        !valid_utf8(evidence.source_reference)) {
        return make_error(OperationErrorCode::invalid_input,
                          "A table candidate has an invalid or over-limit source reference.");
    }
    if (evidence.rows.size() > options.maximum_rows_or_columns ||
        evidence.expected_column_count > options.maximum_rows_or_columns ||
        evidence.row_boundaries.size() > options.maximum_boundaries ||
        evidence.column_boundaries.size() > options.maximum_boundaries ||
        evidence.merge_hints.size() > options.maximum_merge_candidates) {
        return make_error(OperationErrorCode::invalid_input,
                          "Table evidence exceeds row, column, boundary, or merge limits.");
    }
    if (evidence.extraction_confidence.has_value() &&
        (!std::isfinite(*evidence.extraction_confidence) || *evidence.extraction_confidence < 0.0 ||
         *evidence.extraction_confidence > 1.0)) {
        return make_error(OperationErrorCode::invalid_input, "Table extraction confidence is outside [0,1].");
    }
    if (evidence.header_row_hint.has_value() &&
        (*evidence.header_row_hint == 0U || *evidence.header_row_hint > evidence.rows.size())) {
        return make_error(OperationErrorCode::invalid_input, "A table header hint is outside the candidate rows.");
    }
    for (const auto* boundaries : {&evidence.row_boundaries, &evidence.column_boundaries}) {
        for (const auto& boundary : *boundaries) {
            if (!std::isfinite(boundary.confidence) || boundary.confidence < 0.0 ||
                boundary.confidence > 1.0 ||
                (boundary.position.has_value() && !std::isfinite(*boundary.position))) {
                return make_error(OperationErrorCode::invalid_input,
                                  "Table boundary evidence contains an invalid coordinate or confidence.");
            }
        }
    }
    for (const auto& row : evidence.rows) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
        if (row.size() > options.maximum_rows_or_columns)
            return make_error(OperationErrorCode::invalid_input, "A table row exceeds the column limit.");
        if (row.size() > options.maximum_total_cells ||
            cells > options.maximum_total_cells - row.size())
            return make_error(OperationErrorCode::invalid_input, "Table evidence exceeds the total cell limit.");
        cells += row.size();
        for (const auto& cell : row) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
            if (cell.display_text.size() > options.maximum_text_bytes_per_cell ||
                !valid_utf8(cell.display_text)) {
                return make_error(OperationErrorCode::invalid_input,
                                  "A source cell is invalid UTF-8 or exceeds its text byte limit.");
            }
            if (cell.display_text.size() > options.maximum_total_text_bytes ||
                text_bytes > options.maximum_total_text_bytes - cell.display_text.size())
                return make_error(OperationErrorCode::invalid_input,
                                  "Table evidence exceeds the total source text byte limit.");
            text_bytes += cell.display_text.size();
            if (cell.extraction_confidence.has_value() &&
                (!std::isfinite(*cell.extraction_confidence) ||
                 *cell.extraction_confidence < 0.0 || *cell.extraction_confidence > 1.0)) {
                return make_error(OperationErrorCode::invalid_input,
                                  "A table cell confidence is outside [0,1].");
            }
            if (cell.source_bounds.has_value() && !valid_rect(*cell.source_bounds))
                return make_error(OperationErrorCode::invalid_input, "A table cell has invalid source geometry.");
        }
    }
    for (const auto& hint : evidence.merge_hints) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
        if (!std::isfinite(hint.confidence) || hint.confidence < 0.0 || hint.confidence > 1.0 ||
            hint.evidence.size() > options.maximum_text_bytes_per_cell || !valid_utf8(hint.evidence)) {
            return make_error(OperationErrorCode::invalid_input, "A merge hint is invalid or exceeds its byte limit.");
        }
        if (hint.evidence.size() > options.maximum_total_text_bytes ||
            text_bytes > options.maximum_total_text_bytes - hint.evidence.size())
            return make_error(OperationErrorCode::invalid_input,
                              "Table evidence exceeds the total source text byte limit.");
        text_bytes += hint.evidence.size();
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_report_candidate(const TableRescueCandidate& candidate) noexcept {
    if (candidate.source_reference.empty() ||
        candidate.source_reference.size() > kTableRescueHardMaximumSourceReferenceBytes ||
        !valid_utf8(candidate.source_reference) || !valid_source_kind(candidate.source_kind) ||
        !valid_numeric_convention(candidate.numeric_convention) ||
        candidate.row_count > kTableRescueHardMaximumRowsOrColumns ||
        candidate.column_count > kTableRescueHardMaximumRowsOrColumns ||
        (candidate.column_count != 0U &&
         candidate.row_count > kTableRescueHardMaximumCellsPerCandidate / candidate.column_count) ||
        candidate.cells.size() != candidate.row_count * candidate.column_count ||
        !std::isfinite(candidate.confidence_score) || candidate.confidence_score < 0.0 ||
        candidate.confidence_score > 1.0 ||
        !std::isfinite(candidate.provider_confidence_component) ||
        candidate.provider_confidence_component < 0.0 || candidate.provider_confidence_component > 1.0 ||
        !std::isfinite(candidate.boundary_confidence_component) ||
        candidate.boundary_confidence_component < 0.0 || candidate.boundary_confidence_component > 1.0 ||
        !std::isfinite(candidate.boundary_coverage_component) ||
        candidate.boundary_coverage_component < 0.0 || candidate.boundary_coverage_component > 1.0 ||
        !std::isfinite(candidate.structural_completeness_component) ||
        candidate.structural_completeness_component < 0.0 ||
        candidate.structural_completeness_component > 1.0 ||
        !std::isfinite(candidate.table_shape_component) ||
        candidate.table_shape_component < 0.0 || candidate.table_shape_component > 1.0 ||
        (candidate.header_row_candidate.has_value() &&
         (*candidate.header_row_candidate == 0U ||
          *candidate.header_row_candidate > candidate.row_count))) return false;
    for (std::size_t index = 0U; index < candidate.cells.size(); ++index) {
        const auto& cell = candidate.cells[index];
        if (cell.row != index / candidate.column_count + 1U ||
            cell.column != index % candidate.column_count + 1U ||
            cell.source_display_text.size() > kTableRescueHardMaximumTextBytesPerCell ||
            cell.editable_text.size() > kTableRescueHardMaximumTextBytesPerCell ||
            !valid_utf8(cell.source_display_text) || !valid_utf8(cell.editable_text) ||
            !valid_cell_kind(cell.value_kind) ||
            (cell.extraction_confidence.has_value() &&
             (!std::isfinite(*cell.extraction_confidence) || *cell.extraction_confidence < 0.0 ||
              *cell.extraction_confidence > 1.0)) ||
            (cell.source_bounds.has_value() && !valid_rect(*cell.source_bounds)) ||
            (cell.canonical_numeric.has_value() &&
             (cell.canonical_numeric->size() > kTableRescueHardMaximumTextBytesPerCell ||
              !valid_utf8(*cell.canonical_numeric))) ||
            cell.interpretation_explanation.size() > kTableRescueHardMaximumTextBytesPerCell ||
            !valid_utf8(cell.interpretation_explanation)) return false;
    }
    for (const auto& merge : candidate.merged_cell_candidates) {
        if (merge.first_row == 0U || merge.first_column == 0U ||
            merge.first_row > merge.last_row || merge.first_column > merge.last_column ||
            merge.last_row > candidate.row_count || merge.last_column > candidate.column_count ||
            !std::isfinite(merge.confidence) || merge.confidence < 0.0 || merge.confidence > 1.0 ||
            merge.explanation.size() > kTableRescueHardMaximumTextBytesPerCell ||
            !valid_utf8(merge.explanation) ||
            (merge.evidence_kind != TableRescueMergeEvidenceKind::provider_hint &&
             merge.evidence_kind != TableRescueMergeEvidenceKind::ragged_row_tail)) return false;
    }
    return true;
}

[[nodiscard]] bool append_bounded(std::string& output, std::string_view text, std::size_t limit) {
    if (output.size() > limit || text.size() > limit - output.size()) return false;
    output.append(text);
    return true;
}

[[nodiscard]] bool append_json_string(std::string& output, std::string_view text, std::size_t limit) {
    if (!append_bounded(output, "\"", limit)) return false;
    constexpr std::array<char, 16U> hex{'0', '1', '2', '3', '4', '5', '6', '7',
                                        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    for (const char raw_character : text) {
        const auto character = static_cast<unsigned char>(raw_character);
        switch (character) {
        case '"':
            if (!append_bounded(output, "\\\"", limit)) return false;
            break;
        case '\\':
            if (!append_bounded(output, "\\\\", limit)) return false;
            break;
        case '\b':
            if (!append_bounded(output, "\\b", limit)) return false;
            break;
        case '\f':
            if (!append_bounded(output, "\\f", limit)) return false;
            break;
        case '\n':
            if (!append_bounded(output, "\\n", limit)) return false;
            break;
        case '\r':
            if (!append_bounded(output, "\\r", limit)) return false;
            break;
        case '\t':
            if (!append_bounded(output, "\\t", limit)) return false;
            break;
        default:
            if (character < 0x20U) {
                const std::array<char, 6U> escaped{
                    '\\', 'u', '0', '0', hex[(character >> 4U) & 0x0fU], hex[character & 0x0fU]};
                if (!append_bounded(output, std::string_view(escaped.data(), escaped.size()), limit)) return false;
            } else {
                const char encoded = static_cast<char>(character);
                if (!append_bounded(output, std::string_view(&encoded, 1U), limit)) return false;
            }
        }
    }
    return append_bounded(output, "\"", limit);
}

[[nodiscard]] bool write_delimited_field(std::string& output, std::string_view field, char separator,
                                         std::size_t limit) {
    const bool quote = field.find(separator) != std::string_view::npos ||
                       field.find('"') != std::string_view::npos ||
                       field.find('\r') != std::string_view::npos ||
                       field.find('\n') != std::string_view::npos;
    if (!quote) return append_bounded(output, field, limit);
    if (!append_bounded(output, "\"", limit)) return false;
    for (const char character : field) {
        if (character == '"' && !append_bounded(output, "\"", limit)) return false;
        if (!append_bounded(output, std::string_view(&character, 1U), limit)) return false;
    }
    return append_bounded(output, "\"", limit);
}

[[nodiscard]] bool append_rect_json(std::string& output, const std::optional<TableRescueRect>& rect,
                                    std::size_t limit) {
    if (!rect.has_value()) return append_bounded(output, "null", limit);
    const auto number = [](double value) {
        std::array<char, 64U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                             std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        return converted.ec == std::errc{} ? std::string(buffer.data(), converted.ptr) : std::string{};
    };
    const auto x = number(rect->x);
    const auto y = number(rect->y);
    const auto width = number(rect->width);
    const auto height = number(rect->height);
    return !x.empty() && !y.empty() && !width.empty() && !height.empty() &&
           append_bounded(output, "{\"x\":", limit) && append_bounded(output, x, limit) &&
           append_bounded(output, ",\"y\":", limit) && append_bounded(output, y, limit) &&
           append_bounded(output, ",\"width\":", limit) && append_bounded(output, width, limit) &&
           append_bounded(output, ",\"height\":", limit) && append_bounded(output, height, limit) &&
           append_bounded(output, "}", limit);
}

} // namespace

OperationResult<TableRescueReport>
rank_table_rescue_candidates(std::span<const TableRescueCandidateEvidence> evidence,
                             const TableRescueOptions& options, std::stop_token cancellation) {
    if (!valid_options(options))
        return make_error(OperationErrorCode::invalid_input, "Table Rescue options exceed supported limits.");
    if (evidence.size() > options.maximum_candidates)
        return make_error(OperationErrorCode::invalid_input, "The candidate count exceeds the configured limit.");
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");

    TableRescueReport report;
    report.issue_limit = options.maximum_issues;
    report.candidates.reserve(evidence.size());
    std::size_t total_source_cells = 0U;
    std::size_t total_text_bytes = 0U;
    std::size_t total_normalized_cells = 0U;

    for (const auto& source : evidence) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
        std::size_t candidate_source_cells = 0U;
        if (auto invalid = validate_evidence(source, options, candidate_source_cells, total_text_bytes,
                                            cancellation);
            invalid.has_value()) return *invalid;
        if (total_source_cells > options.maximum_total_cells - candidate_source_cells)
            return make_error(OperationErrorCode::invalid_input,
                              "The total source cell count exceeds the configured limit.");
        total_source_cells += candidate_source_cells;
        report.source_cells_received += candidate_source_cells;

        TableRescueCandidate candidate;
        candidate.source_reference = source.source_reference;
        candidate.page_number = source.page_number;
        candidate.source_kind = source.source_kind;
        candidate.numeric_convention = source.numeric_convention;
        const std::size_t rows = source.rows.size();
        std::size_t observed_columns = 0U;
        for (const auto& row : source.rows) observed_columns = std::max(observed_columns, row.size());
        const std::size_t columns = std::max(observed_columns, source.expected_column_count);
        candidate.row_count = rows;
        candidate.column_count = columns;
        if (rows == 0U || columns == 0U) {
            add_issue(report, candidate, options, TableRescueIssueKind::insufficient_table_shape,
                      TableRescueIssueSeverity::warning,
                      "No non-empty row and column grid was supplied; this candidate cannot be edited as a table.");
        }
        if (rows > 0U && columns > 0U &&
            rows > options.maximum_cells_per_candidate / columns) {
            return make_error(OperationErrorCode::invalid_input,
                              "A normalized table exceeds the configured per-candidate cell limit.");
        }
        const auto normalized_count = rows * columns;
        if (normalized_count > options.maximum_total_cells ||
            total_normalized_cells > options.maximum_total_cells - normalized_count)
            return make_error(OperationErrorCode::invalid_input,
                              "The normalized tables exceed the configured total cell limit.");
        total_normalized_cells += normalized_count;
        report.normalized_cells += normalized_count;

        if (source.expected_column_count != 0U && source.expected_column_count != observed_columns) {
            add_issue(report, candidate, options, TableRescueIssueKind::column_hint_mismatch,
                      TableRescueIssueSeverity::warning,
                      "The provider's expected column count differs from the widest supplied row.");
        }
        const bool ragged = std::any_of(source.rows.begin(), source.rows.end(),
            [columns](const auto& row) { return row.size() != columns; });
        if (ragged) {
            add_issue(report, candidate, options, TableRescueIssueKind::ragged_row_padded,
                      TableRescueIssueSeverity::warning,
                      "Short rows were padded with editable empty cells; missing cells may reflect a merge or failed extraction.");
            add_issue(report, candidate, options, TableRescueIssueKind::merge_or_missing_cell_ambiguous,
                      TableRescueIssueSeverity::warning,
                      "A ragged row does not distinguish a merged cell from missing extracted content.");
        }

        BoundaryQuality row_quality = evaluate_boundaries(source.row_boundaries, rows + 1U);
        BoundaryQuality column_quality = evaluate_boundaries(source.column_boundaries, columns + 1U);
        if (row_quality.coverage < 1.0 || column_quality.coverage < 1.0) {
            add_issue(report, candidate, options, TableRescueIssueKind::missing_boundary_evidence,
                      TableRescueIssueSeverity::information,
                      "Row or column boundary evidence is missing or partial; neutral or partial confidence weight is used.");
        }
        if (row_quality.malformed_order || column_quality.malformed_order) {
            add_issue(report, candidate, options, TableRescueIssueKind::malformed_boundary_order,
                      TableRescueIssueSeverity::warning,
                      "Boundary positions are not monotonic; their confidence contribution was reduced.");
        }
        if (source.row_boundaries.size() > rows + 1U ||
            source.column_boundaries.size() > columns + 1U) {
            add_issue(report, candidate, options, TableRescueIssueKind::malformed_boundary_order,
                      TableRescueIssueSeverity::warning,
                      "More boundaries were supplied than the normalized row or column structure can use.");
        }
        candidate.boundary_confidence_component =
            (row_quality.confidence + column_quality.confidence) / 2.0;
        candidate.boundary_coverage_component =
            (row_quality.coverage + column_quality.coverage) / 2.0;
        const double boundary_quality =
            (candidate.boundary_confidence_component + candidate.boundary_coverage_component) / 2.0;

        double provider_confidence = 0.5;
        if (source.extraction_confidence.has_value()) {
            provider_confidence = *source.extraction_confidence;
        } else {
            double cell_confidence_sum = 0.0;
            std::size_t cell_confidence_count = 0U;
            std::size_t missing_cell_confidence_count = 0U;
            for (const auto& row : source.rows) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                for (const auto& cell : row) {
                    if (cell.extraction_confidence.has_value()) {
                        cell_confidence_sum += *cell.extraction_confidence;
                        ++cell_confidence_count;
                    } else {
                        cell_confidence_sum += 0.5;
                        ++missing_cell_confidence_count;
                    }
                }
            }
            const auto cells_with_or_without_confidence =
                cell_confidence_count + missing_cell_confidence_count;
            if (cells_with_or_without_confidence > 0U) {
                provider_confidence = cell_confidence_sum /
                                      static_cast<double>(cells_with_or_without_confidence);
                if (missing_cell_confidence_count > 0U) {
                    add_issue(report, candidate, options, TableRescueIssueKind::missing_provider_confidence,
                              TableRescueIssueSeverity::information,
                              "Cell confidence was missing in part of the candidate; neutral values were used for those cells.");
                }
            } else {
                add_issue(report, candidate, options, TableRescueIssueKind::missing_provider_confidence,
                          TableRescueIssueSeverity::information,
                          "No provider confidence was supplied; a neutral component is used in the ranking score.");
            }
        }
        candidate.provider_confidence_component = provider_confidence;
        candidate.structural_completeness_component =
            normalized_count == 0U ? 0.0
                                   : static_cast<double>(candidate_source_cells) /
                                         static_cast<double>(normalized_count);
        candidate.table_shape_component = rows >= 2U && columns >= 2U ? 1.0
                                          : (rows > 0U && columns > 0U ? 0.5 : 0.0);
        candidate.confidence_score = std::clamp(
            0.40 * candidate.provider_confidence_component + 0.25 * boundary_quality +
                0.25 * candidate.structural_completeness_component +
                0.10 * candidate.table_shape_component,
            0.0, 1.0);

        if (rows < 2U || columns < 2U) {
            add_issue(report, candidate, options, TableRescueIssueKind::insufficient_table_shape,
                      TableRescueIssueSeverity::information,
                      "The candidate has fewer than two rows or columns, so table structure is less certain.");
        }
        std::size_t cells_with_geometry = 0U;
        candidate.cells.reserve(normalized_count);
        for (std::size_t row = 0U; row < rows; ++row) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
            for (std::size_t column = 0U; column < columns; ++column) {
                TableRescueCell cell;
                cell.row = row + 1U;
                cell.column = column + 1U;
                if (column < source.rows[row].size()) {
                    const auto& source_cell = source.rows[row][column];
                    cell.source_display_text = source_cell.display_text;
                    cell.editable_text = source_cell.display_text;
                    cell.source_bounds = source_cell.source_bounds;
                    cell.extraction_confidence = source_cell.extraction_confidence;
                    cell.source_present = true;
                    if (source_cell.source_bounds.has_value()) ++cells_with_geometry;
                    if (source_cell.extraction_confidence.has_value()) {
                        if (*source_cell.extraction_confidence < 0.5) {
                            add_issue(report, candidate, options, TableRescueIssueKind::low_cell_confidence,
                                      TableRescueIssueSeverity::warning,
                                      "A caller-supplied cell confidence is below 0.5.", row + 1U, column + 1U);
                        }
                    }
                }
                apply_interpretation(cell, source.numeric_convention);
                if (cell.value_kind == TableRescueCellKind::ambiguous_numeric) {
                    add_issue(report, candidate, options, TableRescueIssueKind::numeric_locale_ambiguous,
                              TableRescueIssueSeverity::warning,
                              cell.interpretation_explanation, row + 1U, column + 1U);
                }
                candidate.cells.push_back(std::move(cell));
            }
        }
        if (candidate_source_cells > 0U &&
            cells_with_geometry * 2U < candidate_source_cells) {
            add_issue(report, candidate, options, TableRescueIssueKind::missing_cell_geometry,
                      TableRescueIssueSeverity::information,
                      "Many source cells lack coordinates; visual review cannot be linked back to a precise region.");
        }

        for (const auto& hint : source.merge_hints) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
            if (hint.first_row == 0U || hint.first_column == 0U ||
                hint.first_row > hint.last_row || hint.first_column > hint.last_column ||
                hint.last_row > rows || hint.last_column > columns) {
                add_issue(report, candidate, options, TableRescueIssueKind::invalid_merge_hint,
                          TableRescueIssueSeverity::warning,
                          "An out-of-range provider merge hint was ignored.");
                continue;
            }
            if (report.merge_candidates_emitted >= options.maximum_merge_candidates) {
                report.merge_candidates_truncated = true;
                break;
            }
            candidate.merged_cell_candidates.push_back(TableRescueMergeCandidate{
                hint.first_row, hint.last_row, hint.first_column, hint.last_column, hint.confidence,
                TableRescueMergeEvidenceKind::provider_hint,
                hint.evidence.empty() ? "Caller-provided boundary evidence suggests a merged cell; review before accepting."
                                      : hint.evidence});
            ++report.merge_candidates_emitted;
        }
        if (ragged && columns > 0U) {
            for (std::size_t row = 0U; row < rows; ++row) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                if (source.rows[row].size() >= columns) continue;
                if (report.merge_candidates_emitted >= options.maximum_merge_candidates) {
                    report.merge_candidates_truncated = true;
                    break;
                }
                const auto first_column = source.rows[row].size() + 1U;
                candidate.merged_cell_candidates.push_back(TableRescueMergeCandidate{
                    row + 1U, row + 1U, first_column, columns, 0.35,
                    TableRescueMergeEvidenceKind::ragged_row_tail,
                    "Trailing cells are absent in this row; this may be a merge or incomplete extraction."});
                ++report.merge_candidates_emitted;
            }
        }
        if (rows > 0U && columns > 0U && !candidate.merged_cell_candidates.empty()) {
            const auto difference_columns = columns + 1U;
            std::vector<std::int32_t> difference((rows + 1U) * difference_columns, 0);
            for (const auto& merge : candidate.merged_cell_candidates) {
                const auto top = merge.first_row - 1U;
                const auto bottom = merge.last_row;
                const auto left = merge.first_column - 1U;
                const auto right = merge.last_column;
                ++difference[top * difference_columns + left];
                --difference[bottom * difference_columns + left];
                --difference[top * difference_columns + right];
                ++difference[bottom * difference_columns + right];
            }
            for (std::size_t row = 0U; row <= rows; ++row) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                for (std::size_t column = 0U; column <= columns; ++column) {
                    const auto index = row * difference_columns + column;
                    auto covered = difference[index];
                    if (row > 0U) covered += difference[index - difference_columns];
                    if (column > 0U) covered += difference[index - 1U];
                    if (row > 0U && column > 0U)
                        covered -= difference[index - difference_columns - 1U];
                    difference[index] = covered;
                }
            }
            for (std::size_t row = 0U; row < rows; ++row) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                for (std::size_t column = 0U; column < columns; ++column) {
                    if (difference[row * difference_columns + column] > 0)
                        candidate.cells[row * columns + column].merged_cell_candidate = true;
                }
            }
        }

        if (source.header_row_hint.has_value()) {
            candidate.header_row_candidate = source.header_row_hint;
        } else if (rows >= 2U && columns > 0U) {
            bool first_has_text = false;
            bool first_nonempty_are_text = true;
            for (std::size_t column = 0U; column < columns; ++column) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                const auto& cell = candidate.cells[column];
                if (cell.value_kind == TableRescueCellKind::empty) continue;
                first_has_text = true;
                if (cell.value_kind != TableRescueCellKind::text &&
                    cell.value_kind != TableRescueCellKind::ambiguous_numeric) {
                    first_nonempty_are_text = false;
                }
            }
            bool later_has_numeric = false;
            for (std::size_t index = columns; index < candidate.cells.size(); ++index) {
                if ((index % 256U) == 0U && cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                const auto kind = candidate.cells[index].value_kind;
                if (kind == TableRescueCellKind::integer || kind == TableRescueCellKind::decimal ||
                    kind == TableRescueCellKind::percentage) {
                    later_has_numeric = true;
                    break;
                }
            }
            if (first_has_text && first_nonempty_are_text && later_has_numeric)
                candidate.header_row_candidate = 1U;
        }
        if (candidate.header_row_candidate.has_value()) {
            for (auto& cell : candidate.cells) {
                if (cancellation.stop_requested())
                    return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
                cell.header = cell.row == *candidate.header_row_candidate;
            }
        } else {
            add_issue(report, candidate, options, TableRescueIssueKind::header_row_uncertain,
                      TableRescueIssueSeverity::information,
                      "No explicit or strong heuristic header row was identified; the table remains editable.");
        }
        if (!source.header_row_hint.has_value() && candidate.header_row_candidate.has_value()) {
            add_issue(report, candidate, options, TableRescueIssueKind::header_row_uncertain,
                      TableRescueIssueSeverity::information,
                      "The first row resembles labels followed by numeric data; review the header suggestion.",
                      candidate.header_row_candidate);
        }
        report.candidates.push_back(std::move(candidate));
    }

    report.text_bytes_received = total_text_bytes;
    report.candidate_indexes_by_rank.resize(report.candidates.size());
    for (std::size_t index = 0U; index < report.candidate_indexes_by_rank.size(); ++index)
        report.candidate_indexes_by_rank[index] = index;
    std::stable_sort(report.candidate_indexes_by_rank.begin(), report.candidate_indexes_by_rank.end(),
        [&report](std::size_t left, std::size_t right) {
            return report.candidates[left].confidence_score > report.candidates[right].confidence_score;
        });
    for (std::size_t rank = 0U; rank < report.candidate_indexes_by_rank.size(); ++rank)
        report.candidates[report.candidate_indexes_by_rank[rank]].rank = rank + 1U;
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table Rescue ranking was cancelled.");
    report.unsupported_coverage = {
        "PDF parsing and rendering require a caller-configured local evidence provider.",
        "Scanned-document OCR and image boundary detection require a caller-configured local provider.",
        "Handwriting recognition and semantic reconstruction of complex tables are not performed.",
        "Merge and header detections are review candidates, not definitive document structure.",
        "Punctuation-sensitive numeric values stay ambiguous unless a numeric convention is supplied.",
        "Numeric interpretation supports ASCII digits and separators; currencies, dates, and Unicode grouping marks remain text."};
    return report;
}

OperationResult<TableRescueReport>
rescue_table_source(const TableRescueSourceView& source, const TableRescueEvidenceProvider& provider,
                    const TableRescueOptions& options, std::stop_token cancellation) {
    if (!valid_options(options))
        return make_error(OperationErrorCode::invalid_input, "Table Rescue options exceed supported limits.");
    if (!provider)
        return make_error(OperationErrorCode::unsupported,
                          "No local PDF/OCR evidence provider is configured for this source.");
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table Rescue extraction was cancelled.");
    if (source.source_reference.empty() ||
        source.source_reference.size() > options.maximum_source_reference_bytes ||
        !valid_utf8(source.source_reference)) {
        return make_error(OperationErrorCode::invalid_input, "The source reference is invalid or over its byte limit.");
    }
    switch (source.source_kind) {
    case TableRescueSourceKind::pdf_document:
        if (source.document_bytes.empty() || source.document_bytes.size() > options.maximum_source_bytes ||
            source.rgb24.size() != 0U) {
            return make_error(OperationErrorCode::invalid_input,
                              "PDF source bytes are empty, over limit, or combined with a raster input.");
        }
        break;
    case TableRescueSourceKind::scanned_document_raster:
    case TableRescueSourceKind::screenshot:
    case TableRescueSourceKind::image_report: {
        if (!source.document_bytes.empty() || source.raster_width == 0U || source.raster_height == 0U ||
            source.raster_width > kTableRescueHardMaximumRasterDimension ||
            source.raster_height > kTableRescueHardMaximumRasterDimension ||
            static_cast<std::size_t>(source.raster_width) >
                options.maximum_raster_pixels / source.raster_height) {
            return make_error(OperationErrorCode::invalid_input,
                              "Raster source dimensions or pixel count are outside supported limits.");
        }
        const auto minimum_stride = static_cast<std::size_t>(source.raster_width) * 3U;
        const auto row_stride = source.raster_row_stride == 0U ? minimum_stride : source.raster_row_stride;
        if (row_stride < minimum_stride || row_stride > kTableRescueHardMaximumRasterBytes ||
            static_cast<std::size_t>(source.raster_height - 1U) >
                (kTableRescueHardMaximumRasterBytes - minimum_stride) / row_stride) {
            return make_error(OperationErrorCode::invalid_input, "The RGB24 source stride is invalid.");
        }
        const auto required = static_cast<std::size_t>(source.raster_height - 1U) * row_stride + minimum_stride;
        if (required > kTableRescueHardMaximumRasterBytes || source.rgb24.size() < required ||
            source.rgb24.size() > kTableRescueHardMaximumRasterBytes) {
            return make_error(OperationErrorCode::invalid_input,
                              "The RGB24 source buffer is short or exceeds the raster byte limit.");
        }
        break;
    }
    default:
        return make_error(OperationErrorCode::invalid_input, "The source kind is unknown.");
    }

    OperationResult<std::vector<TableRescueCandidateEvidence>> supplied =
        make_error(OperationErrorCode::internal_error, "The configured provider failed.");
    try {
        supplied = provider(source, options.maximum_candidates, options.maximum_total_cells, cancellation);
    } catch (...) {
        return make_error(OperationErrorCode::io_error, "The configured local table evidence provider failed.");
    }
    if (std::holds_alternative<OperationError>(supplied)) {
        const auto& provider_error = std::get<OperationError>(supplied);
        if (provider_error.code == OperationErrorCode::cancelled || cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table Rescue extraction was cancelled.");
        return make_error(provider_error.code, "The configured local table evidence provider failed.");
    }
    auto provided = std::get<std::vector<TableRescueCandidateEvidence>>(std::move(supplied));
    for (auto& candidate : provided) {
        if (candidate.source_reference.empty()) candidate.source_reference = std::string(source.source_reference);
        if (candidate.source_reference != source.source_reference)
            return make_error(OperationErrorCode::invalid_input,
                              "The provider returned evidence for a different source reference.");
        candidate.source_kind = source.source_kind;
    }
    return rank_table_rescue_candidates(provided, options, cancellation);
}

OperationResult<bool>
edit_table_rescue_cell(TableRescueReport& report, std::size_t candidate_index,
                       std::size_t row, std::size_t column, std::string corrected_text) {
    if (report.schema_version != 1U || candidate_index >= report.candidates.size() ||
        corrected_text.size() > kTableRescueHardMaximumTextBytesPerCell ||
        !valid_utf8(corrected_text)) {
        return make_error(OperationErrorCode::invalid_input, "The table correction is invalid or exceeds its limit.");
    }
    auto& candidate = report.candidates[candidate_index];
    if (!valid_report_candidate(candidate) || row == 0U || row > candidate.row_count ||
        column == 0U || column > candidate.column_count) {
        return make_error(OperationErrorCode::invalid_input, "The table correction addresses an invalid cell.");
    }
    const auto target_index = (row - 1U) * candidate.column_count + (column - 1U);
    std::size_t editable_bytes = corrected_text.size();
    for (std::size_t candidate_number = 0U; candidate_number < report.candidates.size(); ++candidate_number) {
        const auto& other = report.candidates[candidate_number];
        for (std::size_t index = 0U; index < other.cells.size(); ++index) {
            if (candidate_number == candidate_index && index == target_index) continue;
            const auto size = other.cells[index].editable_text.size();
            if (size > kTableRescueHardMaximumTotalTextBytes ||
                editable_bytes > kTableRescueHardMaximumTotalTextBytes - size)
                return make_error(OperationErrorCode::invalid_input,
                                  "The corrected table text exceeds the total byte limit.");
            editable_bytes += size;
        }
    }
    auto& cell = candidate.cells[target_index];
    cell.editable_text = std::move(corrected_text);
    cell.edited = true;
    apply_interpretation(cell, candidate.numeric_convention);
    refresh_numeric_issues(report, candidate);
    return true;
}

OperationResult<bool>
set_table_rescue_numeric_convention(TableRescueReport& report, std::size_t candidate_index,
                                    TableRescueNumericConvention convention) {
    switch (convention) {
    case TableRescueNumericConvention::automatic:
    case TableRescueNumericConvention::decimal_point_group_comma:
    case TableRescueNumericConvention::decimal_comma_group_point:
    case TableRescueNumericConvention::decimal_point_group_space:
    case TableRescueNumericConvention::decimal_comma_group_space:
    case TableRescueNumericConvention::decimal_point_no_grouping:
    case TableRescueNumericConvention::decimal_comma_no_grouping:
        break;
    default:
        return make_error(OperationErrorCode::invalid_input, "The numeric convention is unknown.");
    }
    if (report.schema_version != 1U || candidate_index >= report.candidates.size())
        return make_error(OperationErrorCode::invalid_input, "The table candidate index is invalid.");
    auto& candidate = report.candidates[candidate_index];
    if (!valid_report_candidate(candidate))
        return make_error(OperationErrorCode::invalid_input, "The table candidate is malformed.");
    candidate.numeric_convention = convention;
    for (auto& cell : candidate.cells) apply_interpretation(cell, convention);
    refresh_numeric_issues(report, candidate);
    return true;
}

OperationResult<bool>
set_table_rescue_header_row(TableRescueReport& report, std::size_t candidate_index,
                            std::optional<std::size_t> row) {
    if (report.schema_version != 1U || candidate_index >= report.candidates.size())
        return make_error(OperationErrorCode::invalid_input, "The table candidate index is invalid.");
    auto& candidate = report.candidates[candidate_index];
    if (!valid_report_candidate(candidate) ||
        (row.has_value() && (*row == 0U || *row > candidate.row_count))) {
        return make_error(OperationErrorCode::invalid_input, "The selected header row is invalid.");
    }
    candidate.header_row_manually_selected = true;
    candidate.header_row_candidate = row;
    for (auto& cell : candidate.cells) cell.header = row.has_value() && cell.row == *row;
    return true;
}

OperationResult<std::string>
export_table_rescue_candidate(const TableRescueReport& report, std::size_t candidate_index,
                              TableRescueExportFormat format, const TableRescueOptions& options,
                              std::stop_token cancellation) {
    if (!valid_options(options) || report.schema_version != 1U ||
        candidate_index >= report.candidates.size() ||
        (format != TableRescueExportFormat::csv && format != TableRescueExportFormat::tsv &&
         format != TableRescueExportFormat::json)) {
        return make_error(OperationErrorCode::invalid_input, "The table export request is invalid.");
    }
    if (format == TableRescueExportFormat::json &&
        (report.confidence_formula.size() > kTableRescueHardMaximumSourceReferenceBytes ||
         !valid_utf8(report.confidence_formula))) {
        return make_error(OperationErrorCode::invalid_input, "The confidence explanation is malformed.");
    }
    const auto& candidate = report.candidates[candidate_index];
    if (!valid_report_candidate(candidate) || candidate.row_count == 0U || candidate.column_count == 0U)
        return make_error(OperationErrorCode::invalid_input, "The selected candidate is not an editable table.");
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
    std::string output;
    const auto limit = options.maximum_export_bytes;
    output.reserve(std::min(limit, candidate.cells.size() * 8U + 256U));
    const auto append = [&output, limit](std::string_view text) {
        return append_bounded(output, text, limit);
    };
    const auto too_large = [] {
        return make_error(OperationErrorCode::invalid_input, "The table export exceeds its configured byte limit.");
    };

    if (format == TableRescueExportFormat::csv || format == TableRescueExportFormat::tsv) {
        const char separator = format == TableRescueExportFormat::csv ? ',' : '\t';
        for (std::size_t row = 0U; row < candidate.row_count; ++row) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
            for (std::size_t column = 0U; column < candidate.column_count; ++column) {
                if (column > 0U && !append(std::string_view(&separator, 1U))) return too_large();
                if (!write_delimited_field(output,
                        candidate.cells[row * candidate.column_count + column].editable_text,
                        separator, limit)) return too_large();
            }
            if (!append("\r\n")) return too_large();
        }
        return output;
    }

    if (!append("{\"schema_version\":1,\"source_reference\":") ||
        !append_json_string(output, candidate.source_reference, limit) ||
        !append(",\"source_kind\":") || !append_json_string(output, to_string(candidate.source_kind), limit) ||
        !append(",\"numeric_convention\":") ||
        !append_json_string(output, to_string(candidate.numeric_convention), limit) ||
        !append(",\"page_number\":") || !append(std::to_string(candidate.page_number)) ||
        !append(",\"rank\":") || !append(std::to_string(candidate.rank)) ||
        !append(",\"confidence_score\":")) return too_large();
    std::array<char, 64U> confidence_buffer{};
    const auto confidence_text = std::to_chars(confidence_buffer.data(),
        confidence_buffer.data() + confidence_buffer.size(), candidate.confidence_score,
        std::chars_format::general, std::numeric_limits<double>::max_digits10);
    if (confidence_text.ec != std::errc{} ||
        !append(std::string_view(confidence_buffer.data(),
                                 static_cast<std::size_t>(confidence_text.ptr - confidence_buffer.data()))) ||
        !append(",\"confidence_formula\":") ||
        !append_json_string(output, report.confidence_formula, limit)) return too_large();
    const auto append_metric = [&output, limit](std::string_view key, double value) {
        if (!append_bounded(output, ",\"", limit) || !append_bounded(output, key, limit) ||
            !append_bounded(output, "\":", limit)) return false;
        std::array<char, 64U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                             std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        return converted.ec == std::errc{} && append_bounded(output,
            std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())), limit);
    };
    const auto append_optional_metric = [&output, limit](std::string_view key,
                                                         std::optional<double> value) {
        if (!append_bounded(output, ",\"", limit) || !append_bounded(output, key, limit) ||
            !append_bounded(output, "\":", limit)) return false;
        if (!value.has_value()) return append_bounded(output, "null", limit);
        std::array<char, 64U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), *value,
                                             std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        return converted.ec == std::errc{} && append_bounded(output,
            std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())), limit);
    };
    if (!append_metric("provider_confidence", candidate.provider_confidence_component) ||
        !append_metric("boundary_confidence", candidate.boundary_confidence_component) ||
        !append_metric("boundary_coverage", candidate.boundary_coverage_component) ||
        !append_metric("structural_completeness", candidate.structural_completeness_component) ||
        !append_metric("table_shape", candidate.table_shape_component) ||
        !append(",\"row_count\":") || !append(std::to_string(candidate.row_count)) ||
        !append(",\"column_count\":") || !append(std::to_string(candidate.column_count)) ||
        !append(",\"header_row\":")) return too_large();
    if (candidate.header_row_candidate.has_value()) {
        if (!append(std::to_string(*candidate.header_row_candidate))) return too_large();
    } else if (!append("null")) {
        return too_large();
    }
    if (!append(",\"cells\":[")) return too_large();
    for (std::size_t index = 0U; index < candidate.cells.size(); ++index) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
        const auto& cell = candidate.cells[index];
        if ((index > 0U && !append(",")) ||
            !append("{\"row\":") || !append(std::to_string(cell.row)) ||
            !append(",\"column\":") || !append(std::to_string(cell.column)) ||
            !append(",\"source_display_text\":") ||
            !append_json_string(output, cell.source_display_text, limit) ||
            !append(",\"text\":") || !append_json_string(output, cell.editable_text, limit) ||
            !append(",\"kind\":") || !append_json_string(output, to_string(cell.value_kind), limit) ||
            !append(",\"interpretation_explanation\":") ||
            !append_json_string(output, cell.interpretation_explanation, limit) ||
            !append_optional_metric("extraction_confidence", cell.extraction_confidence) ||
            !append(",\"canonical_numeric\":")) return too_large();
        if (cell.canonical_numeric.has_value()) {
            if (!append_json_string(output, *cell.canonical_numeric, limit)) return too_large();
        } else if (!append("null")) {
            return too_large();
        }
        if (!append(",\"source_present\":") || !append(cell.source_present ? "true" : "false") ||
            !append(",\"header\":") || !append(cell.header ? "true" : "false") ||
            !append(",\"merged_candidate\":") || !append(cell.merged_cell_candidate ? "true" : "false") ||
            !append(",\"edited\":") || !append(cell.edited ? "true" : "false") ||
            !append(",\"source_bounds\":") || !append_rect_json(output, cell.source_bounds, limit) ||
            !append("}")) return too_large();
    }
    if (!append("],\"merged_cell_candidates\":[")) return too_large();
    for (std::size_t index = 0U; index < candidate.merged_cell_candidates.size(); ++index) {
        const auto& merge = candidate.merged_cell_candidates[index];
        if ((index > 0U && !append(",")) ||
            !append("{\"first_row\":") || !append(std::to_string(merge.first_row)) ||
            !append(",\"last_row\":") || !append(std::to_string(merge.last_row)) ||
            !append(",\"first_column\":") || !append(std::to_string(merge.first_column)) ||
            !append(",\"last_column\":") || !append(std::to_string(merge.last_column)) ||
            !append(",\"confidence\":")) return too_large();
        std::array<char, 64U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                             merge.confidence, std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        if (converted.ec != std::errc{} ||
            !append(std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data()))) ||
            !append(",\"evidence_kind\":") ||
            !append_json_string(output, to_string(merge.evidence_kind), limit) ||
            !append(",\"explanation\":") || !append_json_string(output, merge.explanation, limit) ||
            !append("}")) return too_large();
    }
    if (!append("]}")) return too_large();
    return output;
}

std::string_view to_string(TableRescueSourceKind kind) noexcept {
    switch (kind) {
    case TableRescueSourceKind::pdf_document: return "pdf_document";
    case TableRescueSourceKind::scanned_document_raster: return "scanned_document_raster";
    case TableRescueSourceKind::screenshot: return "screenshot";
    case TableRescueSourceKind::image_report: return "image_report";
    }
    return "unknown";
}

std::string_view to_string(TableRescueNumericConvention convention) noexcept {
    switch (convention) {
    case TableRescueNumericConvention::automatic: return "automatic";
    case TableRescueNumericConvention::decimal_point_group_comma: return "decimal_point_group_comma";
    case TableRescueNumericConvention::decimal_comma_group_point: return "decimal_comma_group_point";
    case TableRescueNumericConvention::decimal_point_group_space: return "decimal_point_group_space";
    case TableRescueNumericConvention::decimal_comma_group_space: return "decimal_comma_group_space";
    case TableRescueNumericConvention::decimal_point_no_grouping: return "decimal_point_no_grouping";
    case TableRescueNumericConvention::decimal_comma_no_grouping: return "decimal_comma_no_grouping";
    }
    return "unknown";
}

std::string_view to_string(TableRescueCellKind kind) noexcept {
    switch (kind) {
    case TableRescueCellKind::empty: return "empty";
    case TableRescueCellKind::text: return "text";
    case TableRescueCellKind::integer: return "integer";
    case TableRescueCellKind::decimal: return "decimal";
    case TableRescueCellKind::percentage: return "percentage";
    case TableRescueCellKind::identifier: return "identifier";
    case TableRescueCellKind::ambiguous_numeric: return "ambiguous_numeric";
    }
    return "unknown";
}

std::string_view to_string(TableRescueIssueKind kind) noexcept {
    switch (kind) {
    case TableRescueIssueKind::missing_provider_confidence: return "missing_provider_confidence";
    case TableRescueIssueKind::missing_boundary_evidence: return "missing_boundary_evidence";
    case TableRescueIssueKind::ragged_row_padded: return "ragged_row_padded";
    case TableRescueIssueKind::column_hint_mismatch: return "column_hint_mismatch";
    case TableRescueIssueKind::numeric_locale_ambiguous: return "numeric_locale_ambiguous";
    case TableRescueIssueKind::malformed_boundary_order: return "malformed_boundary_order";
    case TableRescueIssueKind::low_cell_confidence: return "low_cell_confidence";
    case TableRescueIssueKind::missing_cell_geometry: return "missing_cell_geometry";
    case TableRescueIssueKind::header_row_uncertain: return "header_row_uncertain";
    case TableRescueIssueKind::merge_or_missing_cell_ambiguous: return "merge_or_missing_cell_ambiguous";
    case TableRescueIssueKind::invalid_merge_hint: return "invalid_merge_hint";
    case TableRescueIssueKind::insufficient_table_shape: return "insufficient_table_shape";
    }
    return "unknown";
}

std::string_view to_string(TableRescueIssueSeverity severity) noexcept {
    switch (severity) {
    case TableRescueIssueSeverity::information: return "information";
    case TableRescueIssueSeverity::warning: return "warning";
    }
    return "unknown";
}

std::string_view to_string(TableRescueMergeEvidenceKind kind) noexcept {
    switch (kind) {
    case TableRescueMergeEvidenceKind::provider_hint: return "provider_hint";
    case TableRescueMergeEvidenceKind::ragged_row_tail: return "ragged_row_tail";
    }
    return "unknown";
}

std::string_view to_string(TableRescueExportFormat format) noexcept {
    switch (format) {
    case TableRescueExportFormat::csv: return "csv";
    case TableRescueExportFormat::tsv: return "tsv";
    case TableRescueExportFormat::json: return "json";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
