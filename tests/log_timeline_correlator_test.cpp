// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/log_timeline_correlator.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::correlate_log_timeline;
using nudglet::diagnostics::LogTimelineEvent;
using nudglet::diagnostics::LogTimelineOptions;
using nudglet::diagnostics::LogTimelineReport;
using nudglet::diagnostics::LogTimelineSourceView;

[[nodiscard]] std::int64_t expected_epoch_milliseconds(int year, unsigned month, unsigned day, int hour,
                                                       int minute, int second, int millisecond = 0) {
    const std::chrono::year_month_day date{std::chrono::year{year}, std::chrono::month{month},
                                           std::chrono::day{day}};
    const auto days = std::chrono::sys_days{date}.time_since_epoch();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(days).count();
    return milliseconds + static_cast<std::int64_t>(hour * 3'600 + minute * 60 + second) * 1'000LL +
           millisecond;
}

TEST_CASE("Log Timeline normalizes ISO, Apache, RFC 2822, syslog, and US timestamps") {
    const std::string logs = "2024-01-02T03:04:05.123Z INFO iso\n"
                             "[02/Jan/2024:03:04:06 -0700] apache\n"
                             "Tue, 02 Jan 2024 10:04:07 +0000 rfc\n"
                             "Jan  2 10:04:08 syslog\n"
                             "2024-01-02 10:04:09,987 +0000 comma_fraction\n"
                             "2024-01-02T10:04:11 UTC utc_zone\n"
                             "2024/01/02 10:04:12 +0000 slash_date\n"
                             "01/02/2024 10:04:10 PM -0500 us_12_hour\n";
    const std::vector<LogTimelineSourceView> sources{{"mixed.log", logs, 0}};
    LogTimelineOptions options;
    options.syslog_default_year = 2024;

    const auto result = correlate_log_timeline(sources, options);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result));
    const auto& report = std::get<LogTimelineReport>(result);
    REQUIRE(report.events.size() == 8U);
    CHECK(report.timestamped_occurrence_count == 8U);
    CHECK(report.missing_timestamp_occurrence_count == 0U);
    CHECK(report.events[0].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 3, 4, 5, 123));
    CHECK(report.events[1].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 6));
    CHECK(report.events[2].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 7));
    CHECK(report.events[3].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 8));
    CHECK(report.events[4].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 9, 987));
    CHECK(report.events[5].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 11));
    CHECK(report.events[6].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 2U, 10, 4, 12));
    CHECK(report.events[7].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 1U, 3U, 3, 4, 10));
    for (const auto& event : report.events) {
        CHECK_FALSE(event.message.has_value());
        REQUIRE(event.occurrences.size() == 1U);
        CHECK(event.occurrences[0].source_name == "mixed.log");
        CHECK(event.occurrences[0].line_number > 0U);
    }
}

TEST_CASE("Log Timeline normalizes RFC 2822 named and military time zones") {
    const std::string logs = "Fri, 21 Nov 1997 09:55:06 PST pacific\n"
                             "Fri, 21 Nov 1997 09:55:06 EST eastern\n"
                             "Fri, 21 Nov 1997 09:55:06 A military_east\n"
                             "Fri, 21 Nov 1997 09:55:06 N military_west\n";
    const std::vector<LogTimelineSourceView> sources{{"mail.log", logs, 0}};

    const auto result = correlate_log_timeline(sources);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result));
    const auto& report = std::get<LogTimelineReport>(result);
    REQUIRE(report.events.size() == 4U);
    CHECK(report.events[0].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(1997, 11U, 21U, 8, 55, 6));
    CHECK(report.events[1].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(1997, 11U, 21U, 10, 55, 6));
    CHECK(report.events[2].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(1997, 11U, 21U, 14, 55, 6));
    CHECK(report.events[3].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(1997, 11U, 21U, 17, 55, 6));
}

TEST_CASE("Log Timeline applies and exposes clock offsets and collapses duplicate events") {
    const std::string first_log = "2025-03-01T00:00:00.250Z repeat\nuntimed message\n";
    const std::string second_log = "2025-03-01T00:00:01.250Z repeat\nuntimed message\n";
    const std::vector<LogTimelineSourceView> sources{{"node-b.log", second_log, -1'000},
                                                     {"node-a.log", first_log, 0}};

    const auto result = correlate_log_timeline(sources);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result));
    const auto& report = std::get<LogTimelineReport>(result);
    REQUIRE(report.events.size() == 2U);
    CHECK(report.timestamped_occurrence_count == 2U);
    CHECK(report.missing_timestamp_occurrence_count == 2U);
    CHECK(report.duplicate_occurrence_count == 2U);
    CHECK(report.events[0].normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2025, 3U, 1U, 0, 0, 0, 250));
    CHECK(report.events[0].duplicate_count == 1U);
    REQUIRE(report.events[0].occurrences.size() == 2U);
    CHECK(report.events[0].occurrences[0].source_name == "node-a.log");
    CHECK(report.events[0].occurrences[1].source_name == "node-b.log");
    CHECK(report.events[0].occurrences[1].source_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2025, 3U, 1U, 0, 0, 1, 250));
    CHECK(report.events[0].occurrences[1].configured_clock_offset_milliseconds == -1'000);
    CHECK(report.events[0].occurrences[1].original_timestamp_text == "2025-03-01T00:00:01.250Z");
    CHECK_FALSE(report.events[0].message.has_value());
    CHECK_FALSE(report.events[1].normalized_timestamp_unix_milliseconds.has_value());
    CHECK(report.events[1].duplicate_count == 1U);

    LogTimelineOptions include_messages;
    include_messages.include_message_content = true;
    const auto with_messages = correlate_log_timeline(sources, include_messages);
    REQUIRE(std::holds_alternative<LogTimelineReport>(with_messages));
    REQUIRE(std::get<LogTimelineReport>(with_messages).events.size() == 2U);
    CHECK(std::get<LogTimelineReport>(with_messages).events[0].message == "repeat");
    CHECK(std::get<LogTimelineReport>(with_messages).events[1].message == "untimed message");
}

TEST_CASE("Log Timeline uses explicit default zones and preserves millisecond precision") {
    const std::string log = "2024-06-01 12:30:45.123456789 local\n";
    const std::vector<LogTimelineSourceView> sources{{"local.log", log, 0}};
    LogTimelineOptions options;
    options.default_timezone_offset_minutes = 480;
    const auto result = correlate_log_timeline(sources, options);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result));
    const auto& event = std::get<LogTimelineReport>(result).events.at(0U);
    CHECK(event.normalized_timestamp_unix_milliseconds ==
          expected_epoch_milliseconds(2024, 6U, 1U, 4, 30, 45, 123));
}

TEST_CASE("Log Timeline accepts epoch timestamps and leaves malformed timestamps undated") {
    const std::string log = "@1712345678 boot\nts=1712345678123 ready\n"
                            "@1712345680.123 fractional_boot\n"
                            "2024-02-30T99:99:99Z malformed\nno timestamp here\n";
    const std::vector<LogTimelineSourceView> sources{{"epoch.log", log, 0}};
    const auto result = correlate_log_timeline(sources);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result));
    const auto& report = std::get<LogTimelineReport>(result);
    REQUIRE(report.events.size() == 5U);
    CHECK(report.timestamped_occurrence_count == 3U);
    CHECK(report.missing_timestamp_occurrence_count == 2U);
    CHECK(report.events[0].normalized_timestamp_unix_milliseconds == 1'712'345'678'000LL);
    CHECK(report.events[1].normalized_timestamp_unix_milliseconds == 1'712'345'678'123LL);
    CHECK(report.events[2].normalized_timestamp_unix_milliseconds == 1'712'345'680'123LL);
    CHECK_FALSE(report.events[3].normalized_timestamp_unix_milliseconds.has_value());
    CHECK_FALSE(report.events[4].normalized_timestamp_unix_milliseconds.has_value());
}

TEST_CASE("Log Timeline output ordering and occurrence order are deterministic") {
    const std::string same = "2024-01-01T00:00:00Z same event\n";
    const std::string other = "2024-01-01T00:00:00Z other event\n";
    const std::string combined = same + other;
    const std::vector<LogTimelineSourceView> sources{{"z.log", combined, 0}, {"a.log", same, 0}};
    const auto first = correlate_log_timeline(sources);
    const auto second = correlate_log_timeline(sources);
    REQUIRE(std::holds_alternative<LogTimelineReport>(first));
    REQUIRE(std::holds_alternative<LogTimelineReport>(second));
    const auto& left = std::get<LogTimelineReport>(first);
    const auto& right = std::get<LogTimelineReport>(second);
    REQUIRE(left.events.size() == 2U);
    REQUIRE(right.events.size() == left.events.size());
    CHECK(left.events[0].occurrences[0].line_number == 2U);
    CHECK(left.events[1].duplicate_count == 1U);
    CHECK(left.events[1].occurrences[0].source_name == "a.log");
    CHECK(left.events[1].occurrences[1].source_name == "z.log");
    for (std::size_t index = 0U; index < left.events.size(); ++index) {
        CHECK(left.events[index].normalized_timestamp_unix_milliseconds ==
              right.events[index].normalized_timestamp_unix_milliseconds);
        CHECK(left.events[index].duplicate_count == right.events[index].duplicate_count);
        REQUIRE(left.events[index].occurrences.size() == right.events[index].occurrences.size());
        for (std::size_t occurrence = 0U; occurrence < left.events[index].occurrences.size(); ++occurrence) {
            CHECK(left.events[index].occurrences[occurrence].source_name ==
                  right.events[index].occurrences[occurrence].source_name);
            CHECK(left.events[index].occurrences[occurrence].line_number ==
                  right.events[index].occurrences[occurrence].line_number);
        }
    }
}

TEST_CASE("Log Timeline bounds input, lines, events, and result size") {
    const std::string text = "first\nsecond\nthird\n";
    const std::vector<LogTimelineSourceView> sources{{"bounded.log", text, 0}};

    LogTimelineOptions event_limit;
    event_limit.maximum_events = 2U;
    const auto limited = correlate_log_timeline(sources, event_limit);
    REQUIRE(std::holds_alternative<LogTimelineReport>(limited));
    CHECK(std::get<LogTimelineReport>(limited).input_event_line_count == 2U);
    CHECK(std::get<LogTimelineReport>(limited).events.size() == 2U);
    CHECK(std::get<LogTimelineReport>(limited).events_truncated);

    LogTimelineOptions line_limit;
    line_limit.maximum_line_bytes = 4U;
    const auto line_limited = correlate_log_timeline(sources, line_limit);
    REQUIRE(std::holds_alternative<LogTimelineReport>(line_limited));
    CHECK(std::get<LogTimelineReport>(line_limited).oversized_line_count == 3U);
    CHECK(std::get<LogTimelineReport>(line_limited).events.empty());

    LogTimelineOptions result_limit;
    result_limit.maximum_result_bytes = 1U;
    const auto result_limited = correlate_log_timeline(sources, result_limit);
    REQUIRE(std::holds_alternative<LogTimelineReport>(result_limited));
    CHECK(std::get<LogTimelineReport>(result_limited).events.empty());
    CHECK(std::get<LogTimelineReport>(result_limited).result_truncated);

    LogTimelineOptions input_limit;
    input_limit.maximum_input_bytes = 4U;
    const auto input_limited = correlate_log_timeline(sources, input_limit);
    REQUIRE(std::holds_alternative<OperationError>(input_limited));
    CHECK(std::get<OperationError>(input_limited).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Log Timeline result-byte accounting covers returned event and occurrence storage") {
    const std::string source_name = "sized.log";
    const std::string timestamp = "2024-01-01T00:00:00Z";
    const std::string text = timestamp + " private message\n";
    const std::vector<LogTimelineSourceView> sources{{source_name, text, 0}};
    const auto exact_size = sizeof(LogTimelineEvent) + sizeof(nudglet::diagnostics::LogTimelineOccurrence) +
                            source_name.size() + timestamp.size();

    LogTimelineOptions exact_limit;
    exact_limit.maximum_result_bytes = exact_size;
    const auto exact_result = correlate_log_timeline(sources, exact_limit);
    REQUIRE(std::holds_alternative<LogTimelineReport>(exact_result));
    const auto& exact_report = std::get<LogTimelineReport>(exact_result);
    REQUIRE(exact_report.events.size() == 1U);
    CHECK(exact_report.result_bytes == exact_size);
    CHECK_FALSE(exact_report.events[0].message.has_value());

    LogTimelineOptions below_limit;
    below_limit.maximum_result_bytes = exact_size - 1U;
    const auto below_result = correlate_log_timeline(sources, below_limit);
    REQUIRE(std::holds_alternative<LogTimelineReport>(below_result));
    CHECK(std::get<LogTimelineReport>(below_result).events.empty());
    CHECK(std::get<LogTimelineReport>(below_result).result_truncated);
}

TEST_CASE("Log Timeline rejects invalid sources, options, and cancelled work") {
    const std::string log = "2024-01-01T00:00:00Z ready\n";
    const std::vector<LogTimelineSourceView> valid{{"service.log", log, 0}};
    const std::vector<LogTimelineSourceView> duplicate_names{{"same.log", log, 0}, {"same.log", log, 0}};
    const auto duplicate_result = correlate_log_timeline(duplicate_names);
    REQUIRE(std::holds_alternative<OperationError>(duplicate_result));
    CHECK(std::get<OperationError>(duplicate_result).code == OperationErrorCode::invalid_input);

    const std::vector<LogTimelineSourceView> bad_offset{
        {"bad.log", log, nudglet::diagnostics::kLogTimelineMaximumClockOffsetMilliseconds + 1LL}};
    const auto offset_result = correlate_log_timeline(bad_offset);
    REQUIRE(std::holds_alternative<OperationError>(offset_result));
    CHECK(std::get<OperationError>(offset_result).code == OperationErrorCode::invalid_input);

    LogTimelineOptions bad_options;
    bad_options.default_timezone_offset_minutes = 1'440;
    const auto option_result = correlate_log_timeline(valid, bad_options);
    REQUIRE(std::holds_alternative<OperationError>(option_result));
    CHECK(std::get<OperationError>(option_result).code == OperationErrorCode::invalid_input);

    const std::string invalid_utf8 = std::string("bad ") + static_cast<char>(0xFF);
    const std::vector<LogTimelineSourceView> invalid_source{{"invalid.log", invalid_utf8, 0}};
    const auto utf8_result = correlate_log_timeline(invalid_source);
    REQUIRE(std::holds_alternative<OperationError>(utf8_result));
    CHECK(std::get<OperationError>(utf8_result).code == OperationErrorCode::invalid_input);

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto cancelled_result = correlate_log_timeline(valid, {}, cancelled.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled_result));
    CHECK(std::get<OperationError>(cancelled_result).code == OperationErrorCode::cancelled);
}

} // namespace
