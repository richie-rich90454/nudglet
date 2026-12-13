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

inline constexpr std::size_t kCsvLocaleMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kCsvLocaleMaximumRows = 100'000;
inline constexpr std::size_t kCsvLocaleMaximumFieldsPerRow = 4'096;
inline constexpr std::size_t kCsvLocaleMaximumPolicies = 4'096;
inline constexpr std::size_t kCsvLocaleMaximumFindings = 10'000;
inline constexpr std::size_t kCsvLocaleMaximumPreviewBytes = 2U << 20U;

enum class CsvLocale {
    automatic,
    english_us,
    english_uk,
    german,
    french,
    spanish,
    italian,
    portuguese,
    dutch
};
enum class CsvColumnType { text, number, date, boolean, identifier };
enum class CsvDateOrder { automatic, day_month_year, month_day_year, year_month_day };
enum class CsvDateFormat {
    iso_8601,
    day_month_year_slash,
    month_day_year_slash,
    year_month_day_dash,
    day_month_year_dot
};
enum class CsvBooleanFormat { localized, lowercase_true_false, title_case_true_false, uppercase_true_false };

enum class CsvLocaleFindingKind {
    malformed_csv,
    delimiter_detection_ambiguous,
    ambiguous_number,
    invalid_number,
    ambiguous_date,
    invalid_date,
    identifier_preserved,
    unrecognized_boolean,
    embedded_newline,
    preview_limit
};

enum class CsvLocaleFindingSeverity { information, warning, error };

struct CsvColumnPolicy {
    // Column indexes are zero based. Columns without an explicit policy are preserved verbatim.
    std::size_t column_index{};
    CsvColumnType type{CsvColumnType::text};
    // automatic date order uses the source locale where possible and reports ambiguous dates.
    CsvDateOrder date_order{CsvDateOrder::automatic};
    // Numeric-looking identifiers (leading zeroes, long digit strings, or identifier headers) are
    // preserved unless the caller explicitly opts in for this column.
    bool allow_identifier_conversion{};
};

struct CsvLocaleNormalizerOptions {
    std::optional<char> delimiter;
    bool first_row_is_header{true};
    CsvLocale source_locale{CsvLocale::automatic};
    CsvLocale target_locale{CsvLocale::english_us};
    CsvDateFormat target_date_format{CsvDateFormat::iso_8601};
    CsvBooleanFormat boolean_format{CsvBooleanFormat::localized};
    std::vector<CsvColumnPolicy> columns;
};

struct CsvLocaleFinding {
    CsvLocaleFindingKind kind{CsvLocaleFindingKind::invalid_number};
    CsvLocaleFindingSeverity severity{CsvLocaleFindingSeverity::warning};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::size_t row_number{};
    std::size_t column_index{};
    std::string explanation;
};

struct CsvNormalizedCellPreview {
    std::size_t column_index{};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string original_value;
    std::optional<std::string> suggested_value;
};

struct CsvLocaleRowPreview {
    std::size_t row_number{};
    std::size_t physical_line_start{1};
    std::size_t physical_line_end{1};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    bool structurally_valid{true};
    std::string original_text;
    // Candidate edits are review only; the input and preview_text are never modified.
    std::optional<std::string> suggested_text;
    std::vector<CsvNormalizedCellPreview> cells;
};

struct CsvLocaleNormalizerReport {
    // Exact input copy; normalization candidates are kept only in row and cell previews.
    std::string preview_text;
    char delimiter{','};
    bool delimiter_was_detected{};
    bool delimiter_detection_ambiguous{};
    bool findings_truncated{};
    std::size_t input_bytes{};
    std::size_t candidate_count{};
    std::vector<CsvLocaleRowPreview> rows;
    std::vector<CsvLocaleFinding> findings;
};

// Creates bounded, deterministic, non-destructive normalization suggestions for explicitly
// selected columns. Identifier-like values and ambiguous number/date interpretations are never
// converted without an explicit policy that resolves the risk.
[[nodiscard]] OperationResult<CsvLocaleNormalizerReport>
normalize_csv_locale(std::string_view input, const CsvLocaleNormalizerOptions& options = {},
                     std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(CsvLocale value) noexcept;
[[nodiscard]] std::string_view to_string(CsvColumnType value) noexcept;
[[nodiscard]] std::string_view to_string(CsvDateOrder value) noexcept;
[[nodiscard]] std::string_view to_string(CsvDateFormat value) noexcept;
[[nodiscard]] std::string_view to_string(CsvBooleanFormat value) noexcept;
[[nodiscard]] std::string_view to_string(CsvLocaleFindingKind value) noexcept;
[[nodiscard]] std::string_view to_string(CsvLocaleFindingSeverity value) noexcept;

} // namespace nudglet::diagnostics
