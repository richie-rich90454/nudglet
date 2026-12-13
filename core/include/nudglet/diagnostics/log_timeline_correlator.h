// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kLogTimelineMaximumSources = 256U;
inline constexpr std::size_t kLogTimelineMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kLogTimelineMaximumEvents = 100'000U;
inline constexpr std::size_t kLogTimelineMaximumLineBytes = 1U << 20U;
inline constexpr std::size_t kLogTimelineMaximumSourceNameBytes = 1'024U;
inline constexpr std::size_t kLogTimelineMaximumResultBytes = 16U << 20U;
inline constexpr std::int64_t kLogTimelineMaximumClockOffsetMilliseconds =
    365LL * 24LL * 60LL * 60LL * 1'000LL;

// `clock_offset_milliseconds` is added to a parsed source timestamp. A positive value moves an
// event later in the normalized timeline; a negative value moves it earlier.
struct LogTimelineSourceView {
    std::string_view name;
    std::string_view text;
    std::int64_t clock_offset_milliseconds{};
};

struct LogTimelineOptions {
    std::size_t maximum_sources{128U};
    std::size_t maximum_input_bytes{16U << 20U};
    std::size_t maximum_events{50'000U};
    std::size_t maximum_line_bytes{64U << 10U};
    std::size_t maximum_result_bytes{8U << 20U};
    bool include_message_content{};

    // Used when a recognized timestamp has no explicit zone. Positive values mean local time is
    // ahead of UTC (for example, +480 is UTC+08:00). The default keeps zone-less timestamps in UTC.
    int default_timezone_offset_minutes{};
    // Syslog timestamps omit the year; this fixed default keeps results deterministic.
    int syslog_default_year{2000};
};

struct LogTimelineOccurrence {
    std::string source_name;
    std::size_t line_number{}; // One-based physical line number.
    std::optional<std::int64_t> source_timestamp_unix_milliseconds;
    std::int64_t configured_clock_offset_milliseconds{};
    std::string original_timestamp_text;
};

struct LogTimelineEvent {
    // Missing timestamps are represented by nullopt and sorted after timestamped events.
    std::optional<std::int64_t> normalized_timestamp_unix_milliseconds;
    // Omitted unless `include_message_content` is explicitly enabled.
    std::optional<std::string> message;
    // Exact duplicate events are collapsed. Every source line remains represented here.
    std::vector<LogTimelineOccurrence> occurrences;
    std::size_t duplicate_count{}; // Number of occurrences beyond the first.
};

struct LogTimelineReport {
    std::size_t source_count{};
    std::size_t input_bytes{};
    std::size_t input_event_line_count{};
    std::size_t timestamped_occurrence_count{};
    std::size_t missing_timestamp_occurrence_count{};
    std::size_t ignored_blank_line_count{};
    std::size_t oversized_line_count{};
    std::size_t duplicate_occurrence_count{};
    // Counts returned object storage and owned string bytes for deterministic result limiting.
    std::size_t result_bytes{};
    bool events_truncated{};
    bool result_truncated{};
    std::vector<LogTimelineEvent> events;
};

// Parses supported timestamp prefixes from UTF-8 log sources, applies each source's visible clock
// correction, collapses identical (normalized time, message) events, then returns a deterministic
// timeline. Message text is excluded by default. Inputs are borrowed only for the duration of the
// call and are never retained unless message inclusion is explicitly enabled.
[[nodiscard]] OperationResult<LogTimelineReport>
correlate_log_timeline(std::span<const LogTimelineSourceView> sources, const LogTimelineOptions& options = {},
                       std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
