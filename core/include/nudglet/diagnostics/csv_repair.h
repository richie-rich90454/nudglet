// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kCsvRepairMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kCsvRepairMaximumRows = 100'000;
inline constexpr std::size_t kCsvRepairMaximumFieldsPerRow = 4'096;
inline constexpr std::size_t kCsvRepairMaximumFindings = 10'000;
inline constexpr std::size_t kCsvRepairMaximumCandidateBytes = 1U << 20U;

enum class CsvFindingKind {
    utf8_bom,
    unsupported_encoding_bom,
    suspicious_nul_byte,
    invalid_utf8,
    delimiter_detection_ambiguous,
    broken_quoting,
    malformed_header,
    inconsistent_delimiter,
    incorrect_field_count,
    embedded_newline
};

enum class CsvFindingSeverity { information, warning, error };

struct CsvFinding {
    CsvFindingKind kind{CsvFindingKind::incorrect_field_count};
    CsvFindingSeverity severity{CsvFindingSeverity::warning};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    // Row numbers count logical CSV records. Zero means that the encoding prevents safe row parsing.
    std::size_t row_number{};
    std::size_t physical_line_start{1};
    std::size_t physical_line_end{1};
    std::string explanation;
};

struct CsvRowPreview {
    std::size_t row_number{};
    std::size_t physical_line_start{1};
    std::size_t physical_line_end{1};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::size_t field_count{};
    bool structurally_valid{true};
    bool contains_embedded_newline{};
    // Exact source bytes for this logical record, including its original line ending.
    std::string original_text;
    // A review-only candidate. It is never applied to preview_text or to the caller's input.
    std::optional<std::string> suggested_text;
    std::string suggestion_reason;
};

struct CsvRepairOptions {
    // Unset selects among comma, semicolon, tab, and pipe using the first logical record.
    std::optional<char> delimiter;
    bool first_row_is_header{true};
    bool remove_utf8_bom_in_preview{true};
    bool report_valid_embedded_newlines{true};
};

struct CsvRepairReport {
    // This is the input byte-for-byte except for an optional leading UTF-8 BOM removal.
    // Row-level candidate edits are intentionally not applied here.
    std::string preview_text;
    char delimiter{','};
    bool delimiter_was_detected{};
    bool delimiter_detection_ambiguous{};
    bool valid_utf8{true};
    bool parsing_skipped{};
    bool findings_truncated{};
    std::size_t input_bytes{};
    std::size_t preview_bytes{};
    std::size_t candidate_count{};
    std::vector<CsvRowPreview> rows;
    std::vector<CsvFinding> findings;
};

// Diagnoses bounded UTF-8 CSV input and returns a non-destructive preview. The function never
// modifies input or writes files. It does not guess how to resolve broken quoting or missing data.
[[nodiscard]] OperationResult<CsvRepairReport>
repair_csv(std::string_view input, const CsvRepairOptions& options = {}, std::stop_token cancellation = {});
[[nodiscard]] std::string_view to_string(CsvFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(CsvFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
