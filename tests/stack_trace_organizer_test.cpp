// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/stack_trace_organizer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::organize_stack_traces;
using nudglet::diagnostics::StackTraceFindingKind;
using nudglet::diagnostics::StackTraceOrganizerOptions;
using nudglet::diagnostics::StackTraceOrganizerReport;

StackTraceOrganizerReport report_of(const OperationResult<StackTraceOrganizerReport>& result) {
    REQUIRE(std::holds_alternative<StackTraceOrganizerReport>(result));
    return std::get<StackTraceOrganizerReport>(result);
}

OperationError error_of(const OperationResult<StackTraceOrganizerReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const StackTraceOrganizerReport& report, StackTraceFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

std::string displayed_text(const StackTraceOrganizerReport& report) {
    std::string result;
    for (const auto& trace : report.reports) {
        for (const auto& exception : trace.exception_chain) {
            result += exception.type + " " + exception.message_preview + "\n";
        }
        for (const auto& frame : trace.frames) {
            result += frame.function + " " + frame.source_path + "\n";
        }
    }
    for (const auto& finding : report.findings)
        result += finding.explanation + "\n";
    for (const auto& location : report.common_source_locations)
        result += location.source_path + "\n";
    return result;
}

TEST_CASE("Stack trace organizer groups exact duplicates and links similar frame sequences") {
    constexpr std::string_view first =
        "Exception in thread \"main\" java.lang.IllegalStateException: failed\n"
        "    at app.Engine.execute(Engine.java:10)\n"
        "    at app.Router.route(Router.java:20)\n";
    constexpr std::string_view nearby =
        "Exception in thread \"main\" java.lang.IllegalStateException: failed\n"
        "    at app.Engine.execute(Engine.java:11)\n"
        "    at app.Router.route(Router.java:21)\n";
    const std::vector<std::string_view> input{first, first, nearby};
    const auto original_first = std::string(input[0]);
    const auto report = report_of(organize_stack_traces(input));

    CHECK(input[0] == original_first);
    CHECK(report.input_bytes == first.size() * 2U + nearby.size());
    REQUIRE(report.reports.size() == 3U);
    REQUIRE(report.identical_failure_groups.size() == 2U);
    CHECK(report.identical_failure_groups[0].report_indices == std::vector<std::size_t>{0U, 1U});
    CHECK(report.identical_failure_groups[0].exact_duplicate_count == 1U);
    CHECK(report.identical_failure_groups[1].report_indices == std::vector<std::size_t>{2U});
    REQUIRE(report.similar_trace_links.size() == 1U);
    CHECK(report.similar_trace_links[0].common_frame_prefix_count == 2U);
    CHECK(report.similar_trace_links[0].similarity_percent == 100U);
    REQUIRE(report.similar_trace_clusters.size() == 1U);
    CHECK(report.similar_trace_clusters[0].failure_group_ids == std::vector<std::size_t>{0U, 1U});
    REQUIRE(report.reports[0].frames.size() == 2U);
    CHECK(report.reports[0].frames[0].function == "app.Engine.execute");
    CHECK(report.reports[0].frames[0].source_path == "Engine.java");
    CHECK(report.reports[0].frames[0].line_number == 10U);
    CHECK(report.reports[0].exception_chain[0].type == "java.lang.IllegalStateException");
    CHECK(report.common_source_locations.size() == 2U);
    CHECK(report.common_source_locations[0].occurrence_count == 2U);
}

TEST_CASE("Stack trace organizer handles Python and .NET frames and preserves chained exceptions") {
    constexpr std::string_view python =
        "Traceback (most recent call last):\n"
        "  File \"/home/sam/project/worker.py\", line 41, in run\n"
        "  File \"/home/sam/project/store.py\", line 18, in load\n"
        "OSError: disk unavailable\n"
        "During handling of the above exception, another exception occurred:\n"
        "Traceback (most recent call last):\n"
        "  File \"/home/sam/project/worker.py\", line 45, in run\n"
        "RuntimeError: request failed\n";
    const std::vector<std::string_view> input{python};
    const auto report = report_of(organize_stack_traces(input));

    REQUIRE(report.reports[0].exception_chain.size() == 2U);
    CHECK(report.reports[0].exception_chain[0].type == "OSError");
    CHECK(report.reports[0].exception_chain[1].type == "RuntimeError");
    REQUIRE(report.reports[0].frames.size() == 3U);
    CHECK(report.reports[0].frames[0].source_path == "~/project/worker.py");
    CHECK(report.reports[0].frames[0].line_number == 41U);

    constexpr std::string_view dotnet =
        "System.InvalidOperationException: operation failed\n"
        "   at Example.Service.Run() in C:\\Users\\alex\\repo\\Service.cs:line 29\n";
    const std::vector<std::string_view> dotnet_input{dotnet};
    const auto dotnet_report = report_of(organize_stack_traces(dotnet_input));
    REQUIRE(dotnet_report.reports[0].frames.size() == 1U);
    CHECK(dotnet_report.reports[0].frames[0].function == "Example.Service.Run()");
    CHECK(dotnet_report.reports[0].frames[0].source_path == "C:/~/repo/Service.cs");
    CHECK(dotnet_report.reports[0].frames[0].line_number == 29U);
}

TEST_CASE("Stack trace organizer redacts credential values and never returns raw stack lines") {
    constexpr std::string_view trace =
        "Traceback (most recent call last):\n"
        "  File \"/home/alex/private.py\", line 12, in connect\n"
        "RuntimeError: Authorization: Bearer BearerCanary_9384; candidate GHP_secretCanary\n"
        "  at connect(api_key=FrameCanarySecret, {\"password\":\"JsonCanarySecret\"}) (client.js:9:2)\n";
    const std::vector<std::string_view> input{trace};
    const auto original = std::string(trace);
    const auto report = report_of(organize_stack_traces(input));
    const auto displayed = displayed_text(report);

    CHECK(input[0] == original);
    CHECK(displayed.find("BearerCanary_9384") == std::string::npos);
    CHECK(displayed.find("FrameCanarySecret") == std::string::npos);
    CHECK(displayed.find("JsonCanarySecret") == std::string::npos);
    CHECK(displayed.find("GHP_secretCanary") == std::string::npos);
    CHECK(displayed.find("/home/alex") == std::string::npos);
    CHECK(displayed.find("Authorization: [REDACTED]") != std::string::npos);
    CHECK(displayed.find("~/private.py") != std::string::npos);
}

TEST_CASE("Stack trace organizer parses Node and symbolized native frames") {
    constexpr std::string_view node = "TypeError: invalid input\n"
                                      "    at parse (/srv/app/parser.js:22:7)\n"
                                      "    at /srv/app/main.js:35:3\n";
    const std::vector<std::string_view> node_input{node};
    const auto node_report = report_of(organize_stack_traces(node_input));
    REQUIRE(node_report.reports[0].frames.size() == 2U);
    CHECK(node_report.reports[0].frames[0].function == "parse");
    CHECK(node_report.reports[0].frames[0].line_number == 22U);
    CHECK(node_report.reports[0].frames[0].column_number == 7U);
    CHECK(node_report.reports[0].frames[1].function == "<unknown>");

    constexpr std::string_view native = "#0  0x00001234 in Worker::run() at /opt/app/worker.cc:88\n"
                                        "#1  0x00005678 in main at /opt/app/main.cc:12\n";
    const std::vector<std::string_view> native_input{native};
    const auto native_report = report_of(organize_stack_traces(native_input));
    REQUIRE(native_report.reports[0].frames.size() == 2U);
    CHECK(native_report.reports[0].frames[0].function == "Worker::run()");
    CHECK(native_report.reports[0].frames[0].source_path == "/opt/app/worker.cc");
    CHECK(native_report.reports[0].frames[0].line_number == 88U);
}

TEST_CASE("Stack trace organizer groups unrecognized reports by exact content") {
    const std::vector<std::string_view> input{"plain diagnostic text", "different diagnostic text",
                                              "plain diagnostic text"};
    const auto report = report_of(organize_stack_traces(input));

    REQUIRE(report.identical_failure_groups.size() == 2U);
    CHECK(report.identical_failure_groups[0].report_indices == std::vector<std::size_t>{0U, 2U});
    CHECK(report.identical_failure_groups[0].exact_duplicate_count == 1U);
    CHECK(report.identical_failure_groups[1].report_indices == std::vector<std::size_t>{1U});
    CHECK(has_finding(report, StackTraceFindingKind::unrecognized_report));
}

TEST_CASE("Stack trace organizer reports malformed, invalid UTF-8, and bounded records safely") {
    const std::string invalid_utf8("TypeError: bad\n\xC0\xAF", 17U);
    std::string oversized_line(nudglet::diagnostics::kStackTraceOrganizerMaximumLineBytes + 1U, 'x');
    const std::vector<std::string_view> input{"", "no known trace syntax", invalid_utf8, oversized_line};
    const auto report = report_of(organize_stack_traces(input));

    CHECK(has_finding(report, StackTraceFindingKind::empty_report));
    CHECK(has_finding(report, StackTraceFindingKind::unrecognized_report));
    CHECK(has_finding(report, StackTraceFindingKind::invalid_utf8));
    CHECK(has_finding(report, StackTraceFindingKind::oversized_line));
    CHECK(report.reports[2].frames.empty());
    CHECK(report.reports[2].exception_chain.empty());
}

TEST_CASE("Stack trace organizer enforces input limits, options, and cancellation") {
    const std::vector<std::string_view> empty;
    CHECK(error_of(organize_stack_traces(empty)).code == OperationErrorCode::invalid_input);

    const std::string oversized(nudglet::diagnostics::kStackTraceOrganizerMaximumReportBytes + 1U, 'x');
    const std::vector<std::string_view> too_large{oversized};
    CHECK(error_of(organize_stack_traces(too_large)).code == OperationErrorCode::invalid_input);

    const std::vector<std::string_view> too_many_reports(
        nudglet::diagnostics::kStackTraceOrganizerMaximumReports + 1U, "");
    CHECK(error_of(organize_stack_traces(too_many_reports)).code == OperationErrorCode::invalid_input);

    std::vector<std::string> total_limit_inputs(
        9U, std::string(nudglet::diagnostics::kStackTraceOrganizerMaximumReportBytes, 'x'));
    std::vector<std::string_view> total_limit_views;
    for (const auto& input : total_limit_inputs)
        total_limit_views.emplace_back(input);
    CHECK(error_of(organize_stack_traces(total_limit_views)).code == OperationErrorCode::invalid_input);

    StackTraceOrganizerOptions invalid_options;
    invalid_options.minimum_similarity_percent = 101U;
    const std::vector<std::string_view> small{"Error: failed"};
    CHECK(error_of(organize_stack_traces(small, invalid_options)).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(organize_stack_traces(small, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Stack trace organizer bounds frame, exception, finding, and similarity output") {
    std::string many_frames;
    for (std::size_t index = 0U; index <= nudglet::diagnostics::kStackTraceOrganizerMaximumFramesPerReport;
         ++index) {
        many_frames += "    at Worker.run(Worker.java:" + std::to_string(index + 1U) + ")\n";
    }
    const std::vector<std::string_view> frame_input{many_frames};
    const auto frame_report = report_of(organize_stack_traces(frame_input));
    CHECK(frame_report.reports[0].frames.size() ==
          nudglet::diagnostics::kStackTraceOrganizerMaximumFramesPerReport);
    CHECK(frame_report.reports[0].frames_truncated);
    CHECK(has_finding(frame_report, StackTraceFindingKind::frame_limit));

    std::string many_exceptions;
    for (std::size_t index = 0U;
         index <= nudglet::diagnostics::kStackTraceOrganizerMaximumExceptionsPerReport; ++index) {
        many_exceptions += "RuntimeError: failure " + std::to_string(index) + "\n";
    }
    const std::vector<std::string_view> exception_input{many_exceptions};
    const auto exception_report = report_of(organize_stack_traces(exception_input));
    CHECK(exception_report.reports[0].exception_chain.size() ==
          nudglet::diagnostics::kStackTraceOrganizerMaximumExceptionsPerReport);
    CHECK(exception_report.reports[0].exceptions_truncated);
    CHECK(has_finding(exception_report, StackTraceFindingKind::exception_limit));

    std::vector<std::string> long_traces(8U);
    for (std::size_t report_index = 0U; report_index < long_traces.size(); ++report_index) {
        for (std::size_t frame_index = 0U; frame_index < 256U; ++frame_index) {
            long_traces[report_index] += "    at ";
            long_traces[report_index].append(600U, static_cast<char>('a' + report_index));
            long_traces[report_index] += "(Worker.java:" + std::to_string(frame_index + 1U) + ")\n";
        }
    }
    std::vector<std::string_view> long_views;
    for (const auto& trace : long_traces)
        long_views.emplace_back(trace);
    const auto findings_report = report_of(organize_stack_traces(long_views));
    CHECK(findings_report.findings.size() == nudglet::diagnostics::kStackTraceOrganizerMaximumFindings);
    CHECK(findings_report.findings_truncated);

    std::vector<std::string> similar_traces;
    std::vector<std::string_view> similar_views;
    similar_traces.reserve(128U);
    similar_views.reserve(128U);
    for (std::size_t index = 0U; index < 128U; ++index) {
        similar_traces.push_back("    at common.Entry(Entry.java:1)\n    at Worker" + std::to_string(index) +
                                 ".run(Worker.java:2)\n");
    }
    for (const auto& trace : similar_traces)
        similar_views.emplace_back(trace);
    StackTraceOrganizerOptions options;
    options.minimum_similarity_percent = 50U;
    options.minimum_common_frame_prefix = 1U;
    const auto similarity_report = report_of(organize_stack_traces(similar_views, options));
    CHECK(similarity_report.similar_trace_links.size() ==
          nudglet::diagnostics::kStackTraceOrganizerMaximumSimilarityLinks);
    CHECK(similarity_report.similarities_truncated);
    CHECK(similarity_report.similar_trace_links.front().first_failure_group_id == 0U);
    CHECK(similarity_report.similar_trace_links.front().second_failure_group_id == 1U);

    std::vector<std::string> location_traces;
    std::vector<std::string_view> location_views;
    location_traces.reserve(10U);
    location_views.reserve(10U);
    for (std::size_t group = 0U; group < 5U; ++group) {
        std::string trace;
        for (std::size_t location = 0U; location < 256U; ++location) {
            trace += "    at Worker.run(Source" + std::to_string(group) + "_" + std::to_string(location) +
                     ".java:1)\n";
        }
        location_traces.push_back(trace);
        location_traces.push_back(std::move(trace));
    }
    for (const auto& trace : location_traces)
        location_views.emplace_back(trace);
    const auto locations_report = report_of(organize_stack_traces(location_views));
    CHECK(locations_report.common_source_locations.size() ==
          nudglet::diagnostics::kStackTraceOrganizerMaximumCommonLocations);
    CHECK(locations_report.common_locations_truncated);
}

} // namespace
