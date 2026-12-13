// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kHarTimelineHardMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kHarTimelineHardMaximumEntries = 200'000U;
inline constexpr std::size_t kHarTimelineHardMaximumStringBytes = 1U << 20U;
inline constexpr std::size_t kHarTimelineHardMaximumJsonDepth = 64U;
inline constexpr std::size_t kHarTimelineHardMaximumJsonEvents = 2'000'000U;
inline constexpr std::size_t kHarTimelineHardMaximumResultBytes = 64U << 20U;

enum class HarTimelineResourceType {
    document,
    stylesheet,
    script,
    image,
    media,
    font,
    xhr,
    fetch,
    websocket,
    other,
    unknown
};

enum class HarTimelineTimingPhase { blocked, dns, connect, send, wait, receive, ssl };

struct HarTimelineOptions {
    std::size_t maximum_input_bytes{16U << 20U};
    std::size_t maximum_entries{50'000U};
    std::size_t maximum_string_bytes{256U << 10U};
    std::size_t maximum_json_depth{48U};
    std::size_t maximum_json_events{750'000U};
    std::size_t maximum_result_bytes{16U << 20U};

    // Request URLs, methods, and MIME types are source metadata and are omitted by default. When
    // enabled, URLs have user-info and fragments removed; query strings are still omitted unless
    // `include_query_values` is explicitly enabled. Request/response headers, cookies, and bodies
    // are never copied to the report.
    bool include_source_metadata{};
    bool include_query_values{};
};

struct HarTimelineTimings {
    std::optional<double> blocked_ms;
    std::optional<double> dns_ms;
    std::optional<double> connect_ms;
    std::optional<double> send_ms;
    std::optional<double> wait_ms;
    std::optional<double> receive_ms;
    // HAR defines SSL as a subset of connect time. It is reported separately and is not added to
    // the detailed phase sum to avoid double-counting.
    std::optional<double> ssl_ms;
    // Sum of available top-level phases (blocked, dns, connect, send, wait, receive).
    std::optional<double> available_phase_sum_ms;
    std::size_t available_phase_count{};
    bool all_top_level_phases_available{};
};

struct HarTimelineEntry {
    // Zero-based position in log.entries. `entries` remains in this original request order.
    std::size_t request_index{};
    std::int64_t started_at_unix_milliseconds{};
    // HAR `time`; absent, null, and -1 are reported as unavailable.
    std::optional<double> total_duration_ms;
    HarTimelineTimings timings;
    int status_code{}; // Zero is retained for failed or unavailable HTTP responses.
    bool redirect_response{};
    std::optional<std::size_t> redirect_chain_id;
    // Zero-based request position in a chain; its final landing entry has hop_index == hop_count.
    std::optional<std::size_t> redirect_hop_index;
    std::optional<std::size_t> redirect_target_request_index;
    HarTimelineResourceType resource_type{HarTimelineResourceType::unknown};
    std::optional<HarTimelineTimingPhase> dominant_timing_phase;

    // Request byte totals use request.headersSize + request.bodySize only when both values are
    // known. As with response sizes, this is HAR-reported accounting and excludes protocol framing.
    std::optional<std::uint64_t> request_header_size_bytes;
    std::optional<std::uint64_t> request_body_size_bytes;
    std::optional<std::uint64_t> request_size_bytes;
    // Response transfer accounting follows HAR semantics: body_size_bytes is response.bodySize
    // (the transferred body size when known), content_size_bytes is response.content.size (the
    // represented/decoded content size), and wire_size_bytes is HAR headersSize + bodySize when
    // both are known. It excludes protocol framing and is unavailable if either component is
    // absent, null, or -1. Compressed and decoded sizes are kept separate.
    std::optional<std::uint64_t> header_size_bytes;
    std::optional<std::uint64_t> body_size_bytes;
    std::optional<std::uint64_t> wire_size_bytes;
    std::optional<std::uint64_t> content_size_bytes;
    std::optional<std::int64_t> compression_delta_bytes;

    // Exact duplicate (method, URL) pairs share an ID. IDs are one-based and assigned by first
    // request order. The key and its query values are never exposed unless the corresponding
    // source-metadata options above are enabled.
    std::optional<std::size_t> repeated_request_group_id;
    std::size_t repeated_request_count{};

    std::optional<std::string> request_url;
    std::optional<std::string> request_method;
    std::optional<std::string> mime_type;
};

struct HarTimelineRedirectChain {
    std::size_t id{}; // One-based, deterministic chain identifier.
    // Inferred by resolving response.redirectURL and matching it to a later request URL in HAR
    // order. Interleaved concurrent requests are allowed; arbitrary source URLs are not returned.
    std::size_t first_request_index{};
    std::size_t final_request_index{};
    std::size_t hop_count{}; // Number of redirect responses; the chain contains hop_count + 1 requests.
    // Sum of redirect-response durations only; set only when every redirect duration is available.
    std::optional<double> summed_duration_ms;
};

struct HarTimelineRepeatedRequestGroup {
    std::size_t id{};
    std::size_t first_request_index{};
    std::size_t request_count{};
};

struct HarTimelineStatusSummary {
    int status_code{};
    std::size_t request_count{};
};

struct HarTimelineResourceSummary {
    HarTimelineResourceType resource_type{HarTimelineResourceType::unknown};
    std::size_t request_count{};
};

struct HarTimelineTimingSummary {
    HarTimelineTimingPhase phase{HarTimelineTimingPhase::blocked};
    std::size_t available_count{};
    std::size_t unavailable_count{};
    double total_ms{};
    std::optional<double> maximum_ms;
    std::size_t dominant_bottleneck_count{};
};

struct HarTimelineTransferSummary {
    std::uint64_t known_request_header_bytes{};
    std::size_t request_header_size_count{};
    std::size_t request_header_size_unavailable_count{};
    std::uint64_t known_request_body_bytes{};
    std::size_t request_body_size_count{};
    std::size_t request_body_size_unavailable_count{};
    std::uint64_t known_request_bytes{};
    std::size_t request_size_count{};
    std::size_t request_size_unavailable_count{};
    std::uint64_t known_header_bytes{};
    std::size_t header_size_count{};
    std::size_t header_size_unavailable_count{};
    std::uint64_t known_body_bytes{};
    std::size_t body_size_count{};
    std::size_t body_size_unavailable_count{};
    std::uint64_t known_wire_bytes{};
    std::size_t wire_size_count{};
    std::size_t wire_size_unavailable_count{};
    std::uint64_t known_content_bytes{};
    std::size_t content_size_count{};
    std::size_t content_size_unavailable_count{};
    std::int64_t known_compression_delta_bytes{};
    std::size_t compression_delta_count{};
    std::size_t compression_delta_unavailable_count{};
};

struct HarTimelineReport {
    std::size_t entry_count{};
    std::size_t input_bytes{};
    std::size_t redirect_response_count{};
    std::size_t redirect_chain_count{};
    std::size_t repeated_request_group_count{};
    std::size_t repeated_request_count{}; // Requests beyond the first in each repeated group.
    std::size_t available_duration_count{};
    std::size_t unavailable_duration_count{};
    double known_duration_sum_ms{}; // Sum of available per-entry HAR `time` values.
    std::optional<double> mean_duration_ms; // Available per-entry HAR `time` values only.
    std::optional<double> median_duration_ms; // Middle value, or mean of the two middle values.
    std::optional<double> p95_duration_ms; // Nearest-rank 95th percentile.
    std::optional<double> maximum_duration_ms;
    std::vector<std::size_t> chronological_request_order; // Timestamp order, with request order as tie-breaker.
    std::vector<HarTimelineEntry> entries; // Kept in HAR request order.
    std::vector<HarTimelineRedirectChain> redirect_chains;
    std::vector<HarTimelineRepeatedRequestGroup> repeated_request_groups;
    std::vector<HarTimelineStatusSummary> status_summary; // Sorted by status code.
    std::vector<HarTimelineResourceSummary> resource_summary; // Sorted by resource enum.
    std::vector<HarTimelineTimingSummary> timing_summary; // Includes SSL, separately from phase sum.
    HarTimelineTransferSummary transfer_summary;
    // Logical accounting for vector elements and owned strings; allocator overhead is excluded.
    std::size_t result_bytes{};
};

// Parses and analyzes a bounded HAR 1.2 JSON document without retaining it. The report contains
// aggregate summaries and one debug row per entry; source URLs, methods, MIME values, query values,
// headers, cookies, bodies, and arbitrary HAR metadata are excluded unless the relevant URL/source
// metadata options are explicitly enabled. Timings absent, null, or equal to -1 are unavailable;
// other negative or non-finite timings are malformed. Cancellation is checked during JSON parsing
// and between entry-analysis steps.
[[nodiscard]] OperationResult<HarTimelineReport>
analyze_har_timeline(std::string_view input, const HarTimelineOptions& options = {},
                     std::stop_token cancellation = {});

[[nodiscard]] std::string to_string(HarTimelineResourceType type);
[[nodiscard]] std::string to_string(HarTimelineTimingPhase phase);

} // namespace nudglet::diagnostics
