// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/har_timeline_explorer.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::HarTimelineOptions;
using nudglet::diagnostics::HarTimelineReport;
using nudglet::diagnostics::HarTimelineResourceType;
using nudglet::diagnostics::HarTimelineTimingPhase;
using nudglet::diagnostics::analyze_har_timeline;

[[nodiscard]] std::int64_t expected_epoch_milliseconds(int year, unsigned month, unsigned day,
                                                       int hour, int minute, int second,
                                                       int millisecond = 0) {
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month},
                                           std::chrono::day{day}};
    const auto days = std::chrono::sys_days{date}.time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(days).count() +
           static_cast<std::int64_t>(hour * 3'600 + minute * 60 + second) * 1'000LL + millisecond;
}

[[nodiscard]] std::string make_entry(std::string_view url, std::string_view started_at, int status,
                                     std::string_view duration, std::string_view timings,
                                     std::string_view mime, std::string_view headers_size,
                                     std::string_view body_size, std::string_view content_size,
                                     std::string_view compression, std::string_view redirect_url = {},
                                     std::string_view resource_type = {},
                                     std::string_view request_headers_size = "-1",
                                     std::string_view request_body_size = "0") {
    std::string result = "{\"startedDateTime\":\"" + std::string(started_at) + "\",\"time\":" +
                         std::string(duration) +
                         ",\"request\":{\"method\":\"GET\",\"url\":\"" + std::string(url) +
                         "\",\"headers\":[],\"cookies\":[],\"queryString\":[],\"headersSize\":" +
                         std::string(request_headers_size) + ",\"bodySize\":" + std::string(request_body_size) + "},";
    result += "\"response\":{\"status\":" + std::to_string(status) +
              ",\"statusText\":\"sample\",\"headers\":[],\"cookies\":[],\"content\":{\"mimeType\":\"" +
              std::string(mime) + "\",\"size\":" + std::string(content_size) +
              ",\"compression\":" + std::string(compression) + "},\"headersSize\":" +
              std::string(headers_size) + ",\"bodySize\":" + std::string(body_size) +
              ",\"redirectURL\":\"" + std::string(redirect_url) + "\"},\"timings\":" +
              std::string(timings);
    if (!resource_type.empty()) {
        result += ",\"_resourceType\":\"" + std::string(resource_type) + "\"";
    }
    result.push_back('}');
    return result;
}

[[nodiscard]] std::string make_har(std::string entries) {
    return "{\"log\":{\"version\":\"1.2\",\"creator\":{\"name\":\"fixture\",\"version\":\"1\"},\"entries\":[" +
           entries + "]}}";
}

[[nodiscard]] std::string sample_har() {
    const std::string first = make_entry(
        "https://user:secret@Example.org:443/a/b?token=private#fragment", "2025-04-05T10:00:02.000Z",
        302, "120", "{\"blocked\":10,\"dns\":-1,\"connect\":20,\"send\":5,\"wait\":70,\"receive\":10,\"ssl\":10}",
        "text/html; charset=utf-8", "300", "100", "150", "50", "../asset.js?key=private#ignored", "document", "100", "0");
    const std::string second = make_entry(
        "https://example.org/asset.js?key=private", "2025-04-05T10:00:01.000Z", 200, "50",
        "{\"blocked\":0,\"dns\":null,\"connect\":0,\"send\":0,\"wait\":30,\"receive\":20,\"ssl\":null}",
        "application/javascript", "-1", "250", "350", "100");
    const std::string third = make_entry(
        "https://example.org/asset.js?key=private", "2025-04-05T10:00:03.000Z", 200, "-1", "{}",
        "application/javascript", "null", "-1", "-1", "null");
    return make_har(first + "," + second + "," + third);
}

TEST_CASE("HAR Timeline reports ordered requests, redirects, resource types, and transfer sizes") {
    const std::string input = sample_har();
    const auto result = analyze_har_timeline(input);
    REQUIRE(std::holds_alternative<HarTimelineReport>(result));
    const auto& report = std::get<HarTimelineReport>(result);

    CHECK(report.entry_count == 3U);
    CHECK(report.input_bytes == input.size());
    REQUIRE(report.entries.size() == 3U);
    CHECK(report.entries[0].request_index == 0U);
    CHECK(report.entries[0].started_at_unix_milliseconds ==
          expected_epoch_milliseconds(2025, 4U, 5U, 10, 0, 2));
    CHECK(report.entries[0].total_duration_ms == 120.0);
    CHECK(report.entries[0].status_code == 302);
    CHECK(report.entries[0].redirect_response);
    CHECK(report.entries[0].resource_type == HarTimelineResourceType::document);
    CHECK(report.entries[1].resource_type == HarTimelineResourceType::script);
    CHECK(report.entries[0].header_size_bytes == 300U);
    CHECK(report.entries[0].body_size_bytes == 100U);
    CHECK(report.entries[0].wire_size_bytes == 400U);
    CHECK(report.entries[0].content_size_bytes == 150U);
    CHECK(report.entries[0].compression_delta_bytes == 50);
    CHECK(report.entries[0].request_header_size_bytes == 100U);
    CHECK(report.entries[0].request_body_size_bytes == 0U);
    CHECK(report.entries[0].request_size_bytes == 100U);
    CHECK(report.entries[1].header_size_bytes == std::nullopt);
    CHECK(report.entries[1].body_size_bytes == 250U);
    CHECK(report.entries[1].wire_size_bytes == std::nullopt);
    CHECK(report.entries[1].content_size_bytes == 350U);
    CHECK_FALSE(report.entries[2].total_duration_ms.has_value()); // HAR -1 means unavailable.
    CHECK_FALSE(report.entries[2].body_size_bytes.has_value());
    CHECK_FALSE(report.entries[2].content_size_bytes.has_value());

    const std::vector<std::size_t> expected_order{1U, 0U, 2U};
    CHECK(report.chronological_request_order == expected_order);
    CHECK(report.redirect_response_count == 1U);
    REQUIRE(report.redirect_chains.size() == 1U);
    CHECK(report.redirect_chains[0].first_request_index == 0U);
    CHECK(report.redirect_chains[0].final_request_index == 1U);
    CHECK(report.redirect_chains[0].hop_count == 1U);
    CHECK(report.entries[0].redirect_target_request_index == 1U);
    CHECK(report.entries[0].redirect_hop_index == 0U);
    CHECK(report.entries[1].redirect_chain_id == report.entries[0].redirect_chain_id);
    CHECK(report.entries[1].redirect_hop_index == 1U);

    CHECK(report.available_duration_count == 2U);
    CHECK(report.unavailable_duration_count == 1U);
    CHECK(report.known_duration_sum_ms == 170.0);
    CHECK(report.mean_duration_ms == 85.0);
    CHECK(report.median_duration_ms == 85.0);
    CHECK(report.p95_duration_ms == 120.0);
    CHECK(report.maximum_duration_ms == 120.0);
    CHECK(report.repeated_request_group_count == 1U);
    CHECK(report.repeated_request_count == 1U);
    CHECK(report.entries[1].repeated_request_group_id == report.entries[2].repeated_request_group_id);
    CHECK(report.entries[1].repeated_request_count == 2U);
    CHECK(report.entries[0].repeated_request_group_id == std::nullopt);

    CHECK(report.transfer_summary.known_header_bytes == 300U);
    CHECK(report.transfer_summary.header_size_count == 1U);
    CHECK(report.transfer_summary.header_size_unavailable_count == 2U);
    CHECK(report.transfer_summary.known_body_bytes == 350U);
    CHECK(report.transfer_summary.body_size_count == 2U);
    CHECK(report.transfer_summary.known_wire_bytes == 400U);
    CHECK(report.transfer_summary.wire_size_count == 1U);
    CHECK(report.transfer_summary.known_content_bytes == 500U);
    CHECK(report.transfer_summary.known_compression_delta_bytes == 150);
    CHECK(report.transfer_summary.compression_delta_count == 2U);
    CHECK(report.transfer_summary.known_request_header_bytes == 100U);
    CHECK(report.transfer_summary.request_header_size_count == 1U);
    CHECK(report.transfer_summary.request_header_size_unavailable_count == 2U);
    CHECK(report.transfer_summary.known_request_body_bytes == 0U);
    CHECK(report.transfer_summary.request_body_size_count == 3U);
    CHECK(report.transfer_summary.known_request_bytes == 100U);
    CHECK(report.transfer_summary.request_size_count == 1U);
    CHECK(report.status_summary.size() == 2U);
    CHECK(report.status_summary[0].status_code == 200);
    CHECK(report.status_summary[0].request_count == 2U);
    CHECK(report.status_summary[1].status_code == 302);
    CHECK_FALSE(report.entries[0].request_url.has_value());
    CHECK_FALSE(report.entries[0].request_method.has_value());
    CHECK(report.result_bytes > 0U);
}

TEST_CASE("HAR Timeline keeps query values and source metadata private unless opted in") {
    const std::string input = sample_har();
    const auto default_result = analyze_har_timeline(input);
    REQUIRE(std::holds_alternative<HarTimelineReport>(default_result));
    for (const auto& entry : std::get<HarTimelineReport>(default_result).entries) {
        CHECK_FALSE(entry.request_url.has_value());
        CHECK_FALSE(entry.request_method.has_value());
        CHECK_FALSE(entry.mime_type.has_value());
    }

    HarTimelineOptions metadata_options;
    metadata_options.include_source_metadata = true;
    const auto metadata_result = analyze_har_timeline(input, metadata_options);
    REQUIRE(std::holds_alternative<HarTimelineReport>(metadata_result));
    const auto& metadata_report = std::get<HarTimelineReport>(metadata_result);
    CHECK(metadata_report.entries[0].request_url == "https://Example.org:443/a/b");
    CHECK(metadata_report.entries[0].request_method == "GET");
    CHECK(metadata_report.entries[0].mime_type == "text/html; charset=utf-8");
    CHECK(metadata_report.entries[0].request_url->find("secret") == std::string::npos);
    CHECK(metadata_report.entries[0].request_url->find("private") == std::string::npos);
    CHECK(metadata_report.entries[0].request_url->find("fragment") == std::string::npos);

    metadata_options.include_query_values = true;
    const auto query_result = analyze_har_timeline(input, metadata_options);
    REQUIRE(std::holds_alternative<HarTimelineReport>(query_result));
    const auto& query_report = std::get<HarTimelineReport>(query_result);
    CHECK(query_report.entries[0].request_url == "https://Example.org:443/a/b?token=private");
    CHECK(query_report.entries[0].request_url->find("user:secret") == std::string::npos);
    CHECK(query_report.entries[0].request_url->find("fragment") == std::string::npos);

    metadata_options.include_source_metadata = false;
    const auto invalid_option = analyze_har_timeline(input, metadata_options);
    REQUIRE(std::holds_alternative<OperationError>(invalid_option));
    CHECK(std::get<OperationError>(invalid_option).code == OperationErrorCode::invalid_input);
}

TEST_CASE("HAR Timeline distinguishes missing, null, and -1 timings from malformed negative values") {
    const std::string missing_time = make_entry("https://example.org/missing", "2025-01-01T00:00:00Z", 200,
                                                "null", "{}", "text/plain", "-1", "-1", "null", "null");
    const std::string minus_one_time = make_entry("https://example.org/minus-one", "2025-01-01T00:00:01Z", 200,
                                                  "-1", "{\"blocked\":-1,\"dns\":null,\"wait\":0}",
                                                  "text/plain", "-1", "-1", "-1", "null");
    const auto result = analyze_har_timeline(make_har(missing_time + "," + minus_one_time));
    REQUIRE(std::holds_alternative<HarTimelineReport>(result));
    const auto& report = std::get<HarTimelineReport>(result);
    CHECK(report.unavailable_duration_count == 2U);
    CHECK_FALSE(report.entries[0].timings.blocked_ms.has_value());
    CHECK_FALSE(report.entries[0].timings.wait_ms.has_value());
    CHECK_FALSE(report.entries[1].timings.blocked_ms.has_value());
    CHECK_FALSE(report.entries[1].timings.dns_ms.has_value());
    CHECK(report.entries[1].timings.wait_ms == 0.0);
    CHECK(report.entries[1].timings.available_phase_sum_ms == 0.0);
    CHECK(report.entries[1].timings.available_phase_count == 1U);
    CHECK_FALSE(report.entries[1].timings.all_top_level_phases_available);
    CHECK(report.entries[1].dominant_timing_phase == HarTimelineTimingPhase::wait);

    std::string absent_timings_entry = make_entry("https://example.org/no-timings", "2025-01-01T00:00:02Z", 200,
                                                  "null", "{}", "text/plain", "-1", "-1", "-1", "null");
    const auto timings_object = absent_timings_entry.find(",\"timings\":{}");
    REQUIRE(timings_object != std::string::npos);
    absent_timings_entry.erase(timings_object, std::string(",\"timings\":{}").size());
    const auto absent_timings = analyze_har_timeline(make_har(absent_timings_entry));
    REQUIRE(std::holds_alternative<HarTimelineReport>(absent_timings));
    CHECK_FALSE(std::get<HarTimelineReport>(absent_timings).entries[0].timings.available_phase_sum_ms.has_value());

    std::string absent_total_time_entry = make_entry("https://example.org/no-total-time", "2025-01-01T00:00:03Z",
                                                     200, "null", "{}", "text/plain", "-1", "-1", "-1", "null");
    const auto total_time_field = absent_total_time_entry.find("\"time\":null,");
    REQUIRE(total_time_field != std::string::npos);
    absent_total_time_entry.erase(total_time_field, std::string("\"time\":null,").size());
    const auto absent_total_time = analyze_har_timeline(make_har(absent_total_time_entry));
    REQUIRE(std::holds_alternative<HarTimelineReport>(absent_total_time));
    CHECK_FALSE(std::get<HarTimelineReport>(absent_total_time).entries[0].total_duration_ms.has_value());

    const std::string invalid_timing = make_entry("https://example.org/bad", "2025-01-01T00:00:00Z", 200,
                                                  "1", "{\"connect\":-2}", "text/plain", "0", "0", "0", "0");
    const auto rejected = analyze_har_timeline(make_har(invalid_timing));
    REQUIRE(std::holds_alternative<OperationError>(rejected));
    CHECK(std::get<OperationError>(rejected).code == OperationErrorCode::invalid_input);

    const std::string invalid_timestamp = make_entry("https://example.org/bad-date", "2025-02-30T00:00:00Z", 200,
                                                     "1", "{}", "text/plain", "0", "0", "0", "0");
    const auto bad_date = analyze_har_timeline(make_har(invalid_timestamp));
    REQUIRE(std::holds_alternative<OperationError>(bad_date));
    CHECK(std::get<OperationError>(bad_date).code == OperationErrorCode::invalid_input);
}

TEST_CASE("HAR Timeline links redirect destinations across interleaved requests") {
    const std::string redirect = make_entry("https://example.org/old", "2025-01-01T00:00:00Z", 307, "20",
                                            "{}", "text/html", "20", "10", "10", "0", "/new");
    const std::string concurrent = make_entry("https://example.org/logo.png", "2025-01-01T00:00:00.010Z", 200,
                                              "5", "{}", "image/png", "20", "5", "5", "0", {}, "image");
    const std::string destination = make_entry("https://example.org/new", "2025-01-01T00:00:00.020Z", 200, "15",
                                               "{}", "text/html", "20", "10", "10", "0");
    const auto result = analyze_har_timeline(make_har(redirect + "," + concurrent + "," + destination));
    REQUIRE(std::holds_alternative<HarTimelineReport>(result));
    const auto& report = std::get<HarTimelineReport>(result);
    REQUIRE(report.redirect_chains.size() == 1U);
    CHECK(report.redirect_chains[0].first_request_index == 0U);
    CHECK(report.redirect_chains[0].final_request_index == 2U);
    CHECK(report.entries[0].redirect_target_request_index == 2U);
    CHECK(report.entries[1].redirect_chain_id == std::nullopt);
    CHECK(report.entries[2].redirect_chain_id == report.entries[0].redirect_chain_id);
}

TEST_CASE("HAR Timeline reports timing bottlenecks without double counting SSL") {
    const std::string entry = make_entry(
        "https://example.org/page", "2025-01-01T00:00:00Z", 200, "100",
        "{\"blocked\":5,\"dns\":10,\"connect\":20,\"send\":5,\"wait\":50,\"receive\":10,\"ssl\":15}",
        "text/html", "10", "90", "90", "0");
    const auto result = analyze_har_timeline(make_har(entry));
    REQUIRE(std::holds_alternative<HarTimelineReport>(result));
    const auto& report = std::get<HarTimelineReport>(result);
    CHECK(report.entries[0].timings.available_phase_sum_ms == 100.0);
    CHECK(report.entries[0].timings.available_phase_count == 6U);
    CHECK(report.entries[0].timings.all_top_level_phases_available);
    CHECK(report.entries[0].timings.ssl_ms == 15.0);
    CHECK(report.entries[0].dominant_timing_phase == HarTimelineTimingPhase::wait);
    REQUIRE(report.timing_summary.size() == 7U);
    CHECK(report.timing_summary[2].phase == HarTimelineTimingPhase::connect);
    CHECK(report.timing_summary[2].total_ms == 20.0);
    CHECK(report.timing_summary[2].maximum_ms == 20.0);
    CHECK(report.timing_summary[2].dominant_bottleneck_count == 0U);
    CHECK(report.timing_summary[4].dominant_bottleneck_count == 1U);
    CHECK(report.timing_summary[6].phase == HarTimelineTimingPhase::ssl);
    CHECK(report.timing_summary[6].total_ms == 15.0);
}

TEST_CASE("HAR Timeline validates format, fields, duplicate keys, and configured bounds") {
    const auto invalid_json = analyze_har_timeline("{not json}");
    REQUIRE(std::holds_alternative<OperationError>(invalid_json));
    CHECK(std::get<OperationError>(invalid_json).code == OperationErrorCode::invalid_input);
    CHECK(std::get<OperationError>(invalid_json).message.find("not json") == std::string::npos);

    const auto wrong_version = analyze_har_timeline("{\"log\":{\"version\":\"1.1\",\"entries\":[]}}");
    REQUIRE(std::holds_alternative<OperationError>(wrong_version));
    CHECK(std::get<OperationError>(wrong_version).code == OperationErrorCode::invalid_input);

    const auto duplicate_key = analyze_har_timeline("{\"log\":{\"version\":\"1.2\",\"version\":\"1.2\",\"entries\":[]}}");
    REQUIRE(std::holds_alternative<OperationError>(duplicate_key));
    CHECK(std::get<OperationError>(duplicate_key).message.find("duplicate") != std::string::npos);

    const std::string valid = sample_har();
    HarTimelineOptions input_limit;
    input_limit.maximum_input_bytes = valid.size() - 1U;
    const auto too_large = analyze_har_timeline(valid, input_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_large));

    HarTimelineOptions entry_limit;
    entry_limit.maximum_entries = 2U;
    const auto too_many_entries = analyze_har_timeline(valid, entry_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_many_entries));

    HarTimelineOptions string_limit;
    string_limit.maximum_string_bytes = 8U;
    const auto too_long_string = analyze_har_timeline(valid, string_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_long_string));

    HarTimelineOptions depth_limit;
    depth_limit.maximum_json_depth = 2U;
    const auto too_deep = analyze_har_timeline(valid, depth_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_deep));

    std::string wrong_status_entry = make_entry("https://example.org/", "2025-01-01T00:00:00Z", 200, "1", "{}",
                                                "text/plain", "0", "0", "0", "0");
    const auto status_field = wrong_status_entry.find("\"status\":200");
    REQUIRE(status_field != std::string::npos);
    wrong_status_entry.replace(status_field, std::string("\"status\":200").size(), "\"status\":\"200\"");
    const auto malformed_status = analyze_har_timeline(make_har(std::move(wrong_status_entry)));
    REQUIRE(std::holds_alternative<OperationError>(malformed_status));

    const std::string invalid_status_entry = make_entry("https://example.org/", "2025-01-01T00:00:00Z", 42, "1",
                                                        "{}", "text/plain", "0", "0", "0", "0");
    const auto invalid_status = analyze_har_timeline(make_har(invalid_status_entry));
    REQUIRE(std::holds_alternative<OperationError>(invalid_status));

    HarTimelineOptions invalid_limits;
    invalid_limits.maximum_json_events = nudglet::diagnostics::kHarTimelineHardMaximumJsonEvents + 1U;
    const auto rejected_limits = analyze_har_timeline(valid, invalid_limits);
    REQUIRE(std::holds_alternative<OperationError>(rejected_limits));
}

TEST_CASE("HAR Timeline cancellation is returned as a typed operation result") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = analyze_har_timeline(sample_har(), {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("HAR Timeline returns useful enums and preserves failed request status zero") {
    CHECK(nudglet::diagnostics::to_string(HarTimelineResourceType::xhr) == "xhr");
    CHECK(nudglet::diagnostics::to_string(HarTimelineTimingPhase::wait) == "wait");
    const std::string failed = make_entry("https://example.org/offline", "2025-01-01T00:00:00Z", 0,
                                          "null", "{}", "application/octet-stream", "-1", "-1", "-1", "null");
    const auto result = analyze_har_timeline(make_har(failed));
    REQUIRE(std::holds_alternative<HarTimelineReport>(result));
    const auto& report = std::get<HarTimelineReport>(result);
    REQUIRE(report.status_summary.size() == 1U);
    CHECK(report.status_summary[0].status_code == 0);
    CHECK(report.entries[0].resource_type == HarTimelineResourceType::unknown);
}

} // namespace
