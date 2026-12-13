// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/build_log_root_cause_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::desktop::BuildLogRootCauseFileReader;
using nudglet::desktop::BuildLogRootCauseWorkspaceReview;
using nudglet::desktop::analyze_build_log_root_cause_workspace;

std::string report_text(const nudglet::diagnostics::BuildLogReport& report) {
    std::string text;
    for (const auto& diagnostic : report.diagnostics) {
        text.append(nudglet::diagnostics::to_string(diagnostic.kind)).append(" ");
        text.append(nudglet::diagnostics::to_string(diagnostic.role)).append(" ");
        text.append(nudglet::diagnostics::to_string(diagnostic.tool)).append(" ");
        text.append(diagnostic.summary).append(" ");
        if (diagnostic.diagnostic_code) text.append(*diagnostic.diagnostic_code).append(" ");
        if (diagnostic.source_location) text.append(diagnostic.source_location->relative_path).append(" ");
    }
    for (const auto& candidate : report.root_cause_candidates) {
        text.append(candidate.explanation).append(" ");
        if (candidate.source_location) text.append(candidate.source_location->relative_path).append(" ");
    }
    return text;
}

TEST_CASE("Build log workspace analyzes pasted text without retaining raw secrets or paths") {
    const std::string pasted =
        "C:\\Users\\PrivateOwner\\SecretProject\\src\\main.cpp(19,4): error C1083: "
        "Cannot open include file: 'PrivateDependencyCanary': no such file or directory; "
        "Authorization=PrivateTokenCanary\n";
    const std::vector<std::filesystem::path> paths;
    std::size_t read_calls{};
    const BuildLogRootCauseFileReader reader = [&](const auto&, std::size_t, std::stop_token) {
        ++read_calls;
        return std::variant<std::string, OperationError>{std::string{}};
    };

    const auto result = analyze_build_log_root_cause_workspace(paths, pasted, reader);

    REQUIRE(result.report.has_value());
    CHECK_FALSE(result.error.has_value());
    CHECK(read_calls == 0U);
    REQUIRE(result.source_labels == std::vector<std::string>{"Pasted text"});
    CHECK(result.report->sources_inspected == 1U);
    const auto displayed = report_text(*result.report);
    CHECK(displayed.find("PrivateOwner") == std::string::npos);
    CHECK(displayed.find("SecretProject") == std::string::npos);
    CHECK(displayed.find("PrivateDependencyCanary") == std::string::npos);
    CHECK(displayed.find("PrivateTokenCanary") == std::string::npos);
}

TEST_CASE("Build log workspace reads selected logs and pasted text through a read-only seam") {
    const std::vector<std::filesystem::path> paths{
        std::filesystem::path{"C:\\Users\\PrivateOwner\\SecretProject\\private-build.log"}};
    const std::string local_bytes =
        "C:\\Users\\PrivateOwner\\SecretProject\\src\\one.cpp(8,2): error C1083: "
        "Cannot open include file: 'LocalDependencyCanary': no such file or directory\n";
    const std::string original_local_bytes = local_bytes;
    const std::string pasted = "src/two.cpp:11:3: error: unknown type name 'PrivateTypeCanary'\n";
    std::vector<std::filesystem::path> read_paths;
    const BuildLogRootCauseFileReader reader = [&](const auto& path, std::size_t maximum, std::stop_token) {
        read_paths.push_back(path);
        CHECK(maximum >= local_bytes.size());
        return std::variant<std::string, OperationError>{local_bytes};
    };

    const auto result = analyze_build_log_root_cause_workspace(paths, pasted, reader);

    REQUIRE(result.report.has_value());
    CHECK_FALSE(result.error.has_value());
    CHECK(read_paths == paths);
    CHECK(local_bytes == original_local_bytes);
    REQUIRE(result.source_labels == std::vector<std::string>{"Local log 1", "Pasted text"});
    CHECK(result.report->sources_inspected == 2U);
    const auto displayed = report_text(*result.report);
    CHECK(displayed.find("PrivateOwner") == std::string::npos);
    CHECK(displayed.find("SecretProject") == std::string::npos);
    CHECK(displayed.find("private-build.log") == std::string::npos);
    CHECK(displayed.find("LocalDependencyCanary") == std::string::npos);
    CHECK(displayed.find("PrivateTypeCanary") == std::string::npos);
}

TEST_CASE("Build log workspace gates empty and oversized requests before reading files") {
    const std::vector<std::filesystem::path> paths{std::filesystem::path{"private.log"}};
    std::size_t read_calls{};
    const BuildLogRootCauseFileReader reader = [&](const auto&, std::size_t, std::stop_token) {
        ++read_calls;
        return std::variant<std::string, OperationError>{std::string{"error: should not run\n"}};
    };

    const std::vector<std::filesystem::path> no_paths;
    const auto empty = analyze_build_log_root_cause_workspace(no_paths, {}, reader);
    REQUIRE(empty.error.has_value());
    CHECK(empty.error->code == OperationErrorCode::invalid_input);
    CHECK_FALSE(empty.report.has_value());

    std::string oversized(nudglet::diagnostics::BuildLogOptions{}.maximum_input_bytes + 1U, 'x');
    const auto too_large = analyze_build_log_root_cause_workspace(paths, oversized, reader);
    REQUIRE(too_large.error.has_value());
    CHECK(too_large.error->code == OperationErrorCode::invalid_input);
    CHECK_FALSE(too_large.report.has_value());
    CHECK(read_calls == 0U);
}

TEST_CASE("Build log workspace removes partial reports and sensitive reader errors") {
    const std::vector<std::filesystem::path> paths{
        std::filesystem::path{"C:\\Users\\PrivateOwner\\first.log"},
        std::filesystem::path{"C:\\Users\\PrivateOwner\\second-secret.log"}};
    std::size_t read_calls{};
    const BuildLogRootCauseFileReader reader = [&](const auto&, std::size_t, std::stop_token)
        -> std::variant<std::string, OperationError> {
        ++read_calls;
        if (read_calls == 1U) return std::string{"error: initial failure\n"};
        return OperationError{OperationErrorCode::io_error,
                              "C:\\Users\\PrivateOwner\\second-secret.log PrivateErrorCanary"};
    };

    const auto result = analyze_build_log_root_cause_workspace(paths, {}, reader);

    REQUIRE(result.error.has_value());
    CHECK(result.error->code == OperationErrorCode::io_error);
    CHECK(result.error->message.find("PrivateOwner") == std::string::npos);
    CHECK(result.error->message.find("PrivateErrorCanary") == std::string::npos);
    CHECK_FALSE(result.report.has_value());
    CHECK(result.source_labels.empty());
    CHECK(read_calls == 2U);
}

TEST_CASE("Build log workspace cancellation discards partial source data") {
    const std::vector<std::filesystem::path> paths{std::filesystem::path{"private.log"}};
    std::stop_source cancellation;
    bool reader_saw_token{};
    const BuildLogRootCauseFileReader reader = [&](const auto&, std::size_t, std::stop_token token) {
        reader_saw_token = true;
        CHECK_FALSE(token.stop_requested());
        cancellation.request_stop();
        return std::variant<std::string, OperationError>{
            std::string{"src/file.cpp:1: error: cancellation fixture\n"}};
    };

    const auto result = analyze_build_log_root_cause_workspace(
        paths, {}, reader, cancellation.get_token());

    CHECK(reader_saw_token);
    REQUIRE(result.error.has_value());
    CHECK(result.error->code == OperationErrorCode::cancelled);
    CHECK_FALSE(result.report.has_value());
    CHECK(result.source_labels.empty());
}

TEST_CASE("Build log workspace review invalidation clears reports and source labels") {
    BuildLogRootCauseWorkspaceReview review;
    nudglet::diagnostics::BuildLogReport report;
    report.sources_inspected = 1U;
    review.set(std::move(report), {"Local log 1"});
    REQUIRE(review.report().has_value());
    REQUIRE(review.source_labels().size() == 1U);

    // Pasted-text edits, file selection changes and Clear All all route through this invalidation.
    review.clear();

    CHECK_FALSE(review.report().has_value());
    CHECK(review.source_labels().empty());
}

TEST_CASE("Build log workspace explains diagnostic and candidate truncation") {
    nudglet::diagnostics::BuildLogReport report;
    report.oversized_lines_skipped = 2U;
    report.diagnostics_truncated = true;
    report.diagnostics_truncated_count = 13U;
    report.candidates_truncated = true;
    report.candidates_truncated_count = 7U;
    report.result_truncated = true;

    const auto text = nudglet::desktop::build_log_root_cause_workspace_coverage_summary(report);

    CHECK(text.find("2 line(s) exceeded 32 KiB") != std::string::npos);
    CHECK(text.find("Diagnostics truncated (additional lines omitted: 13)") != std::string::npos);
    CHECK(text.find("Candidates truncated (additional candidates omitted: 7)") != std::string::npos);
    CHECK(text.find("Report storage limit reached") != std::string::npos);
    CHECK(text.find("heuristic") != std::string::npos);
}

} // namespace
