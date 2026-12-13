// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/screen_to_table_extractor.h"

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

constexpr std::size_t kBytesPerPixel = 3U;
constexpr std::size_t kRuleNeighborhoodRadius = 1U;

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
        return character == ' ' || character == '\t' || character == '\r' || character == '\n' ||
               character == '\f' || character == '\v';
    };
    while (!value.empty() && is_space(value.front())) value.remove_prefix(1U);
    while (!value.empty() && is_space(value.back())) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] bool all_digits(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](char character) {
        return character >= '0' && character <= '9';
    });
}

struct ParsedText {
    ScreenTableCellValueKind kind{ScreenTableCellValueKind::empty};
    std::optional<double> numeric;
};

[[nodiscard]] ParsedText parse_cell_text(std::string_view text) {
    if (text.empty()) return {};
    ParsedText parsed{ScreenTableCellValueKind::text, std::nullopt};
    std::string_view number = trim_ascii(text);
    if (number.empty() || number.size() > 4'096U) return parsed;

    bool percentage = false;
    if (number.back() == '%') {
        percentage = true;
        number.remove_suffix(1U);
        number = trim_ascii(number);
        if (number.empty()) return parsed;
    }

    std::string normalized;
    normalized.reserve(number.size() + 1U);
    std::size_t offset = 0U;
    if (number[offset] == '+' || number[offset] == '-') normalized.push_back(number[offset++]);
    if (offset == number.size()) return parsed;

    const auto exponent_at = number.find_first_of("eE", offset);
    const auto mantissa = number.substr(offset, exponent_at == std::string_view::npos
                                                   ? number.size() - offset : exponent_at - offset);
    if (exponent_at != std::string_view::npos) {
        auto exponent = number.substr(exponent_at + 1U);
        if (exponent.empty()) return parsed;
        if (exponent.front() == '+' || exponent.front() == '-') exponent.remove_prefix(1U);
        if (!all_digits(exponent)) return parsed;
    }
    const auto decimal_at = mantissa.find('.');
    if (decimal_at != std::string_view::npos &&
        mantissa.find('.', decimal_at + 1U) != std::string_view::npos) return parsed;
    const auto integer = mantissa.substr(0U, decimal_at == std::string_view::npos
                                                 ? mantissa.size() : decimal_at);
    const auto fraction = decimal_at == std::string_view::npos
                              ? std::string_view{} : mantissa.substr(decimal_at + 1U);
    if ((decimal_at != std::string_view::npos && fraction.empty()) ||
        (!integer.empty() && integer.back() == ',')) return parsed;
    if (!fraction.empty() && !all_digits(fraction)) return parsed;

    std::size_t integer_digits = 0U;
    if (!integer.empty()) {
        const auto first_comma = integer.find(',');
        const auto first_group = integer.substr(0U, first_comma == std::string_view::npos
                                                        ? integer.size() : first_comma);
        if (!all_digits(first_group) ||
            (first_comma != std::string_view::npos && first_group.size() > 3U)) return parsed;
        integer_digits += first_group.size();
        normalized.append(first_group);
        std::size_t group_begin = first_comma == std::string_view::npos ? integer.size() : first_comma + 1U;
        while (group_begin < integer.size()) {
            const auto comma = integer.find(',', group_begin);
            const auto group = integer.substr(group_begin, comma == std::string_view::npos
                                                               ? integer.size() - group_begin : comma - group_begin);
            if (!all_digits(group) || group.size() != 3U) return parsed;
            integer_digits += group.size();
            normalized.append(group);
            group_begin = comma == std::string_view::npos ? integer.size() : comma + 1U;
        }
    }
    if (integer_digits == 0U && fraction.empty()) return parsed;
    if (integer_digits == 0U) normalized.push_back('0');
    if (decimal_at != std::string_view::npos) {
        normalized.push_back('.');
        normalized.append(fraction);
    }
    if (exponent_at != std::string_view::npos) {
        normalized.push_back('e');
        normalized.append(number.substr(exponent_at + 1U));
    }

    double value = 0.0;
    const auto converted = std::from_chars(normalized.data(), normalized.data() + normalized.size(), value,
                                           std::chars_format::general);
    if (converted.ec != std::errc{} || converted.ptr != normalized.data() + normalized.size() ||
        !std::isfinite(value)) return parsed;
    parsed.numeric = value;
    parsed.kind = percentage ? ScreenTableCellValueKind::percentage
                             : (decimal_at != std::string_view::npos || exponent_at != std::string_view::npos
                                    ? ScreenTableCellValueKind::decimal
                                    : ScreenTableCellValueKind::integer);
    return parsed;
}

void assign_parsed_text(ScreenTableCell& cell) {
    const auto parsed = parse_cell_text(cell.text);
    cell.value_kind = parsed.kind;
    cell.numeric_value = parsed.numeric;
}

struct LineGroup {
    std::size_t begin{};
    std::size_t end{};
    std::size_t center{};
};

struct ImageAnalysis {
    std::vector<std::uint8_t> dark;
    std::vector<std::size_t> row_ink;
    std::vector<std::size_t> column_ink;
    std::vector<std::size_t> row_boundaries;
    std::vector<std::size_t> column_boundaries;
    ScreenTableAxisMethod row_method{ScreenTableAxisMethod::selected_region_only};
    ScreenTableAxisMethod column_method{ScreenTableAxisMethod::selected_region_only};
};

[[nodiscard]] std::vector<LineGroup> find_line_groups(const std::vector<std::size_t>& projection,
                                                       std::size_t orthogonal_length,
                                                       double minimum_coverage) {
    std::vector<LineGroup> lines;
    std::size_t index = 0U;
    while (index < projection.size()) {
        const auto coverage = static_cast<double>(projection[index]) /
                              static_cast<double>(orthogonal_length);
        if (coverage < minimum_coverage) {
            ++index;
            continue;
        }
        const auto begin = index;
        while (index < projection.size() &&
               static_cast<double>(projection[index]) / static_cast<double>(orthogonal_length) >=
                   minimum_coverage) ++index;
        lines.push_back(LineGroup{begin, index, begin + (index - begin) / 2U});
    }
    return lines;
}

[[nodiscard]] std::vector<std::size_t> internal_line_centers(const std::vector<LineGroup>& lines,
                                                              std::size_t dimension,
                                                              std::size_t minimum_cell_extent) {
    std::vector<std::size_t> centers;
    for (const auto& line : lines) {
        if (line.center >= minimum_cell_extent && dimension - line.center >= minimum_cell_extent)
            centers.push_back(line.center);
    }
    return centers;
}

[[nodiscard]] std::vector<std::size_t> canonical_boundaries(std::size_t dimension,
                                                             std::vector<std::size_t> centers,
                                                             std::size_t minimum_cell_extent) {
    std::sort(centers.begin(), centers.end());
    std::vector<std::size_t> boundaries{0U};
    for (const auto center : centers) {
        if (center >= dimension || center - boundaries.back() < minimum_cell_extent ||
            dimension - center < minimum_cell_extent) continue;
        boundaries.push_back(center);
    }
    boundaries.push_back(dimension);
    return boundaries;
}

[[nodiscard]] std::vector<std::size_t> whitespace_centers(const std::vector<std::size_t>& projection,
                                                           std::size_t orthogonal_length,
                                                           double maximum_coverage,
                                                           std::size_t minimum_gap,
                                                           std::size_t minimum_cell_extent) {
    std::vector<std::size_t> centers;
    std::size_t index = 0U;
    while (index < projection.size()) {
        const auto coverage = static_cast<double>(projection[index]) /
                              static_cast<double>(orthogonal_length);
        if (coverage > maximum_coverage) {
            ++index;
            continue;
        }
        const auto begin = index;
        while (index < projection.size() &&
               static_cast<double>(projection[index]) / static_cast<double>(orthogonal_length) <=
                   maximum_coverage) ++index;
        const auto end = index;
        if (end - begin < minimum_gap || begin < minimum_cell_extent ||
            projection.size() - end < minimum_cell_extent) continue;
        centers.push_back(begin + (end - begin) / 2U);
    }
    return centers;
}

[[nodiscard]] double local_vertical_rule_coverage(const ImageAnalysis& analysis, std::size_t width,
                                                   std::size_t x, std::size_t top, std::size_t bottom) {
    if (x >= width || top >= bottom) return 0.0;
    const auto left = x > kRuleNeighborhoodRadius ? x - kRuleNeighborhoodRadius : 0U;
    const auto right = std::min(width, x + kRuleNeighborhoodRadius + 1U);
    std::size_t covered_rows = 0U;
    for (std::size_t y = top; y < bottom; ++y) {
        bool covered = false;
        for (std::size_t column = left; column < right; ++column)
            covered = covered || analysis.dark[y * width + column] != 0U;
        if (covered) ++covered_rows;
    }
    return static_cast<double>(covered_rows) / static_cast<double>(bottom - top);
}

[[nodiscard]] double local_horizontal_rule_coverage(const ImageAnalysis& analysis, std::size_t width,
                                                     std::size_t height, std::size_t y,
                                                     std::size_t left, std::size_t right) {
    if (y >= height || left >= right) return 0.0;
    const auto top = y > kRuleNeighborhoodRadius ? y - kRuleNeighborhoodRadius : 0U;
    const auto bottom = std::min(height, y + kRuleNeighborhoodRadius + 1U);
    std::size_t covered_columns = 0U;
    for (std::size_t x = left; x < right; ++x) {
        bool covered = false;
        for (std::size_t row = top; row < bottom; ++row)
            covered = covered || analysis.dark[row * width + x] != 0U;
        if (covered) ++covered_columns;
    }
    return static_cast<double>(covered_columns) / static_cast<double>(right - left);
}

void append_unique_center(std::vector<std::size_t>& centers, std::size_t candidate,
                          std::size_t dimension, std::size_t minimum_cell_extent) {
    if (candidate < minimum_cell_extent || candidate >= dimension ||
        dimension - candidate < minimum_cell_extent) return;
    const bool too_close = std::any_of(centers.begin(), centers.end(), [candidate, minimum_cell_extent](auto existing) {
        const auto distance = existing > candidate ? existing - candidate : candidate - existing;
        return distance < minimum_cell_extent;
    });
    if (!too_close) centers.push_back(candidate);
}

[[nodiscard]] std::uint8_t luminance(const std::uint8_t* pixel) noexcept {
    return static_cast<std::uint8_t>((77U * pixel[0] + 150U * pixel[1] + 29U * pixel[2] + 128U) >> 8U);
}

[[nodiscard]] std::optional<OperationError> validate_image(const ScreenTableInput& input,
                                                             const ScreenTableExtractionOptions& options,
                                                             std::size_t& row_stride) {
    const auto& image = input.image;
    if (image.width == 0U || image.height == 0U || image.width > kScreenTableHardMaximumDimension ||
        image.height > kScreenTableHardMaximumDimension ||
        static_cast<std::size_t>(image.width) > kScreenTableHardMaximumPixels / image.height) {
        return make_error(OperationErrorCode::invalid_input,
                          "The selected image dimensions are empty or exceed supported limits.");
    }
    const auto minimum_stride = static_cast<std::size_t>(image.width) * kBytesPerPixel;
    row_stride = image.row_stride == 0U ? minimum_stride : image.row_stride;
    if (row_stride < minimum_stride || row_stride > kScreenTableHardMaximumImageBytes ||
        minimum_stride > kScreenTableHardMaximumImageBytes ||
        static_cast<std::size_t>(image.height - 1U) >
            (kScreenTableHardMaximumImageBytes - minimum_stride) / row_stride) {
        return make_error(OperationErrorCode::invalid_input,
                          "The RGB24 image stride is inconsistent or exceeds limits.");
    }
    const auto required_bytes = static_cast<std::size_t>(image.height - 1U) * row_stride + minimum_stride;
    if (required_bytes > kScreenTableHardMaximumImageBytes || image.rgb24.size() < required_bytes ||
        image.rgb24.size() > kScreenTableHardMaximumImageBytes) {
        return make_error(OperationErrorCode::invalid_input,
                          "The RGB24 buffer does not cover the image or exceeds limits.");
    }
    const auto& region = input.selected_region;
    if (region.width == 0U || region.height == 0U || region.x > image.width || region.y > image.height ||
        region.width > image.width - region.x || region.height > image.height - region.y ||
        region.width < options.minimum_cell_width_px || region.height < options.minimum_cell_height_px) {
        return make_error(OperationErrorCode::invalid_input,
                          "The selected table region is outside the image or too small for analysis.");
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_options(const ScreenTableExtractionOptions& options) noexcept {
    return std::isfinite(options.minimum_rule_coverage) && options.minimum_rule_coverage >= 0.5 &&
           options.minimum_rule_coverage <= 1.0 && std::isfinite(options.maximum_blank_band_coverage) &&
           options.maximum_blank_band_coverage >= 0.0 && options.maximum_blank_band_coverage <= 0.1 &&
           options.minimum_cell_width_px > 0U &&
           options.minimum_cell_width_px <= kScreenTableHardMaximumDimension &&
           options.minimum_cell_height_px > 0U &&
           options.minimum_cell_height_px <= kScreenTableHardMaximumDimension &&
           options.minimum_column_gap_px > 0U &&
           options.minimum_column_gap_px <= kScreenTableHardMaximumDimension &&
           options.minimum_row_gap_px > 0U &&
           options.minimum_row_gap_px <= kScreenTableHardMaximumDimension &&
           options.maximum_cells > 0U && options.maximum_cells <= kScreenTableHardMaximumCells &&
           options.maximum_rows_or_columns > 0U &&
           options.maximum_rows_or_columns <= kScreenTableHardMaximumRowsOrColumns &&
           options.maximum_cell_text_bytes > 0U &&
           options.maximum_cell_text_bytes <= kScreenTableHardMaximumCellTextBytes &&
           options.maximum_total_ocr_bytes > 0U &&
           options.maximum_total_ocr_bytes <= kScreenTableHardMaximumTotalOcrBytes &&
           options.maximum_findings <= kScreenTableHardMaximumFindings;
}

void add_finding(ScreenTableReport& report, const ScreenTableExtractionOptions& options,
                 ScreenTableFindingKind kind, ScreenTableFindingSeverity severity,
                 std::string explanation, std::optional<std::size_t> row = std::nullopt,
                 std::optional<std::size_t> column = std::nullopt) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_omitted;
        return;
    }
    report.findings.push_back(ScreenTableFinding{kind, severity, row, column, std::move(explanation)});
}

[[nodiscard]] bool report_matrix_valid(const ScreenTableReport& report) noexcept {
    if (report.schema_version != 1U || report.row_count == 0U || report.column_count == 0U ||
        report.row_count > kScreenTableHardMaximumRowsOrColumns ||
        report.column_count > kScreenTableHardMaximumRowsOrColumns ||
        report.row_count > kScreenTableHardMaximumCells / report.column_count ||
        report.cells.size() != report.row_count * report.column_count ||
        (report.header_row_candidate.has_value() &&
         (*report.header_row_candidate == 0U || *report.header_row_candidate > report.row_count))) return false;
    for (std::size_t index = 0U; index < report.cells.size(); ++index) {
        const auto& cell = report.cells[index];
        if (cell.row != index / report.column_count + 1U ||
            cell.column != index % report.column_count + 1U ||
            cell.text.size() > kScreenTableHardMaximumCellTextBytes || !valid_utf8(cell.text) ||
            (cell.numeric_value.has_value() && !std::isfinite(*cell.numeric_value))) return false;
    }
    return true;
}

void infer_header_row(ScreenTableReport& report) {
    if (report.header_row_manually_selected) return;
    report.header_row_candidate.reset();
    for (auto& cell : report.cells) cell.header = false;
    if (report.row_count < 2U) return;
    bool has_label = false;
    bool first_row_has_only_text = true;
    for (std::size_t column = 0U; column < report.column_count; ++column) {
        const auto& cell = report.cells[column];
        if (cell.value_kind == ScreenTableCellValueKind::empty) continue;
        has_label = true;
        if (cell.value_kind != ScreenTableCellValueKind::text) first_row_has_only_text = false;
    }
    if (!has_label || !first_row_has_only_text) return;
    const auto first_data_cell = report.cells.begin() + static_cast<std::ptrdiff_t>(report.column_count);
    const bool later_numeric = std::any_of(first_data_cell, report.cells.end(), [](const auto& cell) {
        return cell.numeric_value.has_value();
    });
    if (!later_numeric) return;
    report.header_row_candidate = 1U;
    for (std::size_t column = 0U; column < report.column_count; ++column)
        report.cells[column].header = true;
}

void add_merged_candidates(ScreenTableReport& report, const ImageAnalysis& analysis,
                           std::size_t crop_width, std::size_t crop_height,
                           const ScreenTableExtractionOptions& options) {
    const auto append_candidate = [&report, &options](ScreenTableMergedCellCandidate candidate) {
        if (report.merged_cell_candidates.size() >= options.maximum_cells) return false;
        report.merged_cell_candidates.push_back(std::move(candidate));
        return true;
    };
    for (std::size_t boundary = 1U; boundary + 1U < analysis.column_boundaries.size(); ++boundary) {
        const auto x = analysis.column_boundaries[boundary];
        std::vector<bool> supported(report.row_count, false);
        std::size_t support_count = 0U;
        for (std::size_t row = 0U; row < report.row_count; ++row) {
            supported[row] = local_vertical_rule_coverage(analysis, crop_width, x,
                                                          analysis.row_boundaries[row],
                                                          analysis.row_boundaries[row + 1U]) >=
                             options.minimum_rule_coverage;
            if (supported[row]) ++support_count;
        }
        if (support_count == 0U || support_count == report.row_count) continue;
        for (std::size_t row = 0U; row < report.row_count; ++row) {
            if (supported[row]) continue;
            if (!append_candidate(ScreenTableMergedCellCandidate{
                    row + 1U, row + 1U, boundary, boundary + 1U,
                    "A vertical rule separates neighboring rows elsewhere but is absent in this row segment."})) return;
        }
    }
    for (std::size_t boundary = 1U; boundary + 1U < analysis.row_boundaries.size(); ++boundary) {
        const auto y = analysis.row_boundaries[boundary];
        std::vector<bool> supported(report.column_count, false);
        std::size_t support_count = 0U;
        for (std::size_t column = 0U; column < report.column_count; ++column) {
            supported[column] = local_horizontal_rule_coverage(analysis, crop_width, crop_height, y,
                                                               analysis.column_boundaries[column],
                                                               analysis.column_boundaries[column + 1U]) >=
                                options.minimum_rule_coverage;
            if (supported[column]) ++support_count;
        }
        if (support_count == 0U || support_count == report.column_count) continue;
        for (std::size_t column = 0U; column < report.column_count; ++column) {
            if (supported[column]) continue;
            if (!append_candidate(ScreenTableMergedCellCandidate{
                    boundary, boundary + 1U, column + 1U, column + 1U,
                    "A horizontal rule separates neighboring columns elsewhere but is absent in this column segment."})) return;
        }
    }
}

[[nodiscard]] bool append_bounded(std::string& output, std::string_view value,
                                  std::size_t maximum_bytes) {
    if (output.size() > maximum_bytes || value.size() > maximum_bytes - output.size()) return false;
    output.append(value);
    return true;
}

[[nodiscard]] std::string json_escaped(std::string_view text) {
    constexpr std::array<char, 16U> hex{'0', '1', '2', '3', '4', '5', '6', '7',
                                        '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    std::string escaped;
    escaped.reserve(text.size());
    for (const char raw_character : text) {
        const auto character = static_cast<unsigned char>(raw_character);
        switch (character) {
        case '"': escaped.append("\\\""); break;
        case '\\': escaped.append("\\\\"); break;
        case '\b': escaped.append("\\b"); break;
        case '\f': escaped.append("\\f"); break;
        case '\n': escaped.append("\\n"); break;
        case '\r': escaped.append("\\r"); break;
        case '\t': escaped.append("\\t"); break;
        default:
            if (character < 0x20U) {
                escaped.append("\\u00");
                escaped.push_back(hex[(character >> 4U) & 0x0fU]);
                escaped.push_back(hex[character & 0x0fU]);
            } else {
                escaped.push_back(static_cast<char>(character));
            }
        }
    }
    return escaped;
}

[[nodiscard]] bool append_json_string(std::string& output, std::string_view value,
                                      std::size_t maximum_bytes) {
    if (!append_bounded(output, "\"", maximum_bytes)) return false;
    const auto escaped = json_escaped(value);
    return append_bounded(output, escaped, maximum_bytes) &&
           append_bounded(output, "\"", maximum_bytes);
}

[[nodiscard]] std::optional<std::string> format_number(double value) {
    if (!std::isfinite(value)) return std::nullopt;
    std::array<char, 64U> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                         std::chars_format::general,
                                         std::numeric_limits<double>::max_digits10);
    if (converted.ec != std::errc{}) return std::nullopt;
    return std::string(buffer.data(), converted.ptr);
}

[[nodiscard]] bool write_delimited_field(std::string& output, std::string_view field, char separator,
                                         std::size_t maximum_bytes) {
    const bool quote = field.find(separator) != std::string_view::npos ||
                       field.find('"') != std::string_view::npos ||
                       field.find('\r') != std::string_view::npos ||
                       field.find('\n') != std::string_view::npos;
    if (!quote) return append_bounded(output, field, maximum_bytes);
    if (!append_bounded(output, "\"", maximum_bytes)) return false;
    for (const char character : field) {
        if (character == '"' && !append_bounded(output, "\"", maximum_bytes)) return false;
        if (!append_bounded(output, std::string_view(&character, 1U), maximum_bytes)) return false;
    }
    return append_bounded(output, "\"", maximum_bytes);
}

} // namespace

OperationResult<ScreenTableRgb24Crop> copy_screen_table_rgb24_crop(
    const ScreenTableImageView& image, ScreenTableRect region, std::uint32_t maximum_dimension,
    std::size_t maximum_pixels, std::size_t maximum_output_bytes) {
    if (image.width == 0U || image.height == 0U || image.width > kScreenTableHardMaximumDimension ||
        image.height > kScreenTableHardMaximumDimension || image.rgb24.empty() ||
        static_cast<std::uint64_t>(image.width) * image.height > kScreenTableHardMaximumPixels ||
        maximum_dimension == 0U || maximum_dimension > kScreenTableHardMaximumDimension ||
        maximum_pixels == 0U || maximum_pixels > kScreenTableHardMaximumPixels ||
        maximum_output_bytes == 0U || maximum_output_bytes > kScreenTableHardMaximumImageBytes) {
        return make_error(OperationErrorCode::invalid_input,
                          "Screen-to-table crop input or output limits are outside supported bounds.");
    }

    const auto image_width = static_cast<std::size_t>(image.width);
    const auto image_height = static_cast<std::size_t>(image.height);
    if (image_width > std::numeric_limits<std::size_t>::max() / kBytesPerPixel) {
        return make_error(OperationErrorCode::invalid_input, "The source image row geometry is invalid.");
    }
    const std::size_t packed_source_row_bytes = image_width * kBytesPerPixel;
    const std::size_t source_stride = image.row_stride == 0U ? packed_source_row_bytes : image.row_stride;
    if (source_stride < packed_source_row_bytes || image_height >
        std::numeric_limits<std::size_t>::max() / source_stride ||
        source_stride * image_height > kScreenTableHardMaximumImageBytes ||
        source_stride * image_height > image.rgb24.size()) {
        return make_error(OperationErrorCode::invalid_input,
                          "The source RGB24 buffer or row stride is outside supported bounds.");
    }

    if (region.width == 0U || region.height == 0U || region.x >= image.width || region.y >= image.height ||
        region.width > image.width - region.x || region.height > image.height - region.y ||
        region.width > maximum_dimension || region.height > maximum_dimension ||
        static_cast<std::uint64_t>(region.width) * region.height > maximum_pixels ||
        region.width > std::numeric_limits<std::size_t>::max() / kBytesPerPixel) {
        return make_error(OperationErrorCode::invalid_input,
                          "The selected RGB24 crop is empty, outside the image, or exceeds its configured limits.");
    }
    const auto crop_stride = static_cast<std::size_t>(region.width) * kBytesPerPixel;
    if (static_cast<std::size_t>(region.height) > std::numeric_limits<std::size_t>::max() / crop_stride) {
        return make_error(OperationErrorCode::invalid_input, "The selected RGB24 crop size overflows.");
    }
    const auto crop_bytes = crop_stride * static_cast<std::size_t>(region.height);
    if (crop_bytes == 0U || crop_bytes > maximum_output_bytes) {
        return make_error(OperationErrorCode::invalid_input,
                          "The selected RGB24 crop exceeds the configured byte limit.");
    }

    ScreenTableRgb24Crop result;
    result.width = region.width;
    result.height = region.height;
    result.row_stride = crop_stride;
    result.rgb24.resize(crop_bytes);
    const auto source_x_bytes = static_cast<std::size_t>(region.x) * kBytesPerPixel;
    for (std::size_t row = 0U; row < region.height; ++row) {
        const auto* source = image.rgb24.data() + (static_cast<std::size_t>(region.y) + row) * source_stride +
                             source_x_bytes;
        auto* destination = result.rgb24.data() + row * crop_stride;
        std::copy_n(source, crop_stride, destination);
    }
    return result;
}

OperationResult<ScreenTableReport>
extract_screen_table(const ScreenTableInput& input, const ScreenTableExtractionOptions& options,
                     std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");
    if (!valid_options(options))
        return make_error(OperationErrorCode::invalid_input, "Screen-to-table options are outside supported limits.");

    std::size_t row_stride = 0U;
    if (auto invalid = validate_image(input, options, row_stride); invalid.has_value()) return *invalid;
    const auto width = static_cast<std::size_t>(input.selected_region.width);
    const auto height = static_cast<std::size_t>(input.selected_region.height);

    ImageAnalysis analysis;
    analysis.dark.resize(width * height);
    analysis.row_ink.assign(height, 0U);
    analysis.column_ink.assign(width, 0U);
    const auto source_x_bytes = static_cast<std::size_t>(input.selected_region.x) * kBytesPerPixel;
    for (std::size_t row = 0U; row < height; ++row) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");
        const auto* source_row = input.image.rgb24.data() +
            (static_cast<std::size_t>(input.selected_region.y) + row) * row_stride + source_x_bytes;
        for (std::size_t column = 0U; column < width; ++column) {
            const bool dark = luminance(source_row + column * kBytesPerPixel) <= options.dark_pixel_threshold;
            const std::uint8_t ink = dark ? 1U : 0U;
            analysis.dark[row * width + column] = ink;
            analysis.row_ink[row] += ink;
            analysis.column_ink[column] += ink;
        }
    }

    std::vector<std::size_t> row_centers;
    const auto strong_rows = find_line_groups(analysis.row_ink, width, options.minimum_rule_coverage);
    row_centers = internal_line_centers(strong_rows, height, options.minimum_cell_height_px);
    analysis.row_method = row_centers.empty() ? ScreenTableAxisMethod::selected_region_only
                                               : ScreenTableAxisMethod::ruled_lines;
    if (row_centers.empty()) {
        row_centers = whitespace_centers(analysis.row_ink, width, options.maximum_blank_band_coverage,
                                         options.minimum_row_gap_px, options.minimum_cell_height_px);
        if (!row_centers.empty()) analysis.row_method = ScreenTableAxisMethod::whitespace_bands;
    }
    analysis.row_boundaries = canonical_boundaries(height, row_centers, options.minimum_cell_height_px);

    std::vector<std::size_t> column_centers;
    const auto strong_columns = find_line_groups(analysis.column_ink, height, options.minimum_rule_coverage);
    column_centers = internal_line_centers(strong_columns, width, options.minimum_cell_width_px);
    analysis.column_method = column_centers.empty() ? ScreenTableAxisMethod::selected_region_only
                                                     : ScreenTableAxisMethod::ruled_lines;
    const double partial_rule_coverage = std::max(0.20, options.minimum_rule_coverage * 0.35);
    for (const auto& line : find_line_groups(analysis.column_ink, height, partial_rule_coverage)) {
        if (line.center < options.minimum_cell_width_px || width - line.center < options.minimum_cell_width_px)
            continue;
        bool supported_in_a_row = false;
        for (std::size_t row = 0U; row + 1U < analysis.row_boundaries.size(); ++row) {
            if (local_vertical_rule_coverage(analysis, width, line.center, analysis.row_boundaries[row],
                                             analysis.row_boundaries[row + 1U]) >= options.minimum_rule_coverage) {
                supported_in_a_row = true;
                break;
            }
        }
        if (supported_in_a_row) {
            append_unique_center(column_centers, line.center, width, options.minimum_cell_width_px);
            analysis.column_method = ScreenTableAxisMethod::ruled_lines;
        }
    }
    if (column_centers.empty()) {
        column_centers = whitespace_centers(analysis.column_ink, height, options.maximum_blank_band_coverage,
                                            options.minimum_column_gap_px, options.minimum_cell_width_px);
        if (!column_centers.empty()) analysis.column_method = ScreenTableAxisMethod::whitespace_bands;
    }
    analysis.column_boundaries = canonical_boundaries(width, column_centers, options.minimum_cell_width_px);

    for (const auto& line : find_line_groups(analysis.row_ink, width, partial_rule_coverage)) {
        if (line.center < options.minimum_cell_height_px || height - line.center < options.minimum_cell_height_px)
            continue;
        bool supported_in_a_column = false;
        for (std::size_t column = 0U; column + 1U < analysis.column_boundaries.size(); ++column) {
            if (local_horizontal_rule_coverage(analysis, width, height, line.center,
                                               analysis.column_boundaries[column],
                                               analysis.column_boundaries[column + 1U]) >=
                options.minimum_rule_coverage) {
                supported_in_a_column = true;
                break;
            }
        }
        if (supported_in_a_column) {
            append_unique_center(row_centers, line.center, height, options.minimum_cell_height_px);
            analysis.row_method = ScreenTableAxisMethod::ruled_lines;
        }
    }
    analysis.row_boundaries = canonical_boundaries(height, row_centers, options.minimum_cell_height_px);

    const auto rows = analysis.row_boundaries.size() - 1U;
    const auto columns = analysis.column_boundaries.size() - 1U;
    if (rows > options.maximum_rows_or_columns || columns > options.maximum_rows_or_columns ||
        rows > options.maximum_cells / columns) {
        return make_error(OperationErrorCode::invalid_input,
                          "Detected table dimensions exceed the configured row, column, or cell limit.");
    }
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");

    ScreenTableReport report;
    report.selected_region = input.selected_region;
    report.row_count = rows;
    report.column_count = columns;
    report.row_boundary_method = analysis.row_method;
    report.column_boundary_method = analysis.column_method;
    report.ocr_configured = static_cast<bool>(options.ocr);
    add_merged_candidates(report, analysis, width, height, options);
    if (analysis.row_method != ScreenTableAxisMethod::ruled_lines &&
        analysis.column_method != ScreenTableAxisMethod::ruled_lines) {
        add_finding(report, options, ScreenTableFindingKind::no_rule_lines,
                    ScreenTableFindingSeverity::information,
                    "No strong complete ruling lines were detected; cells use whitespace bands or the selected region extent.");
    }
    if (analysis.row_method == ScreenTableAxisMethod::whitespace_bands ||
        analysis.column_method == ScreenTableAxisMethod::whitespace_bands) {
        add_finding(report, options, ScreenTableFindingKind::whitespace_boundaries_used,
                    ScreenTableFindingSeverity::information,
                    "At least one row or column boundary was inferred from a blank pixel band.");
    }
    if (!report.merged_cell_candidates.empty()) {
        add_finding(report, options, ScreenTableFindingKind::merged_cell_candidate,
                    ScreenTableFindingSeverity::warning,
                    "One or more cells may span a missing grid segment; review the editable cell model.");
    }

    report.cells.reserve(rows * columns);
    for (std::size_t row = 0U; row < rows; ++row) {
        for (std::size_t column = 0U; column < columns; ++column) {
            const auto left = analysis.column_boundaries[column];
            const auto right = analysis.column_boundaries[column + 1U];
            const auto top = analysis.row_boundaries[row];
            const auto bottom = analysis.row_boundaries[row + 1U];
            report.cells.push_back(ScreenTableCell{
                row + 1U, column + 1U,
                ScreenTableRect{input.selected_region.x + static_cast<std::uint32_t>(left),
                                input.selected_region.y + static_cast<std::uint32_t>(top),
                                static_cast<std::uint32_t>(right - left),
                                static_cast<std::uint32_t>(bottom - top)},
                {}, std::nullopt, ScreenTableCellValueKind::empty, false, false, false});
        }
    }
    for (const auto& candidate : report.merged_cell_candidates) {
        for (std::size_t row = candidate.first_row; row <= candidate.last_row; ++row) {
            for (std::size_t column = candidate.first_column; column <= candidate.last_column; ++column) {
                report.cells[(row - 1U) * columns + (column - 1U)].merged_cell_candidate = true;
            }
        }
    }

    if (options.ocr) {
        bool stop_after_limit = false;
        for (auto& cell : report.cells) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");
            if (stop_after_limit) continue;
            const auto remaining = options.maximum_total_ocr_bytes - report.ocr_bytes_accepted;
            if (remaining == 0U) {
                stop_after_limit = true;
                report.ocr_output_limited = true;
                add_finding(report, options, ScreenTableFindingKind::ocr_output_limit,
                            ScreenTableFindingSeverity::warning,
                            "The configured local OCR callback exhausted the total text budget; remaining cells stay blank.");
                continue;
            }
            const auto cell_budget = std::min(options.maximum_cell_text_bytes, remaining);
            OperationResult<std::string> recognized =
                make_error(OperationErrorCode::internal_error, "OCR callback failed.");
            ++report.ocr_cells_attempted;
            try {
                recognized = options.ocr(input.image, cell.pixel_region, cell_budget, cancellation);
            } catch (...) {
                recognized = make_error(OperationErrorCode::internal_error, "OCR callback failed.");
            }
            if (std::holds_alternative<OperationError>(recognized)) {
                if (std::get<OperationError>(recognized).code == OperationErrorCode::cancelled ||
                    cancellation.stop_requested()) {
                    return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");
                }
                ++report.ocr_cells_failed;
                add_finding(report, options, ScreenTableFindingKind::ocr_failed,
                            ScreenTableFindingSeverity::warning,
                            "The configured local OCR callback could not recognize one cell; that cell remains editable and blank.",
                            cell.row, cell.column);
                continue;
            }
            auto recognized_text = std::get<std::string>(std::move(recognized));
            if (recognized_text.size() > cell_budget || !valid_utf8(recognized_text)) {
                ++report.ocr_cells_failed;
                const bool exceeded = recognized_text.size() > cell_budget;
                report.ocr_output_limited = report.ocr_output_limited || exceeded;
                add_finding(report, options,
                            exceeded ? ScreenTableFindingKind::ocr_output_limit : ScreenTableFindingKind::ocr_failed,
                            ScreenTableFindingSeverity::warning,
                            exceeded
                                ? "The configured local OCR callback exceeded its per-cell output budget; that cell remains blank."
                                : "The configured local OCR callback returned invalid UTF-8; that cell remains blank.",
                            cell.row, cell.column);
                stop_after_limit = exceeded;
                continue;
            }
            report.ocr_bytes_accepted += recognized_text.size();
            cell.text = std::move(recognized_text);
            assign_parsed_text(cell);
        }
    }
    infer_header_row(report);
    if (report.header_row_candidate.has_value()) {
        add_finding(report, options, ScreenTableFindingKind::header_row_candidate,
                    ScreenTableFindingSeverity::information,
                    "The first row contains text labels and later rows contain numeric cells; review it as a possible header row.",
                    report.header_row_candidate);
    }
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Screen-to-table extraction was cancelled.");
    return report;
}

OperationResult<bool> edit_screen_table_cell(ScreenTableReport& report, std::size_t row,
                                             std::size_t column, std::string text) {
    if (!report_matrix_valid(report) || row == 0U || row > report.row_count ||
        column == 0U || column > report.column_count ||
        text.size() > kScreenTableHardMaximumCellTextBytes || !valid_utf8(text)) {
        return make_error(OperationErrorCode::invalid_input, "The cell edit is invalid or outside supported limits.");
    }
    auto& cell = report.cells[(row - 1U) * report.column_count + (column - 1U)];
    cell.text = std::move(text);
    cell.edited = true;
    assign_parsed_text(cell);
    infer_header_row(report);
    return true;
}

OperationResult<bool> set_screen_table_header_row(ScreenTableReport& report, std::optional<std::size_t> row) {
    if (!report_matrix_valid(report) ||
        (row.has_value() && (*row == 0U || *row > report.row_count))) {
        return make_error(OperationErrorCode::invalid_input, "The selected header row is invalid.");
    }
    report.header_row_manually_selected = true;
    report.header_row_candidate = row;
    for (auto& cell : report.cells) cell.header = row.has_value() && cell.row == *row;
    return true;
}

OperationResult<std::string> export_screen_table(const ScreenTableReport& report,
                                                 ScreenTableExportFormat format,
                                                 const ScreenTableExportOptions& options,
                                                 std::stop_token cancellation) {
    if (!report_matrix_valid(report) || options.maximum_output_bytes > kScreenTableHardMaximumExportBytes ||
        (format != ScreenTableExportFormat::csv && format != ScreenTableExportFormat::tsv &&
         format != ScreenTableExportFormat::json)) {
        return make_error(OperationErrorCode::invalid_input, "The table model or export options are invalid.");
    }
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
    std::string output;
    output.reserve(std::min(options.maximum_output_bytes, report.cells.size() * 8U + 256U));
    const auto append = [&output, &options](std::string_view value) {
        return append_bounded(output, value, options.maximum_output_bytes);
    };
    const auto output_limit_error = [] {
        return make_error(OperationErrorCode::invalid_input, "Table export exceeds the configured byte limit.");
    };

    if (format == ScreenTableExportFormat::csv || format == ScreenTableExportFormat::tsv) {
        const char separator = format == ScreenTableExportFormat::csv ? ',' : '\t';
        for (std::size_t row = 0U; row < report.row_count; ++row) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
            for (std::size_t column = 0U; column < report.column_count; ++column) {
                if (column > 0U && !append(std::string_view(&separator, 1U))) return output_limit_error();
                if (!write_delimited_field(output, report.cells[row * report.column_count + column].text,
                                           separator, options.maximum_output_bytes)) return output_limit_error();
            }
            if (!append("\r\n")) return output_limit_error();
        }
        return output;
    }

    const auto& region = report.selected_region;
    if (!append("{\"schema_version\":1,\"selected_region\":{\"x\":") ||
        !append(std::to_string(region.x)) || !append(",\"y\":") || !append(std::to_string(region.y)) ||
        !append(",\"width\":") || !append(std::to_string(region.width)) || !append(",\"height\":") ||
        !append(std::to_string(region.height)) || !append("},\"row_count\":") ||
        !append(std::to_string(report.row_count)) || !append(",\"column_count\":") ||
        !append(std::to_string(report.column_count)) || !append(",\"header_row\":")) {
        return output_limit_error();
    }
    if (report.header_row_candidate.has_value()) {
        if (!append(std::to_string(*report.header_row_candidate))) return output_limit_error();
    } else if (!append("null")) {
        return output_limit_error();
    }
    if (!append(",\"row_boundary_method\":") ||
        !append_json_string(output, to_string(report.row_boundary_method), options.maximum_output_bytes) ||
        !append(",\"column_boundary_method\":") ||
        !append_json_string(output, to_string(report.column_boundary_method), options.maximum_output_bytes) ||
        !append(",\"rows\":[")) return output_limit_error();

    for (std::size_t row = 0U; row < report.row_count; ++row) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
        if ((row > 0U && !append(",")) || !append("[")) return output_limit_error();
        for (std::size_t column = 0U; column < report.column_count; ++column) {
            if (column > 0U && !append(",")) return output_limit_error();
            const auto& cell = report.cells[row * report.column_count + column];
            const auto& rect = cell.pixel_region;
            if (!append("{\"row\":") || !append(std::to_string(cell.row)) ||
                !append(",\"column\":") || !append(std::to_string(cell.column)) ||
                !append(",\"pixel_region\":{\"x\":") || !append(std::to_string(rect.x)) ||
                !append(",\"y\":") || !append(std::to_string(rect.y)) ||
                !append(",\"width\":") || !append(std::to_string(rect.width)) ||
                !append(",\"height\":") || !append(std::to_string(rect.height)) ||
                !append("},\"text\":") ||
                !append_json_string(output, cell.text, options.maximum_output_bytes) ||
                !append(",\"kind\":") ||
                !append_json_string(output, to_string(cell.value_kind), options.maximum_output_bytes) ||
                !append(",\"value\":")) return output_limit_error();
            if (cell.numeric_value.has_value()) {
                const auto number = format_number(*cell.numeric_value);
                if (!number.has_value())
                    return make_error(OperationErrorCode::internal_error, "A numeric cell could not be serialized safely.");
                if (!append(*number)) return output_limit_error();
            } else if (!append("null")) {
                return output_limit_error();
            }
            if (!append(",\"header\":") || !append(cell.header ? "true" : "false") ||
                !append(",\"merged_candidate\":") || !append(cell.merged_cell_candidate ? "true" : "false") ||
                !append(",\"edited\":") || !append(cell.edited ? "true}" : "false}")) {
                return output_limit_error();
            }
        }
        if (!append("]")) return output_limit_error();
    }
    if (!append("],\"merged_cell_candidates\":[")) return output_limit_error();
    for (std::size_t index = 0U; index < report.merged_cell_candidates.size(); ++index) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
        const auto& candidate = report.merged_cell_candidates[index];
        if ((index > 0U && !append(",")) || !append("{\"first_row\":") ||
            !append(std::to_string(candidate.first_row)) || !append(",\"last_row\":") ||
            !append(std::to_string(candidate.last_row)) || !append(",\"first_column\":") ||
            !append(std::to_string(candidate.first_column)) || !append(",\"last_column\":") ||
            !append(std::to_string(candidate.last_column)) || !append(",\"evidence\":") ||
            !append_json_string(output, candidate.evidence, options.maximum_output_bytes) ||
            !append("}")) return output_limit_error();
    }
    if (!append("]}")) return output_limit_error();
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Table export was cancelled.");
    return output;
}

std::string_view to_string(ScreenTableAxisMethod method) noexcept {
    switch (method) {
    case ScreenTableAxisMethod::ruled_lines: return "ruled_lines";
    case ScreenTableAxisMethod::whitespace_bands: return "whitespace_bands";
    case ScreenTableAxisMethod::selected_region_only: return "selected_region_only";
    }
    return "unknown";
}

std::string_view to_string(ScreenTableCellValueKind kind) noexcept {
    switch (kind) {
    case ScreenTableCellValueKind::empty: return "empty";
    case ScreenTableCellValueKind::text: return "text";
    case ScreenTableCellValueKind::integer: return "integer";
    case ScreenTableCellValueKind::decimal: return "decimal";
    case ScreenTableCellValueKind::percentage: return "percentage";
    }
    return "unknown";
}

std::string_view to_string(ScreenTableFindingKind kind) noexcept {
    switch (kind) {
    case ScreenTableFindingKind::no_rule_lines: return "no_rule_lines";
    case ScreenTableFindingKind::whitespace_boundaries_used: return "whitespace_boundaries_used";
    case ScreenTableFindingKind::ocr_failed: return "ocr_failed";
    case ScreenTableFindingKind::ocr_output_limit: return "ocr_output_limit";
    case ScreenTableFindingKind::merged_cell_candidate: return "merged_cell_candidate";
    case ScreenTableFindingKind::header_row_candidate: return "header_row_candidate";
    }
    return "unknown";
}

std::string_view to_string(ScreenTableFindingSeverity severity) noexcept {
    switch (severity) {
    case ScreenTableFindingSeverity::information: return "information";
    case ScreenTableFindingSeverity::warning: return "warning";
    }
    return "unknown";
}

std::string_view to_string(ScreenTableExportFormat format) noexcept {
    switch (format) {
    case ScreenTableExportFormat::csv: return "csv";
    case ScreenTableExportFormat::tsv: return "tsv";
    case ScreenTableExportFormat::json: return "json";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
