// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/csv_repair.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::array<char, 4> kAutoDetectDelimiters{',', ';', '\t', '|'};
constexpr std::size_t kMaximumPaddingSuggestionFields = 16;

struct Cell {
    std::size_t start{};
    std::size_t end{};
    std::size_t value_start{};
    std::size_t value_end{};
    bool quoted{};
    bool closed_quote{};
    bool valid{true};
};

struct PendingFinding {
    CsvFindingKind kind{CsvFindingKind::broken_quoting};
    CsvFindingSeverity severity{CsvFindingSeverity::warning};
    std::size_t offset{};
    std::size_t length{};
    std::string explanation;
};

struct ParsedRow {
    std::size_t start{};
    std::size_t content_end{};
    std::size_t end{};
    std::size_t line_start{1};
    std::size_t line_end{1};
    std::size_t ending_length{};
    std::array<std::size_t, 4> separators{};
    bool structurally_valid{true};
    std::vector<Cell> cells;
    std::vector<PendingFinding> findings;
    std::optional<std::size_t> embedded_newline_offset;
};

enum class FieldState { start, unquoted, quoted, after_quote };

[[nodiscard]] std::optional<std::size_t> newline_width(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size() || (text[offset] != '\r' && text[offset] != '\n')) {
        return std::nullopt;
    }
    if (text[offset] == '\r' && offset + 1U < text.size() && text[offset + 1U] == '\n') {
        return 2U;
    }
    return 1U;
}

[[nodiscard]] std::optional<std::size_t> auto_delimiter_index(char value) noexcept {
    for (std::size_t index = 0; index < kAutoDetectDelimiters.size(); ++index) {
        if (kAutoDetectDelimiters[index] == value) {
            return index;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_configured_delimiter(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return value == '\t' || (byte >= 0x20U && byte <= 0x7EU && value != '"');
}

struct DelimiterDetection {
    char delimiter{','};
    bool ambiguous{};
    std::size_t first_record_end{};
};

[[nodiscard]] DelimiterDetection detect_delimiter(std::string_view text, std::size_t start,
                                                  std::stop_token cancellation) {
    std::array<std::size_t, 4> counts{};
    bool in_quotes = false;
    std::size_t record_end = text.size();
    for (std::size_t index = start; index < text.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return DelimiterDetection{',', false, start};
        }
        const auto value = text[index];
        if (value == '"') {
            if (in_quotes && index + 1U < text.size() && text[index + 1U] == '"') {
                ++index;
            } else {
                in_quotes = !in_quotes;
            }
            continue;
        }
        if (in_quotes) {
            continue;
        }
        if (const auto width = newline_width(text, index); width.has_value()) {
            record_end = index;
            break;
        }
        if (const auto candidate = auto_delimiter_index(value); candidate.has_value()) {
            ++counts[*candidate];
        }
    }

    const auto maximum = *std::max_element(counts.begin(), counts.end());
    if (maximum == 0U) {
        return DelimiterDetection{',', false, record_end};
    }
    std::size_t selected = 0;
    std::size_t tied = 0;
    for (std::size_t index = 0; index < counts.size(); ++index) {
        if (counts[index] == maximum) {
            ++tied;
            if (index == 0U || tied == 1U) {
                selected = index;
            }
        }
    }
    // Comma is the stable tie-breaker when present; otherwise use fixed candidate order.
    if (counts[0] == maximum) {
        selected = 0;
    }
    return DelimiterDetection{kAutoDetectDelimiters[selected], tied > 1U, record_end};
}

[[nodiscard]] std::vector<ParsedRow> parse_records(std::string_view text, std::size_t scan_start,
                                                   char delimiter, std::stop_token cancellation,
                                                   std::optional<OperationError>& error,
                                                   std::size_t& pending_finding_count,
                                                   bool& pending_findings_truncated) {
    std::vector<ParsedRow> rows;
    if (scan_start >= text.size()) {
        return rows;
    }

    ParsedRow row;
    row.start = 0U;
    row.line_start = 1U;
    std::size_t line = 1U;
    std::size_t position = scan_start;
    std::size_t field_start = scan_start;
    std::size_t field_value_start = scan_start;
    std::size_t closing_quote = 0U;
    bool field_quoted = false;
    bool field_closed_quote = false;
    bool field_valid = true;
    auto state = FieldState::start;

    const auto add_pending_finding = [&](PendingFinding finding) {
        if (pending_finding_count == kCsvRepairMaximumFindings) {
            pending_findings_truncated = true;
            return;
        }
        row.findings.push_back(std::move(finding));
        ++pending_finding_count;
    };

    auto add_cell = [&](std::size_t end) {
        Cell cell;
        cell.start = field_start;
        cell.end = end;
        cell.quoted = field_quoted;
        cell.closed_quote = field_closed_quote;
        cell.valid = field_valid;
        cell.value_start = field_quoted ? field_value_start : field_start;
        cell.value_end = field_quoted && field_closed_quote ? closing_quote : end;
        row.cells.push_back(cell);
        if (row.cells.size() > kCsvRepairMaximumFieldsPerRow) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "CSV Repair accepts at most 4,096 fields in one logical row."};
            return false;
        }
        return true;
    };

    auto finalize_row = [&](std::size_t content_end, std::size_t ending_length) {
        if (!add_cell(content_end)) {
            return false;
        }
        row.content_end = content_end;
        row.ending_length = ending_length;
        row.end = content_end + ending_length;
        row.line_end = line;
        rows.push_back(std::move(row));
        if (rows.size() > kCsvRepairMaximumRows) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "CSV Repair accepts at most 100,000 logical rows per operation."};
            return false;
        }
        row = ParsedRow{};
        row.start = content_end + ending_length;
        row.line_start = line + (ending_length == 0U ? 0U : 1U);
        row.line_end = row.line_start;
        field_start = content_end + ending_length;
        field_value_start = field_start;
        closing_quote = 0U;
        field_quoted = false;
        field_closed_quote = false;
        field_valid = true;
        state = FieldState::start;
        return true;
    };

    while (position < text.size()) {
        if ((position & 0xFFFU) == 0U && cancellation.stop_requested()) {
            error = OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
            return {};
        }
        const auto value = text[position];

        if (state == FieldState::quoted) {
            if (value == '"') {
                if (position + 1U < text.size() && text[position + 1U] == '"') {
                    position += 2U;
                    continue;
                }
                closing_quote = position;
                field_closed_quote = true;
                state = FieldState::after_quote;
                ++position;
                continue;
            }
            if (const auto width = newline_width(text, position); width.has_value()) {
                if (!row.embedded_newline_offset.has_value()) {
                    row.embedded_newline_offset = position;
                }
                position += *width;
                ++line;
                continue;
            }
            ++position;
            continue;
        }

        if (const auto width = newline_width(text, position); width.has_value()) {
            if (!finalize_row(position, *width)) {
                return {};
            }
            position += *width;
            ++line;
            row.line_start = line;
            row.line_end = line;
            continue;
        }

        if (state == FieldState::after_quote) {
            if (value == delimiter) {
                if (const auto candidate = auto_delimiter_index(value); candidate.has_value()) {
                    ++row.separators[*candidate];
                }
                if (!add_cell(position)) {
                    return {};
                }
                ++position;
                field_start = position;
                field_value_start = position;
                field_quoted = false;
                field_closed_quote = false;
                field_valid = true;
                state = FieldState::start;
                continue;
            }
            add_pending_finding(
                PendingFinding{CsvFindingKind::broken_quoting, CsvFindingSeverity::error, position, 1U,
                               "Unexpected text follows a closing quote; the field was left unchanged."});
            row.structurally_valid = false;
            field_valid = false;
            state = FieldState::unquoted;
            ++position;
            continue;
        }

        if (state == FieldState::start) {
            if (value == delimiter) {
                if (const auto candidate = auto_delimiter_index(value); candidate.has_value()) {
                    ++row.separators[*candidate];
                }
                if (!add_cell(position)) {
                    return {};
                }
                ++position;
                field_start = position;
                field_value_start = position;
                field_quoted = false;
                field_closed_quote = false;
                field_valid = true;
                continue;
            }
            if (const auto candidate = auto_delimiter_index(value);
                candidate.has_value() && value != delimiter) {
                ++row.separators[*candidate];
            }
            if (value == '"') {
                field_quoted = true;
                field_value_start = position + 1U;
                state = FieldState::quoted;
                ++position;
                continue;
            }
            state = FieldState::unquoted;
            ++position;
            continue;
        }

        if (value == delimiter) {
            if (const auto candidate = auto_delimiter_index(value); candidate.has_value()) {
                ++row.separators[*candidate];
            }
            if (!add_cell(position)) {
                return {};
            }
            ++position;
            field_start = position;
            field_value_start = position;
            field_quoted = false;
            field_closed_quote = false;
            field_valid = true;
            state = FieldState::start;
            continue;
        }
        if (const auto candidate = auto_delimiter_index(value); candidate.has_value()) {
            ++row.separators[*candidate];
        }
        if (value == '"') {
            add_pending_finding(
                PendingFinding{CsvFindingKind::broken_quoting, CsvFindingSeverity::error, position, 1U,
                               "A quote appears inside an unquoted field; the byte was preserved."});
            row.structurally_valid = false;
            field_valid = false;
        }
        ++position;
    }

    if (state == FieldState::quoted) {
        add_pending_finding(PendingFinding{CsvFindingKind::broken_quoting, CsvFindingSeverity::error,
                                           field_start, text.size() - field_start,
                                           "A quoted field reaches end of input without a closing quote. "
                                           "Its row boundaries are ambiguous."});
        row.structurally_valid = false;
        field_valid = false;
    }
    if (row.start < text.size()) {
        if (!finalize_row(text.size(), 0U)) {
            return {};
        }
    }
    return rows;
}

[[nodiscard]] std::string decoded_cell(std::string_view text, const Cell& cell) {
    if (!cell.quoted || !cell.closed_quote || !cell.valid || cell.value_start > cell.value_end ||
        cell.value_end > text.size()) {
        return std::string(text.substr(cell.value_start, cell.value_end - cell.value_start));
    }
    std::string decoded;
    decoded.reserve(cell.value_end - cell.value_start);
    for (std::size_t index = cell.value_start; index < cell.value_end; ++index) {
        if (text[index] == '"' && index + 1U < cell.value_end && text[index + 1U] == '"') {
            decoded.push_back('"');
            ++index;
        } else {
            decoded.push_back(text[index]);
        }
    }
    return decoded;
}

[[nodiscard]] bool has_utf8_bom(std::string_view text, std::size_t offset) noexcept {
    return offset + 3U <= text.size() && static_cast<unsigned char>(text[offset]) == 0xEFU &&
           static_cast<unsigned char>(text[offset + 1U]) == 0xBBU &&
           static_cast<unsigned char>(text[offset + 2U]) == 0xBFU;
}

[[nodiscard]] bool has_unsupported_unicode_bom(std::string_view text) noexcept {
    if (text.size() >= 4U) {
        const auto first = static_cast<unsigned char>(text[0]);
        const auto second = static_cast<unsigned char>(text[1]);
        const auto third = static_cast<unsigned char>(text[2]);
        const auto fourth = static_cast<unsigned char>(text[3]);
        if ((first == 0x00U && second == 0x00U && third == 0xFEU && fourth == 0xFFU) ||
            (first == 0xFFU && second == 0xFEU && third == 0x00U && fourth == 0x00U)) {
            return true;
        }
    }
    if (text.size() >= 2U) {
        const auto first = static_cast<unsigned char>(text[0]);
        const auto second = static_cast<unsigned char>(text[1]);
        return (first == 0xFEU && second == 0xFFU) || (first == 0xFFU && second == 0xFEU);
    }
    return false;
}

[[nodiscard]] std::size_t unsupported_bom_length(std::string_view text) noexcept {
    if (text.size() >= 4U) {
        const auto first = static_cast<unsigned char>(text[0]);
        const auto second = static_cast<unsigned char>(text[1]);
        const auto third = static_cast<unsigned char>(text[2]);
        const auto fourth = static_cast<unsigned char>(text[3]);
        if ((first == 0x00U && second == 0x00U && third == 0xFEU && fourth == 0xFFU) ||
            (first == 0xFFU && second == 0xFEU && third == 0x00U && fourth == 0x00U)) {
            return 4U;
        }
    }
    return has_unsupported_unicode_bom(text) ? 2U : 0U;
}

void add_finding(CsvRepairReport& report, CsvFinding finding) {
    if (report.findings.size() == kCsvRepairMaximumFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(std::move(finding));
}

void add_row_finding(CsvRepairReport& report, const ParsedRow& row, std::size_t row_number,
                     const PendingFinding& finding) {
    add_finding(report, CsvFinding{finding.kind, finding.severity, finding.offset, finding.length, row_number,
                                   row.line_start, row.line_end, finding.explanation});
}

[[nodiscard]] bool is_utf8_continuation(unsigned char value) noexcept {
    return value >= 0x80U && value <= 0xBFU;
}

[[nodiscard]] std::size_t valid_utf8_sequence_length(std::string_view text, std::size_t offset) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first <= 0x7FU) {
        return 1U;
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        if (offset + 1U < text.size() &&
            is_utf8_continuation(static_cast<unsigned char>(text[offset + 1U]))) {
            return 2U;
        }
        return 0U;
    }
    if (first >= 0xE0U && first <= 0xEFU) {
        if (offset + 2U >= text.size()) {
            return 0U;
        }
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        const auto third = static_cast<unsigned char>(text[offset + 2U]);
        const bool valid_second = (first == 0xE0U)   ? (second >= 0xA0U && second <= 0xBFU)
                                  : (first == 0xEDU) ? (second >= 0x80U && second <= 0x9FU)
                                                     : is_utf8_continuation(second);
        return valid_second && is_utf8_continuation(third) ? 3U : 0U;
    }
    if (first >= 0xF0U && first <= 0xF4U) {
        if (offset + 3U >= text.size()) {
            return 0U;
        }
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        const auto third = static_cast<unsigned char>(text[offset + 2U]);
        const auto fourth = static_cast<unsigned char>(text[offset + 3U]);
        const bool valid_second = (first == 0xF0U)   ? (second >= 0x90U && second <= 0xBFU)
                                  : (first == 0xF4U) ? (second >= 0x80U && second <= 0x8FU)
                                                     : is_utf8_continuation(second);
        return valid_second && is_utf8_continuation(third) && is_utf8_continuation(fourth) ? 4U : 0U;
    }
    return 0U;
}

} // namespace

OperationResult<CsvRepairReport> repair_csv(std::string_view input, const CsvRepairOptions& options,
                                            std::stop_token cancellation) {
    if (input.size() > kCsvRepairMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "CSV Repair accepts up to 1 MiB of input per operation."};
    }
    if (options.delimiter.has_value() && !valid_configured_delimiter(*options.delimiter)) {
        return OperationError{
            OperationErrorCode::invalid_input,
            "The CSV delimiter must be printable ASCII or tab, and cannot be a quote or line break."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
    }

    CsvRepairReport report;
    report.input_bytes = input.size();
    const auto unsupported_bom = unsupported_bom_length(input);
    if (unsupported_bom != 0U) {
        report.valid_utf8 = false;
        report.parsing_skipped = true;
        report.preview_text.assign(input);
        report.preview_bytes = report.preview_text.size();
        add_finding(report, CsvFinding{CsvFindingKind::unsupported_encoding_bom, CsvFindingSeverity::error,
                                       0U, unsupported_bom, 0U, 1U, 1U,
                                       "The file has a UTF-16 or UTF-32 byte-order mark. CSV Repair inspects "
                                       "UTF-8 only and preserves these bytes without conversion."});
        return report;
    }

    const bool leading_bom = has_utf8_bom(input, 0U);
    const std::size_t scan_start = leading_bom ? 3U : 0U;
    if (leading_bom) {
        add_finding(report,
                    CsvFinding{CsvFindingKind::utf8_bom, CsvFindingSeverity::information, 0U, 3U, 1U, 1U, 1U,
                               options.remove_utf8_bom_in_preview
                                   ? "A leading UTF-8 BOM is present; the preview removes it while the "
                                     "original input remains unchanged."
                                   : "A leading UTF-8 BOM is present; the preview preserves it."});
    }
    report.preview_text.assign(options.remove_utf8_bom_in_preview && leading_bom ? input.substr(3U) : input);
    report.preview_bytes = report.preview_text.size();

    for (std::size_t offset = 0U; offset < input.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
        }
        const auto length = valid_utf8_sequence_length(input, offset);
        if (length == 0U) {
            report.valid_utf8 = false;
            ++offset;
        } else {
            offset += length;
        }
    }

    if (const auto nul_offset = input.find('\0'); nul_offset != std::string_view::npos) {
        report.parsing_skipped = true;
        add_finding(
            report,
            CsvFinding{CsvFindingKind::suspicious_nul_byte, CsvFindingSeverity::error, nul_offset, 1U, 0U, 1U,
                       1U,
                       "A NUL byte can indicate UTF-16/UTF-32 data without a byte-order mark or non-text "
                       "input. Byte-level CSV parsing was skipped; no conversion was attempted."});
        return report;
    }

    for (std::size_t offset = scan_start; offset + 3U <= input.size(); ++offset) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
        }
        if (has_utf8_bom(input, offset)) {
            add_finding(report,
                        CsvFinding{CsvFindingKind::utf8_bom, CsvFindingSeverity::warning, offset, 3U, 0U, 1U,
                                   1U,
                                   "An embedded UTF-8 BOM occurs inside the CSV data and was preserved."});
            offset += 2U;
        }
    }

    if (options.delimiter.has_value()) {
        report.delimiter = *options.delimiter;
    } else {
        report.delimiter_was_detected = true;
        const auto detection = detect_delimiter(input, scan_start, cancellation);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
        }
        report.delimiter = detection.delimiter;
        report.delimiter_detection_ambiguous = detection.ambiguous;
        if (detection.ambiguous) {
            add_finding(
                report,
                CsvFinding{
                    CsvFindingKind::delimiter_detection_ambiguous, CsvFindingSeverity::warning, scan_start,
                    detection.first_record_end - scan_start, 1U, 1U, 1U,
                    "Several common delimiters occur equally often in the first logical record; a stable "
                    "candidate was selected. Set the delimiter explicitly to resolve this ambiguity."});
        }
    }

    std::optional<OperationError> parse_error;
    std::size_t pending_finding_count = 0U;
    bool pending_findings_truncated = false;
    auto parsed_rows = parse_records(input, scan_start, report.delimiter, cancellation, parse_error,
                                     pending_finding_count, pending_findings_truncated);
    report.findings_truncated = report.findings_truncated || pending_findings_truncated;
    if (parse_error.has_value()) {
        return *parse_error;
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
    }

    report.rows.reserve(parsed_rows.size());
    std::size_t expected_fields = 0U;
    const bool have_header = options.first_row_is_header && !parsed_rows.empty();
    if (have_header) {
        expected_fields = parsed_rows.front().cells.size();
    } else if (!parsed_rows.empty()) {
        expected_fields = parsed_rows.front().cells.size();
    }

    if (have_header) {
        const auto& header = parsed_rows.front();
        std::unordered_map<std::string, std::size_t> seen_headers;
        for (std::size_t column = 0U; column < header.cells.size(); ++column) {
            if ((column & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
            }
            const auto& cell = header.cells[column];
            if (!cell.valid) {
                add_finding(
                    report,
                    CsvFinding{CsvFindingKind::malformed_header, CsvFindingSeverity::warning, cell.start,
                               cell.end - cell.start, 1U, header.line_start, header.line_end,
                               "The header has malformed quoting at column " + std::to_string(column + 1U) +
                                   "; the name was left uninterpreted."});
                continue;
            }
            const auto name = decoded_cell(input, cell);
            const bool blank_name = std::all_of(name.begin(), name.end(),
                                                [](char value) { return value == ' ' || value == '\t'; });
            if (blank_name) {
                add_finding(
                    report,
                    CsvFinding{CsvFindingKind::malformed_header, CsvFindingSeverity::warning, cell.start,
                               cell.end - cell.start, 1U, header.line_start, header.line_end,
                               "The header contains an empty or whitespace-only column name at column " +
                                   std::to_string(column + 1U) + "; a name cannot be inferred safely."});
                continue;
            }
            const auto [existing, inserted] = seen_headers.emplace(name, column);
            if (!inserted) {
                add_finding(report,
                            CsvFinding{CsvFindingKind::malformed_header, CsvFindingSeverity::warning,
                                       cell.start, cell.end - cell.start, 1U, header.line_start,
                                       header.line_end,
                                       "The header repeats the name from column " +
                                           std::to_string(existing->second + 1U) + " at column " +
                                           std::to_string(column + 1U) + "; names were left unchanged."});
            }
        }
    }

    std::size_t candidate_bytes = 0U;
    for (std::size_t row_index = 0U; row_index < parsed_rows.size(); ++row_index) {
        if ((row_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
        }
        const auto& parsed = parsed_rows[row_index];
        const auto row_number = row_index + 1U;
        for (const auto& pending : parsed.findings) {
            add_row_finding(report, parsed, row_number, pending);
        }
        if (options.report_valid_embedded_newlines && parsed.embedded_newline_offset.has_value() &&
            parsed.structurally_valid) {
            add_finding(
                report,
                CsvFinding{CsvFindingKind::embedded_newline, CsvFindingSeverity::information,
                           *parsed.embedded_newline_offset, 1U, row_number, parsed.line_start,
                           parsed.line_end,
                           "A line break inside a quoted field is retained as part of this logical row."});
        }

        std::optional<std::string> suggestion;
        std::string suggestion_reason;
        std::size_t missing_fields = 0U;
        bool row_has_delimiter_ambiguity = false;
        const bool is_data_row = row_index > 0U || !have_header;
        if (is_data_row && expected_fields != 0U && parsed.cells.size() != expected_fields) {
            add_finding(report,
                        CsvFinding{CsvFindingKind::incorrect_field_count, CsvFindingSeverity::warning,
                                   parsed.start, parsed.content_end - parsed.start, row_number,
                                   parsed.line_start, parsed.line_end,
                                   "This logical row has " + std::to_string(parsed.cells.size()) +
                                       " fields; the expected count is " + std::to_string(expected_fields) +
                                       ". Missing values cannot be inferred."});
            if (parsed.cells.size() < expected_fields) {
                missing_fields = expected_fields - parsed.cells.size();
            }

            const auto selected_count = parsed.cells.empty() ? 0U : parsed.cells.size() - 1U;
            bool alternate_matches = false;
            bool mixed_separators = false;
            for (std::size_t candidate = 0U; candidate < kAutoDetectDelimiters.size(); ++candidate) {
                const auto alternate = kAutoDetectDelimiters[candidate];
                if (alternate == report.delimiter || parsed.separators[candidate] == 0U) {
                    continue;
                }
                if (parsed.separators[candidate] + 1U == expected_fields &&
                    selected_count + 1U != expected_fields) {
                    alternate_matches = true;
                }
                if (selected_count > 0U) {
                    mixed_separators = true;
                }
            }
            if (alternate_matches || mixed_separators) {
                row_has_delimiter_ambiguity = true;
                add_finding(report,
                            CsvFinding{CsvFindingKind::inconsistent_delimiter, CsvFindingSeverity::warning,
                                       parsed.start, parsed.content_end - parsed.start, row_number,
                                       parsed.line_start, parsed.line_end,
                                       alternate_matches
                                           ? "An alternate common delimiter may be used in this row; "
                                             "changing it would be ambiguous, so the row was preserved."
                                           : "This row contains more than one common unquoted delimiter; a "
                                             "replacement delimiter cannot be inferred safely."});
            }
        }

        const bool row_structurally_valid = parsed.structurally_valid;
        bool remove_row_bom = row_index == 0U && leading_bom && options.remove_utf8_bom_in_preview;
        const bool can_suggest_padding =
            missing_fields > 0U && missing_fields <= kMaximumPaddingSuggestionFields &&
            row_structurally_valid && report.valid_utf8 && !row_has_delimiter_ambiguity;
        if (remove_row_bom || can_suggest_padding) {
            const auto source_length = parsed.end - parsed.start;
            std::string candidate(input.substr(parsed.start, source_length));
            if (remove_row_bom && candidate.size() >= 3U) {
                candidate.erase(0U, 3U);
                suggestion_reason =
                    "Removes the leading UTF-8 BOM from this row; the source bytes are unchanged.";
            }
            if (can_suggest_padding) {
                const auto ending_length = parsed.ending_length;
                const auto insertion =
                    candidate.size() >= ending_length ? candidate.size() - ending_length : 0U;
                candidate.insert(insertion, missing_fields, report.delimiter);
                if (!suggestion_reason.empty()) {
                    suggestion_reason +=
                        " Also shows a candidate with " + std::to_string(missing_fields) +
                        " trailing empty field(s); review is required because the missing data is unknown.";
                } else {
                    suggestion_reason =
                        "Candidate only: appends " + std::to_string(missing_fields) +
                        " trailing empty field(s). Review is required because the missing data is unknown.";
                }
            }
            if (candidate.size() <= kCsvRepairMaximumCandidateBytes - candidate_bytes) {
                candidate_bytes += candidate.size();
                suggestion = std::move(candidate);
                ++report.candidate_count;
            }
        }

        const auto record_length = parsed.end - parsed.start;
        report.rows.push_back(CsvRowPreview{row_number, parsed.line_start, parsed.line_end, parsed.start,
                                            record_length, parsed.cells.size(), row_structurally_valid,
                                            parsed.embedded_newline_offset.has_value(),
                                            std::string(input.substr(parsed.start, record_length)),
                                            std::move(suggestion), std::move(suggestion_reason)});
        if (expected_fields == 0U && !parsed.cells.empty()) {
            expected_fields = parsed.cells.size();
        }
    }

    std::size_t line = 1U;
    std::size_t row_index = 0U;
    for (std::size_t offset = 0U; offset < input.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The CSV repair preview was cancelled."};
        }
        const auto value = input[offset];
        if (value == '\r' || value == '\n') {
            if (value == '\r' && offset + 1U < input.size() && input[offset + 1U] == '\n') {
                offset += 2U;
            } else {
                ++offset;
            }
            ++line;
            continue;
        }
        const auto length = valid_utf8_sequence_length(input, offset);
        if (length == 0U) {
            report.valid_utf8 = false;
            while (row_index + 1U < parsed_rows.size() && offset >= parsed_rows[row_index].end) {
                ++row_index;
            }
            const auto row_number = parsed_rows.empty() || offset < parsed_rows[row_index].start ||
                                            offset >= parsed_rows[row_index].end
                                        ? 0U
                                        : row_index + 1U;
            add_finding(report, CsvFinding{CsvFindingKind::invalid_utf8, CsvFindingSeverity::error, offset,
                                           1U, row_number, line, line,
                                           "An invalid UTF-8 byte sequence begins here. The bytes were "
                                           "preserved and no encoding conversion was attempted."});
            ++offset;
            continue;
        }
        offset += length;
    }

    for (auto& finding : report.findings) {
        if (finding.row_number != 0U || parsed_rows.empty()) {
            continue;
        }
        const auto row = std::lower_bound(
            parsed_rows.begin(), parsed_rows.end(), finding.byte_offset,
            [](const ParsedRow& candidate, std::size_t offset) { return candidate.end <= offset; });
        if (row != parsed_rows.end() && finding.byte_offset >= row->start && finding.byte_offset < row->end) {
            finding.row_number = static_cast<std::size_t>(std::distance(parsed_rows.begin(), row)) + 1U;
            finding.physical_line_start = row->line_start;
            finding.physical_line_end = row->line_end;
        }
    }

    std::stable_sort(report.findings.begin(), report.findings.end(),
                     [](const CsvFinding& left, const CsvFinding& right) {
                         if (left.byte_offset != right.byte_offset) {
                             return left.byte_offset < right.byte_offset;
                         }
                         if (left.row_number != right.row_number) {
                             return left.row_number < right.row_number;
                         }
                         return static_cast<int>(left.kind) < static_cast<int>(right.kind);
                     });
    return report;
}

std::string_view to_string(CsvFindingKind kind) noexcept {
    switch (kind) {
    case CsvFindingKind::utf8_bom:
        return "utf8_bom";
    case CsvFindingKind::unsupported_encoding_bom:
        return "unsupported_encoding_bom";
    case CsvFindingKind::suspicious_nul_byte:
        return "suspicious_nul_byte";
    case CsvFindingKind::invalid_utf8:
        return "invalid_utf8";
    case CsvFindingKind::delimiter_detection_ambiguous:
        return "delimiter_detection_ambiguous";
    case CsvFindingKind::broken_quoting:
        return "broken_quoting";
    case CsvFindingKind::malformed_header:
        return "malformed_header";
    case CsvFindingKind::inconsistent_delimiter:
        return "inconsistent_delimiter";
    case CsvFindingKind::incorrect_field_count:
        return "incorrect_field_count";
    case CsvFindingKind::embedded_newline:
        return "embedded_newline";
    }
    return "unknown";
}

std::string_view to_string(CsvFindingSeverity severity) noexcept {
    switch (severity) {
    case CsvFindingSeverity::information:
        return "information";
    case CsvFindingSeverity::warning:
        return "warning";
    case CsvFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
