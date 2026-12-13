// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/build_log_root_cause.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::BuildLogCandidateConfidence;
using nudglet::diagnostics::BuildLogDiagnosticKind;
using nudglet::diagnostics::BuildLogDiagnosticRole;
using nudglet::diagnostics::BuildLogInput;
using nudglet::diagnostics::BuildLogOptions;
using nudglet::diagnostics::BuildLogReport;
using nudglet::diagnostics::BuildLogTool;
using nudglet::diagnostics::extract_build_log_root_causes;

BuildLogReport report_of(const OperationResult<BuildLogReport>& result) {
    REQUIRE(std::holds_alternative<BuildLogReport>(result));
    return std::get<BuildLogReport>(result);
}

OperationError error_of(const OperationResult<BuildLogReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string all_report_text(const BuildLogReport& report) {
    std::string result;
    for (const auto& diagnostic : report.diagnostics) {
        result += diagnostic.summary;
        if (diagnostic.diagnostic_code.has_value()) {
            result += *diagnostic.diagnostic_code;
        }
        if (diagnostic.source_location.has_value()) {
            result += diagnostic.source_location->relative_path;
        }
    }
    for (const auto& candidate : report.root_cause_candidates) {
        result += candidate.explanation;
        if (candidate.source_location.has_value()) {
            result += candidate.source_location->relative_path;
        }
    }
    return result;
}

TEST_CASE("Build log root cause extractor finds missing dependencies and narrow cascades") {
    constexpr std::string_view log =
        "src/MissingThing.cpp:10:7: fatal error: private-header-canary.hpp: No such file or directory\n"
        "src/MissingThing.cpp:11:2: error: 'PrivateTypeCanary' does not name a type\n"
        "ninja: build stopped: subcommand failed.\n";
    const std::vector<BuildLogInput> inputs{{"private-build.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    CHECK(report.sources_inspected == 1U);
    CHECK(report.input_bytes == log.size());
    CHECK(report.log_lines_scanned == 3U);
    REQUIRE(report.first_error_diagnostic_index == 0U);
    REQUIRE(report.diagnostics.size() == 3U);
    REQUIRE(report.root_cause_candidates.size() == 1U);

    const auto& missing = report.diagnostics[0];
    CHECK(missing.kind == BuildLogDiagnosticKind::missing_dependency);
    CHECK(missing.role == BuildLogDiagnosticRole::root_cause_candidate);
    CHECK(missing.tool == BuildLogTool::unknown);
    CHECK(missing.source_index == 0U);
    CHECK(missing.log_line == 1U);
    REQUIRE(missing.source_location.has_value());
    CHECK(missing.source_location->relative_path == "src/MissingThing.cpp");
    CHECK(missing.source_location->line == 10U);
    CHECK(missing.source_location->column == 7U);

    const auto& cascade = report.diagnostics[1];
    CHECK(cascade.kind == BuildLogDiagnosticKind::compiler_error);
    CHECK(cascade.role == BuildLogDiagnosticRole::likely_cascade);
    CHECK(cascade.root_cause_candidate_id == 0U);
    const auto& stopped = report.diagnostics[2];
    CHECK(stopped.kind == BuildLogDiagnosticKind::build_system_error);
    CHECK(stopped.role == BuildLogDiagnosticRole::likely_cascade);
    CHECK(stopped.root_cause_candidate_id == 0U);

    const auto& candidate = report.root_cause_candidates[0];
    CHECK(candidate.kind == BuildLogDiagnosticKind::missing_dependency);
    CHECK(candidate.confidence == BuildLogCandidateConfidence::strong_signal);
    CHECK(candidate.first_log_line == 1U);
    CHECK(candidate.diagnostic_indices == std::vector<std::size_t>{0U, 1U, 2U});
    CHECK(candidate.explanation.find("explicit missing-file") != std::string::npos);
}

TEST_CASE("Build log root cause extractor recognizes MSVC diagnostics and warnings") {
    constexpr std::string_view log =
        "src\\Widget.cpp(2,1): warning C4996: private-warning-canary is deprecated\n"
        "src\\Widget.cpp(8,4): error C1083: Cannot open include file: 'private-header-canary.hpp': No such "
        "file or directory\n";
    const std::vector<BuildLogInput> inputs{{"build.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 2U);
    CHECK(report.diagnostics[0].kind == BuildLogDiagnosticKind::warning);
    CHECK(report.diagnostics[0].role == BuildLogDiagnosticRole::warning);
    CHECK(report.diagnostics[0].tool == BuildLogTool::msvc);
    CHECK(report.diagnostics[0].diagnostic_code == "C4996");
    CHECK_FALSE(report.first_error_diagnostic_index == 0U);
    CHECK(report.first_error_diagnostic_index == 1U);

    const auto& error = report.diagnostics[1];
    CHECK(error.kind == BuildLogDiagnosticKind::missing_dependency);
    CHECK(error.tool == BuildLogTool::msvc);
    CHECK(error.diagnostic_code == "C1083");
    REQUIRE(error.source_location.has_value());
    CHECK(error.source_location->relative_path == "src/Widget.cpp");
    CHECK(error.source_location->line == 8U);
    CHECK(error.source_location->column == 4U);
}

TEST_CASE("Build log root cause extractor classifies linker, compatibility, and configuration errors") {
    constexpr std::string_view linker = "/usr/bin/ld: undefined reference to `PrivateSymbolCanary'\n";
    constexpr std::string_view mismatch = "cc: error: unrecognized command-line option '-fprivate-canary'\n";
    constexpr std::string_view configuration =
        "CMake Error at CMakeLists.txt:15 (find_package): Could not find a package configuration file.\n";
    const std::vector<BuildLogInput> inputs{
        {"link.log", linker}, {"compiler.log", mismatch}, {"configure.log", configuration}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 3U);
    CHECK(report.diagnostics[0].kind == BuildLogDiagnosticKind::linker_failure);
    CHECK(report.diagnostics[0].tool == BuildLogTool::linker);
    CHECK(report.diagnostics[1].kind == BuildLogDiagnosticKind::compiler_mismatch);
    CHECK(report.diagnostics[1].tool == BuildLogTool::unknown);
    CHECK(report.diagnostics[1].root_cause_candidate_id == 1U);
    CHECK(report.diagnostics[2].kind == BuildLogDiagnosticKind::missing_dependency);
    CHECK(report.diagnostics[2].tool == BuildLogTool::cmake);
    REQUIRE(report.diagnostics[2].source_location.has_value());
    CHECK(report.diagnostics[2].source_location->relative_path == "CMakeLists.txt");
    CHECK(report.diagnostics[2].source_location->line == 15U);
    REQUIRE(report.root_cause_candidates.size() == 3U);
    CHECK(report.root_cause_candidates[1].confidence == BuildLogCandidateConfidence::strong_signal);
}

TEST_CASE("Build log root cause extractor associates rustc source arrows") {
    constexpr std::string_view log = "error[E0432]: unresolved import `private::secret_canary`\n"
                                     " --> src/CrateRoot.rs:6:9\n"
                                     "  |\n"
                                     "6 | use private::secret_canary;\n";
    const std::vector<BuildLogInput> inputs{{"rust-build.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 1U);
    const auto& diagnostic = report.diagnostics[0];
    CHECK(diagnostic.kind == BuildLogDiagnosticKind::compiler_error);
    CHECK(diagnostic.tool == BuildLogTool::rustc);
    CHECK(diagnostic.diagnostic_code == "E0432");
    REQUIRE(diagnostic.source_location.has_value());
    CHECK(diagnostic.source_location->relative_path == "src/CrateRoot.rs");
    CHECK(diagnostic.source_location->line == 6U);
    CHECK(diagnostic.source_location->column == 9U);
}

TEST_CASE(
    "Build log root cause extractor handles ANSI colors, case-preserving locations, and unknown formats") {
    constexpr std::string_view log =
        "\x1b[31mClAnG++: error: unsupported language standard '-std=private'\x1b[0m\n"
        "ERROR: proprietary tool failed with private-canary-value\n";
    const std::vector<BuildLogInput> inputs{{"mixed.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 2U);
    CHECK(report.diagnostics[0].kind == BuildLogDiagnosticKind::compiler_mismatch);
    CHECK(report.diagnostics[0].tool == BuildLogTool::clang);
    CHECK(report.diagnostics[1].kind == BuildLogDiagnosticKind::unclassified_error);
    CHECK(report.diagnostics[1].summary.find("proprietary") == std::string::npos);
}

TEST_CASE("Build log root cause extractor omits absolute paths and never returns raw log content") {
    constexpr std::string_view log =
        "C:\\Users\\Alice\\PrivateProject\\src\\Main.cpp(9,3): error C1083: "
        "Cannot open include file: 'Authorization=PrivateTokenCanary': No such file or directory\n";
    const std::vector<BuildLogInput> inputs{{"C:\\Users\\Alice\\private-build.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 1U);
    CHECK_FALSE(report.diagnostics[0].source_location.has_value());
    const std::string displayed = all_report_text(report);
    CHECK(displayed.find("Alice") == std::string::npos);
    CHECK(displayed.find("PrivateProject") == std::string::npos);
    CHECK(displayed.find("PrivateTokenCanary") == std::string::npos);
    CHECK(displayed.find("private-build.log") == std::string::npos);
    CHECK(displayed.find("Authorization") == std::string::npos);
}

TEST_CASE("Build log root cause extractor only groups same-source missing-header follow-ons") {
    constexpr std::string_view log = "src/one.cpp:1:2: fatal error: header.hpp: No such file or directory\n"
                                     "src/two.cpp:8:2: error: unknown type name 'Thing'\n";
    const std::vector<BuildLogInput> inputs{{"build.log", log}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 2U);
    CHECK(report.diagnostics[1].role == BuildLogDiagnosticRole::root_cause_candidate);
    CHECK_FALSE(report.diagnostics[1].root_cause_candidate_id == 0U);
    REQUIRE(report.root_cause_candidates.size() == 2U);
    CHECK(report.root_cause_candidates[0].diagnostic_indices == std::vector<std::size_t>{0U});
    CHECK(report.root_cause_candidates[1].diagnostic_indices == std::vector<std::size_t>{1U});
}

TEST_CASE("Build log root cause extractor does not connect cascades across input logs") {
    constexpr std::string_view missing =
        "src/shared.cpp:1:2: fatal error: dependency.hpp: No such file or directory\n";
    constexpr std::string_view follow_on = "src/shared.cpp:3:2: error: unknown type name 'Thing'\n";
    const std::vector<BuildLogInput> inputs{{"first.log", missing}, {"second.log", follow_on}};

    const auto report = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(report.diagnostics.size() == 2U);
    CHECK(report.diagnostics[0].source_index == 0U);
    CHECK(report.diagnostics[1].source_index == 1U);
    CHECK(report.diagnostics[1].role == BuildLogDiagnosticRole::root_cause_candidate);
    REQUIRE(report.root_cause_candidates.size() == 2U);
    CHECK(report.root_cause_candidates[0].diagnostic_indices == std::vector<std::size_t>{0U});
    CHECK(report.root_cause_candidates[1].diagnostic_indices == std::vector<std::size_t>{1U});
}

TEST_CASE("Build log root cause extractor is deterministic and retains source ordering") {
    constexpr std::string_view first = "a.cpp:4:2: error: first failure\n";
    constexpr std::string_view second = "b.cpp:7:2: error: second failure\n";
    const std::vector<BuildLogInput> inputs{{"z.log", first}, {"a.log", second}};

    const auto left = report_of(extract_build_log_root_causes(inputs));
    const auto right = report_of(extract_build_log_root_causes(inputs));
    REQUIRE(left.diagnostics.size() == right.diagnostics.size());
    REQUIRE(left.root_cause_candidates.size() == right.root_cause_candidates.size());
    CHECK(left.first_error_diagnostic_index == right.first_error_diagnostic_index);
    CHECK(left.diagnostics[0].source_index == 0U);
    CHECK(left.diagnostics[1].source_index == 1U);
    for (std::size_t index = 0U; index < left.diagnostics.size(); ++index) {
        CHECK(left.diagnostics[index].kind == right.diagnostics[index].kind);
        CHECK(left.diagnostics[index].source_index == right.diagnostics[index].source_index);
        CHECK(left.diagnostics[index].log_line == right.diagnostics[index].log_line);
        CHECK(left.diagnostics[index].source_location == right.diagnostics[index].source_location);
        CHECK(left.diagnostics[index].root_cause_candidate_id ==
              right.diagnostics[index].root_cause_candidate_id);
    }
}

TEST_CASE("Build log root cause extractor bounds inputs, lines, diagnostics, and serialized results") {
    const std::string logs = std::string(40U, 'x') + "\nfile.cpp:1: error: compiler failure\n"
                                                     "file.cpp:2: error: second failure\n";
    const std::vector<BuildLogInput> inputs{{"bounded.log", logs}};
    BuildLogOptions options;
    options.maximum_line_bytes = 36U;
    options.maximum_diagnostics = 1U;
    const auto report = report_of(extract_build_log_root_causes(inputs, options));
    CHECK(report.oversized_lines_skipped == 1U);
    CHECK(report.log_lines_scanned == 3U);
    REQUIRE(report.diagnostics.size() == 1U);
    CHECK(report.diagnostics[0].log_line == 2U);
    CHECK(report.diagnostics_truncated);
    CHECK(report.diagnostics_truncated_count == 1U);
    CHECK_FALSE(report.result_truncated);

    BuildLogOptions result_limited;
    result_limited.maximum_result_bytes = 500U;
    const std::vector<BuildLogInput> one_error{{"limited.log", "error: x\n"}};
    const auto limited = report_of(extract_build_log_root_causes(one_error, result_limited));
    CHECK(limited.result_bytes <= result_limited.maximum_result_bytes);
    CHECK(limited.candidates_truncated);
    CHECK(limited.result_truncated);

    BuildLogOptions too_large;
    too_large.maximum_line_bytes = nudglet::diagnostics::kBuildLogMaximumLineBytes + 1U;
    CHECK(error_of(extract_build_log_root_causes(one_error, too_large)).code ==
          OperationErrorCode::invalid_input);
    const std::vector<BuildLogInput> two_sources(2U);
    const BuildLogOptions one_source_only{1U, 8U << 20U, 32U << 10U, 5'000U, 2'000U, 2U << 20U};
    CHECK(error_of(extract_build_log_root_causes(two_sources, one_source_only)).code ==
          OperationErrorCode::invalid_input);
}

TEST_CASE("Build log root cause extractor handles empty and malformed byte-oriented input safely") {
    const std::vector<BuildLogInput> empty{{"empty.log", ""}};
    const auto empty_report = report_of(extract_build_log_root_causes(empty));
    CHECK(empty_report.sources_inspected == 1U);
    CHECK(empty_report.log_lines_scanned == 0U);
    CHECK(empty_report.diagnostics.empty());

    std::string malformed = "error: malformed private content ";
    malformed.push_back(static_cast<char>(0xFF));
    malformed += " private-canary\n";
    const std::vector<BuildLogInput> malformed_input{{"malformed.log", malformed}};
    const auto malformed_report = report_of(extract_build_log_root_causes(malformed_input));
    REQUIRE(malformed_report.diagnostics.size() == 1U);
    CHECK(malformed_report.diagnostics[0].kind == BuildLogDiagnosticKind::unclassified_error);
    CHECK(all_report_text(malformed_report).find("private-canary") == std::string::npos);
}

TEST_CASE("Build log root cause extractor honors cancellation before scanning") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const std::vector<BuildLogInput> inputs{{"build.log", "file.cpp:1: error: failure\n"}};
    const auto result = extract_build_log_root_causes(inputs, {}, cancellation.get_token());
    CHECK(std::holds_alternative<OperationError>(result));
    if (std::holds_alternative<OperationError>(result)) {
        CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
    }
}

TEST_CASE("Build log diagnostic enum conversions are stable") {
    CHECK(nudglet::diagnostics::to_string(BuildLogDiagnosticKind::missing_dependency) ==
          "missing_dependency");
    CHECK(nudglet::diagnostics::to_string(BuildLogTool::msvc) == "msvc");
    CHECK(nudglet::diagnostics::to_string(BuildLogDiagnosticRole::likely_cascade) == "likely_cascade");
    CHECK(nudglet::diagnostics::to_string(BuildLogCandidateConfidence::strong_signal) == "strong_signal");
}

} // namespace
