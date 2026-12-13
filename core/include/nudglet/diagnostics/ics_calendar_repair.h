// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kIcsCalendarHardMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kIcsCalendarHardMaximumEvents = 100'000U;
inline constexpr std::size_t kIcsCalendarHardMaximumProperties = 500'000U;
inline constexpr std::size_t kIcsCalendarHardMaximumPhysicalLines = 500'000U;
inline constexpr std::size_t kIcsCalendarHardMaximumLineBytes = 256U << 10U;
inline constexpr std::size_t kIcsCalendarHardMaximumFindings = 20'000U;
inline constexpr std::size_t kIcsCalendarHardMaximumDuplicateComparisons = 500'000U;
inline constexpr std::size_t kIcsCalendarHardMaximumPreviewBytes = 32U << 20U;

enum class IcsFindingSeverity { information, warning, error };
enum class IcsFindingKind {
    encoding_detected,
    unsupported_encoding,
    invalid_utf8,
    noncanonical_line_ending,
    unfolded_line,
    malformed_content_line,
    unmatched_component_boundary,
    missing_calendar_component,
    missing_event_identifier,
    duplicate_event_identifier,
    missing_event_start,
    conflicting_event_end,
    invalid_timestamp,
    timestamp_type_mismatch,
    event_end_not_after_start,
    floating_timestamp,
    invalid_timezone_reference,
    missing_timezone_definition,
    duplicate_timezone_definition,
    broken_timezone_definition,
    invalid_recurrence_rule,
    duplicate_recurrence_rule,
    duplicate_event,
    input_truncated_by_limit
};

struct IcsCalendarRepairOptions {
    std::size_t maximum_input_bytes{8U << 20U};
    std::size_t maximum_events{50'000U};
    std::size_t maximum_properties{250'000U};
    std::size_t maximum_physical_lines{250'000U};
    std::size_t maximum_line_bytes{64U << 10U};
    std::size_t maximum_findings{10'000U};
    std::size_t maximum_duplicate_comparisons{250'000U};
    std::size_t maximum_preview_bytes{16U << 20U};
    // Optional ICU converter name. BOM-marked input is always decoded according to its BOM.
    // Without a BOM or this explicit value, input must be strict UTF-8.
    std::string input_encoding;
};

struct IcsCalendarEventReview {
    std::size_t index{}; // One-based source order.
    std::size_t line_number{};
    std::string uid;
    std::string summary;
    std::string start;
    std::string end;
    std::string recurrence_rule;
    bool structurally_valid{true};
};

struct IcsCalendarFinding {
    IcsFindingKind kind{IcsFindingKind::malformed_content_line};
    IcsFindingSeverity severity{IcsFindingSeverity::warning};
    std::size_t event_index{};
    std::size_t line_number{};
    std::string property_name; // Values are deliberately omitted.
    std::string explanation;   // Never copies event text or property values.
};

struct IcsDuplicateEventGroup {
    // Event indexes are one-based. Matching events are suggestions only; nothing is removed.
    std::vector<std::size_t> event_indexes;
};

struct IcsCalendarRepairReport {
    std::uint32_t schema_version{1U};
    std::string detected_encoding;
    bool input_was_converted{};
    std::vector<IcsCalendarEventReview> events;
    std::vector<IcsCalendarFinding> findings;
    std::vector<IcsDuplicateEventGroup> duplicate_groups;
    // Review-only UTF-8 preview: preserves content-line properties and recurrence values, while
    // normalizing newline markers and legal RFC 5545 folding. No event is removed or rewritten.
    std::string normalized_preview;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t duplicate_comparisons{};
    std::size_t findings_omitted{};
    std::size_t events_omitted{};
    bool preview_available{true};
    bool findings_truncated{};
    bool event_scan_truncated{};
    bool duplicate_scan_truncated{};
};

// Inspects bounded RFC 5545 iCalendar data. UTF-8, UTF-8 BOM, and UTF-16 BOM input are supported;
// other encodings require an explicit ICU converter name. Recurrence rules and event data are
// never rewritten. Duplicate groups and any normalized preview are review-only.
[[nodiscard]] OperationResult<IcsCalendarRepairReport>
repair_ics_calendar(std::string_view input, const IcsCalendarRepairOptions& options = {},
                    std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(IcsFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(IcsFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
