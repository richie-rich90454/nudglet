// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/csv_locale_normalizer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::CsvColumnPolicy;
using nudglet::diagnostics::CsvColumnType;
using nudglet::diagnostics::CsvDateFormat;
using nudglet::diagnostics::CsvDateOrder;
using nudglet::diagnostics::CsvLocale;
using nudglet::diagnostics::CsvLocaleFindingKind;
using nudglet::diagnostics::CsvLocaleNormalizerOptions;
using nudglet::diagnostics::CsvLocaleNormalizerReport;
using nudglet::diagnostics::normalize_csv_locale;

[[nodiscard]] bool has_finding(const CsvLocaleNormalizerReport& report, CsvLocaleFindingKind kind,
                               std::size_t row = 0U, std::size_t column = 0U) {
    return std::any_of(report.findings.begin(), report.findings.end(), [&](const auto& finding) {
        return finding.kind == kind && (row == 0U || finding.row_number == row) &&
               (column == 0U || finding.column_index == column);
    });
}

TEST_CASE("CSV locale normalization formats localized decimal and grouping separators") {
    const std::string input = "id;amount\r\nA1;1.234,50\r\nB2;12,00\r\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::german;
    options.target_locale = CsvLocale::english_us;
    options.columns.push_back(CsvColumnPolicy{1U, CsvColumnType::number});

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    CHECK(report.preview_text == input);
    CHECK(report.delimiter == ';');
    REQUIRE(report.rows.size() == 3U);
    CHECK_FALSE(report.rows[0].suggested_text.has_value());
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "A1;1,234.50\r\n");
    CHECK(*report.rows[2].suggested_text == "B2;12.00\r\n");
    CHECK(report.candidate_count == 2U);
    CHECK(report.rows[1].cells[1].original_value == "1.234,50");
    CHECK(report.rows[1].cells[1].suggested_value == "1,234.50");
}

TEST_CASE("CSV locale normalization reports separator ambiguity without suggesting a number") {
    const std::string input = "amount\n1,234\n";
    CsvLocaleNormalizerOptions options;
    options.delimiter = ';';
    options.columns.push_back(CsvColumnPolicy{0U, CsvColumnType::number});

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    CHECK(has_finding(report, CsvLocaleFindingKind::ambiguous_number, 2U, 0U));
    CHECK_FALSE(report.rows[1].suggested_text.has_value());
    CHECK_FALSE(report.rows[1].cells[0].suggested_value.has_value());
}

TEST_CASE("CSV locale normalization preserves identifier-like values unless explicitly allowed") {
    const std::string input = "customer_id,code,quantity\n000123,000045,0001234\n";
    CsvLocaleNormalizerOptions options;
    options.columns = {{0U, CsvColumnType::number},
                       {1U, CsvColumnType::number},
                       {2U, CsvColumnType::number, CsvDateOrder::automatic, true}};

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    CHECK(has_finding(report, CsvLocaleFindingKind::identifier_preserved, 2U, 0U));
    CHECK(has_finding(report, CsvLocaleFindingKind::identifier_preserved, 2U, 1U));
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "000123,000045,\"1,234\"\n");
    CHECK(report.rows[1].cells[0].suggested_value == std::nullopt);
    CHECK(report.rows[1].cells[1].suggested_value == std::nullopt);
    CHECK(report.rows[1].cells[2].suggested_value == "1,234");
}

TEST_CASE("CSV locale normalization reports ambiguous dates and applies an explicit column date order") {
    const std::string input = "date\n01/02/2024\n13/02/2024\n";
    CsvLocaleNormalizerOptions options;
    options.columns.push_back(CsvColumnPolicy{0U, CsvColumnType::date});

    const auto ambiguous_result = normalize_csv_locale(input, options);
    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(ambiguous_result));
    const auto& ambiguous = std::get<CsvLocaleNormalizerReport>(ambiguous_result);
    CHECK(has_finding(ambiguous, CsvLocaleFindingKind::ambiguous_date, 2U, 0U));
    CHECK_FALSE(ambiguous.rows[1].suggested_text.has_value());
    REQUIRE(ambiguous.rows[2].suggested_text.has_value());
    CHECK(*ambiguous.rows[2].suggested_text == "2024-02-13\n");

    options.columns[0].date_order = CsvDateOrder::day_month_year;
    const auto explicit_result = normalize_csv_locale(input, options);
    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(explicit_result));
    const auto& explicit_report = std::get<CsvLocaleNormalizerReport>(explicit_result);
    REQUIRE(explicit_report.rows[1].suggested_text.has_value());
    CHECK(*explicit_report.rows[1].suggested_text == "2024-02-01\n");
}

TEST_CASE("CSV locale normalization validates calendar dates and supports explicit output formats") {
    const std::string input = "date\n29.02.2024\n29.02.2023\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::german;
    options.target_date_format = CsvDateFormat::day_month_year_slash;
    options.columns.push_back(CsvColumnPolicy{0U, CsvColumnType::date});

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "29/02/2024\n");
    CHECK(has_finding(report, CsvLocaleFindingKind::invalid_date, 3U, 0U));
    CHECK_FALSE(report.rows[2].suggested_text.has_value());
}

TEST_CASE("CSV locale normalization translates locale-specific boolean tokens") {
    const std::string input = "active;verified\nja;nein\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::german;
    options.target_locale = CsvLocale::french;
    options.columns = {{0U, CsvColumnType::boolean}, {1U, CsvColumnType::boolean}};

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "vrai;faux\n");
}

TEST_CASE("CSV locale normalization case folds accented Spanish and Portuguese boolean tokens") {
    const std::string input = "enabled;disabled\nSÍ;NÃO\n";
    CsvLocaleNormalizerOptions options;
    options.columns = {{0U, CsvColumnType::boolean}, {1U, CsvColumnType::boolean}};

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "true;false\n");
}

TEST_CASE("CSV locale normalization formats French grouping and preserves blank numeric fields") {
    const std::string input = "total;count\n1234,56;1234567\n;\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::french;
    options.target_locale = CsvLocale::french;
    options.columns = {{0U, CsvColumnType::number}, {1U, CsvColumnType::number}};

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "1\xE2\x80\xAF"
                                            "234,56;1\xE2\x80\xAF"
                                            "234\xE2\x80\xAF"
                                            "567\n");
    CHECK_FALSE(report.rows[2].suggested_text.has_value());
    CHECK_FALSE(has_finding(report, CsvLocaleFindingKind::invalid_number, 3U));
}

TEST_CASE("CSV locale normalization accepts French space grouping and rejects malformed groups") {
    const std::string input = "amount\n1 234 567,89\n1 23,45\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::french;
    // French decimal commas cannot double as the CSV field separator here.
    options.delimiter = ';';
    options.columns = {{0U, CsvColumnType::number}};

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "1,234,567.89\n");
    CHECK_FALSE(report.rows[2].suggested_text.has_value());
    CHECK(has_finding(report, CsvLocaleFindingKind::invalid_number, 3U, 0U));
}

TEST_CASE("CSV locale normalization keeps quoted newlines and escaped quotes structurally intact") {
    const std::string input = "id;amount;note\nA1;1,50;\"first line\nsecond \"\"quoted\"\" line\"\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::german;
    options.target_locale = CsvLocale::english_us;
    options.columns.push_back(CsvColumnPolicy{1U, CsvColumnType::number});

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows.size() == 2U);
    CHECK(report.rows[1].physical_line_start == 2U);
    CHECK(report.rows[1].physical_line_end == 3U);
    CHECK(report.rows[1].original_text == "A1;1,50;\"first line\nsecond \"\"quoted\"\" line\"\n");
    REQUIRE(report.rows[1].suggested_text.has_value());
    CHECK(*report.rows[1].suggested_text == "A1;1.50;\"first line\nsecond \"\"quoted\"\" line\"\n");
    CHECK(has_finding(report, CsvLocaleFindingKind::embedded_newline, 2U));
}

TEST_CASE("CSV locale normalization leaves malformed rows untouched") {
    const std::string input = "amount\n\"1,50\n";
    CsvLocaleNormalizerOptions options;
    options.source_locale = CsvLocale::german;
    options.columns.push_back(CsvColumnPolicy{0U, CsvColumnType::number});

    const auto result = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(result));
    const auto& report = std::get<CsvLocaleNormalizerReport>(result);
    REQUIRE(report.rows.size() == 2U);
    CHECK_FALSE(report.rows[1].structurally_valid);
    CHECK_FALSE(report.rows[1].suggested_text.has_value());
    CHECK(has_finding(report, CsvLocaleFindingKind::malformed_csv, 2U));
}

TEST_CASE("CSV locale normalization preserves original bytes and produces deterministic findings") {
    std::string input = "amount\r\n1,234\r\n";
    const auto original = input;
    CsvLocaleNormalizerOptions options;
    options.delimiter = ';';
    options.columns.push_back(CsvColumnPolicy{0U, CsvColumnType::number});

    const auto first = normalize_csv_locale(input, options);
    const auto second = normalize_csv_locale(input, options);

    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(first));
    REQUIRE(std::holds_alternative<CsvLocaleNormalizerReport>(second));
    CHECK(input == original);
    const auto& left = std::get<CsvLocaleNormalizerReport>(first);
    const auto& right = std::get<CsvLocaleNormalizerReport>(second);
    CHECK(left.preview_text == original);
    REQUIRE(left.findings.size() == right.findings.size());
    REQUIRE(left.rows.size() == right.rows.size());
    for (std::size_t index = 0U; index < left.findings.size(); ++index) {
        CHECK(left.findings[index].kind == right.findings[index].kind);
        CHECK(left.findings[index].byte_offset == right.findings[index].byte_offset);
        CHECK(left.findings[index].row_number == right.findings[index].row_number);
        CHECK(left.findings[index].column_index == right.findings[index].column_index);
        CHECK(left.findings[index].explanation == right.findings[index].explanation);
    }
    CHECK(left.rows[1].suggested_text == right.rows[1].suggested_text);
}

TEST_CASE("CSV locale normalization validates inputs, policies, limits, and cancellation") {
    const std::string oversized(nudglet::diagnostics::kCsvLocaleMaximumInputBytes + 1U, 'x');
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale(oversized)));

    CsvLocaleNormalizerOptions duplicate_policy;
    duplicate_policy.columns = {{1U, CsvColumnType::number}, {1U, CsvColumnType::date}};
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale("a,b\nx,y\n", duplicate_policy)));

    CsvLocaleNormalizerOptions out_of_range_policy;
    out_of_range_policy.columns.push_back(CsvColumnPolicy{2U, CsvColumnType::number});
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale("a,b\nx,y\n", out_of_range_policy)));

    CsvLocaleNormalizerOptions invalid_delimiter;
    invalid_delimiter.delimiter = '"';
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale("a,b\n", invalid_delimiter)));

    CsvLocaleNormalizerOptions invalid_target;
    invalid_target.target_locale = CsvLocale::automatic;
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale("a\n", invalid_target)));

    std::string invalid_utf8{"a\n", 2U};
    invalid_utf8.push_back(static_cast<char>(0xFF));
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale(invalid_utf8)));

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = normalize_csv_locale("a\nb\n", {}, stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);

    std::string too_many_fields(nudglet::diagnostics::kCsvLocaleMaximumFieldsPerRow, ',');
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale(too_many_fields)));

    std::string too_many_rows;
    for (std::size_t row = 0U; row <= nudglet::diagnostics::kCsvLocaleMaximumRows; ++row) {
        too_many_rows.push_back('\n');
    }
    CHECK(std::holds_alternative<OperationError>(normalize_csv_locale(too_many_rows)));
}

} // namespace
