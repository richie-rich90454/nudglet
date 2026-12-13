// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/regex_workbench.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::escape_regex_literal;
using nudglet::diagnostics::RegexByteRange;
using nudglet::diagnostics::RegexCaptureState;
using nudglet::diagnostics::RegexPerformanceWarningKind;
using nudglet::diagnostics::RegexWorkbenchOptions;
using nudglet::diagnostics::RegexWorkbenchReport;
using nudglet::diagnostics::run_regex_workbench;

RegexWorkbenchReport report_of(const OperationResult<RegexWorkbenchReport>& result) {
    REQUIRE(std::holds_alternative<RegexWorkbenchReport>(result));
    return std::get<RegexWorkbenchReport>(result);
}

OperationError error_of(const OperationResult<RegexWorkbenchReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_warning(const RegexWorkbenchReport& report, RegexPerformanceWarningKind kind) {
    return std::any_of(report.performance_warnings.begin(), report.performance_warnings.end(),
                       [kind](const auto& warning) { return warning.kind == kind; });
}

TEST_CASE("Regex Workbench returns deterministic match highlights and capture byte ranges") {
    const std::string source = "Name: Ada\nName: Lin\n";
    const auto original = source;
    const auto first = run_regex_workbench(source, R"(Name: (\w+))");
    const auto second = run_regex_workbench(source, R"(Name: (\w+))");
    const auto& report = report_of(first);
    const auto& repeated = report_of(second);

    REQUIRE(report.pattern_valid);
    CHECK(source == original);
    CHECK(report.input_bytes == source.size());
    CHECK(report.match_count == 2U);
    CHECK_FALSE(report.match_count_is_lower_bound);
    REQUIRE(report.matches.size() == 2U);
    REQUIRE(report.highlight_spans.size() == 2U);
    CHECK((report.matches[0].full_match == RegexByteRange{0U, 9U}));
    CHECK((report.matches[1].full_match == RegexByteRange{10U, 9U}));
    CHECK(report.highlight_spans[0].range == report.matches[0].full_match);
    REQUIRE(report.matches[0].captures.size() == 1U);
    REQUIRE(report.matches[1].captures.size() == 1U);
    CHECK(report.matches[0].captures[0].state == RegexCaptureState::matched);
    REQUIRE(report.matches[0].captures[0].range.has_value());
    CHECK((*report.matches[0].captures[0].range == RegexByteRange{6U, 3U}));
    REQUIRE(report.matches[1].captures[0].range.has_value());
    CHECK((*report.matches[1].captures[0].range == RegexByteRange{16U, 3U}));
    CHECK(repeated.match_count == report.match_count);
    CHECK(repeated.matches[0].full_match == report.matches[0].full_match);
    CHECK(repeated.matches[0].captures[0].range == report.matches[0].captures[0].range);
}

TEST_CASE("Regex Workbench previews replacements without changing source bytes") {
    const std::string source = "a=12\nb=7\n";
    const auto original = source;
    const auto result = run_regex_workbench(source, R"(=(\d+))", R"([\1])");
    const auto& report = report_of(result);

    REQUIRE(report.pattern_valid);
    REQUIRE(report.replacement_valid.has_value());
    CHECK(*report.replacement_valid);
    CHECK(report.match_count == 2U);
    REQUIRE(report.replacement_preview.has_value());
    CHECK(*report.replacement_preview == "a[12]\nb[7]\n");
    CHECK(source == original);
}

TEST_CASE("Regex Workbench records unmatched captures explicitly") {
    const auto& report = report_of(run_regex_workbench("b", R"((a)?b)"));

    REQUIRE(report.pattern_valid);
    REQUIRE(report.matches.size() == 1U);
    REQUIRE(report.matches[0].captures.size() == 1U);
    CHECK(report.matches[0].captures[0].group_number == 1U);
    CHECK(report.matches[0].captures[0].state == RegexCaptureState::unmatched);
    CHECK_FALSE(report.matches[0].captures[0].range.has_value());
}

TEST_CASE("Regex Workbench reports unsupported RE2 syntax without echoing the pattern") {
    SECTION("Lookaround is safely rejected") {
        const auto& report = report_of(run_regex_workbench("secret", R"((?=secret))"));
        CHECK_FALSE(report.pattern_valid);
        REQUIRE(report.pattern_error.has_value());
        CHECK(report.pattern_error->find("secret") == std::string::npos);
        CHECK(report.matches.empty());
    }

    SECTION("Backreferences are safely rejected") {
        const auto& report = report_of(run_regex_workbench("aa", R"((a)\1)"));
        CHECK_FALSE(report.pattern_valid);
        REQUIRE(report.pattern_error.has_value());
        CHECK(report.pattern_error->find(R"(\1)") == std::string::npos);
    }
}

TEST_CASE("Regex Workbench keeps valid matches when replacement syntax is invalid") {
    const auto& report = report_of(run_regex_workbench("x=3", R"(=(\d))", R"(\2)"));

    REQUIRE(report.pattern_valid);
    CHECK(report.match_count == 1U);
    REQUIRE(report.replacement_valid.has_value());
    CHECK_FALSE(*report.replacement_valid);
    REQUIRE(report.replacement_error.has_value());
    CHECK_FALSE(report.replacement_preview.has_value());
}

TEST_CASE("Regex Workbench escape assistance quotes literal regex metacharacters") {
    const std::string literal = R"(a+b.(x)\)";
    const auto escaped = escape_regex_literal(literal);
    REQUIRE(std::holds_alternative<std::string>(escaped));
    const auto& pattern = std::get<std::string>(escaped);
    CHECK(pattern != literal);

    const std::string source = literal + " aabx";
    const auto& report = report_of(run_regex_workbench(source, pattern));
    REQUIRE(report.pattern_valid);
    REQUIRE(report.matches.size() == 1U);
    CHECK((report.matches[0].full_match == RegexByteRange{0U, literal.size()}));
}

TEST_CASE("Regex Workbench honors case and dot-newline settings") {
    const auto default_report = report_of(run_regex_workbench("A\nB", "a.b"));
    CHECK(default_report.match_count == 0U);

    RegexWorkbenchOptions options;
    options.case_sensitive = false;
    options.dot_matches_newline = true;
    const auto& configured = report_of(run_regex_workbench("A\nB", "a.b", std::nullopt, options));
    REQUIRE(configured.matches.size() == 1U);
    CHECK((configured.matches[0].full_match == RegexByteRange{0U, 3U}));
}

TEST_CASE("Regex Workbench advances zero-width matches on UTF-8 boundaries") {
    const std::string source = "éX";
    const auto original = source;
    const auto& report = report_of(run_regex_workbench(source, "(?:)", "|"));

    REQUIRE(report.pattern_valid);
    CHECK(report.match_count == 3U);
    REQUIRE(report.matches.size() == 3U);
    CHECK((report.matches[0].full_match == RegexByteRange{0U, 0U}));
    CHECK((report.matches[1].full_match == RegexByteRange{2U, 0U}));
    CHECK((report.matches[2].full_match == RegexByteRange{3U, 0U}));
    REQUIRE(report.replacement_preview.has_value());
    CHECK(*report.replacement_preview == "|é|X|");
    CHECK(source == original);
}

TEST_CASE("Regex Workbench validates UTF-8 and input bounds before matching") {
    SECTION("Invalid source encoding is rejected at its byte offset") {
        const std::string source{"a\xC0\xAF", 3U};
        const auto& error = error_of(run_regex_workbench(source, "."));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("byte 1") != std::string::npos);
    }

    SECTION("Invalid pattern encoding is rejected") {
        const std::string pattern{"\xED\xA0\x80", 3U};
        const auto& error = error_of(run_regex_workbench("text", pattern));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("pattern") != std::string::npos);
    }

    SECTION("Invalid replacement encoding is rejected") {
        const std::string replacement{"\xF4\x90\x80\x80", 4U};
        const auto& error = error_of(run_regex_workbench("x", "x", replacement));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("Replacement") != std::string::npos);
    }

    SECTION("Oversized source, pattern, and replacement are rejected") {
        const std::string long_source(nudglet::diagnostics::kRegexWorkbenchMaximumInputBytes + 1U, 'x');
        CHECK(error_of(run_regex_workbench(long_source, "x")).code == OperationErrorCode::invalid_input);

        const std::string long_pattern(nudglet::diagnostics::kRegexWorkbenchMaximumPatternBytes + 1U, 'x');
        CHECK(error_of(run_regex_workbench("x", long_pattern)).code == OperationErrorCode::invalid_input);

        const std::string long_replacement(nudglet::diagnostics::kRegexWorkbenchMaximumReplacementBytes + 1U,
                                           'x');
        CHECK(error_of(run_regex_workbench("x", "x", long_replacement)).code ==
              OperationErrorCode::invalid_input);
    }

    SECTION("Capture group count and per-call match limit are bounded") {
        std::string too_many_groups;
        for (std::size_t index = 0U; index < nudglet::diagnostics::kRegexWorkbenchMaximumCaptureGroups + 1U;
             ++index) {
            too_many_groups += "(x)";
        }
        CHECK(error_of(run_regex_workbench("x", too_many_groups)).code == OperationErrorCode::invalid_input);

        RegexWorkbenchOptions options;
        options.maximum_matches = 0U;
        CHECK(error_of(run_regex_workbench("x", "x", std::nullopt, options)).code ==
              OperationErrorCode::invalid_input);
    }
}

TEST_CASE("Regex Workbench reports a lower-bound match count at the storage cap") {
    RegexWorkbenchOptions options;
    options.maximum_matches = 2U;
    const auto& report = report_of(run_regex_workbench("x x x", "x", "y", options));

    REQUIRE(report.pattern_valid);
    CHECK(report.matches.size() == 2U);
    CHECK(report.highlight_spans.size() == 2U);
    CHECK(report.match_count == 3U);
    CHECK(report.match_count_is_lower_bound);
    CHECK_FALSE(report.replacement_preview.has_value());
    CHECK(has_warning(report, RegexPerformanceWarningKind::match_limit_reached));
}

TEST_CASE("Regex Workbench omits a replacement preview that exceeds its output bound") {
    const std::string source(200U, 'x');
    const std::string replacement(nudglet::diagnostics::kRegexWorkbenchMaximumReplacementBytes, 'r');
    RegexWorkbenchOptions options;
    options.maximum_matches = 200U;
    const auto& report = report_of(run_regex_workbench(source, "x", replacement, options));

    CHECK(report.match_count == source.size());
    CHECK_FALSE(report.replacement_preview.has_value());
    REQUIRE(report.replacement_preview_omitted_reason.has_value());
    CHECK(has_warning(report, RegexPerformanceWarningKind::replacement_preview_limit_reached));
}

TEST_CASE("Regex Workbench explains large patterns and remains cancellable") {
    SECTION("Large patterns receive an advisory without changing matching behavior") {
        const std::string pattern(nudglet::diagnostics::kRegexWorkbenchPerformanceWarningPatternBytes, 'x');
        const auto& report = report_of(run_regex_workbench("", pattern));
        REQUIRE(report.pattern_valid);
        CHECK(has_warning(report, RegexPerformanceWarningKind::large_pattern));
    }

    SECTION("Large pattern-input estimates receive a separate advisory") {
        const std::string pattern(nudglet::diagnostics::kRegexWorkbenchMaximumPatternBytes, 'z');
        const std::string source(16'385U, 'x');
        const auto& report = report_of(run_regex_workbench(source, pattern));
        REQUIRE(report.pattern_valid);
        CHECK(has_warning(report, RegexPerformanceWarningKind::pattern_input_work_estimate));
    }

    SECTION("Pre-cancelled calls return the standard cancellation error") {
        std::stop_source cancellation;
        cancellation.request_stop();
        const auto& error =
            error_of(run_regex_workbench("text", ".", std::nullopt, {}, cancellation.get_token()));
        CHECK(error.code == OperationErrorCode::cancelled);
    }
}

TEST_CASE("Regex escaping enforces bounds and cancellation") {
    const std::string oversized(nudglet::diagnostics::kRegexWorkbenchMaximumEscapeInputBytes + 1U, 'x');
    const auto too_large = escape_regex_literal(oversized);
    REQUIRE(std::holds_alternative<OperationError>(too_large));
    CHECK(std::get<OperationError>(too_large).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = escape_regex_literal("text", cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}

} // namespace
