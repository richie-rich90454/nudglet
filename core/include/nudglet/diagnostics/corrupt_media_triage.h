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

inline constexpr std::size_t kCorruptMediaTriageMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kCorruptMediaTriageMaximumBoxes = 100'000U;
inline constexpr std::size_t kCorruptMediaTriageMaximumTracks = 128U;
inline constexpr std::size_t kCorruptMediaTriageMaximumDepth = 16U;
inline constexpr std::size_t kCorruptMediaTriageMaximumTableEntries = 1'000'000U;

enum class CorruptMediaFormat { unknown, iso_base_media };
enum class CorruptMediaSeverity { information, warning, error };
enum class CorruptMediaFindingCode {
    malformed_box_header,
    truncated_box,
    box_limit_reached,
    nesting_limit_reached,
    missing_file_type_atom,
    invalid_file_type_atom,
    missing_movie_index,
    duplicate_movie_index,
    missing_media_data,
    empty_media_data,
    missing_movie_header,
    invalid_movie_timescale,
    missing_track_metadata,
    missing_media_header,
    invalid_media_timescale,
    missing_handler_atom,
    missing_media_information,
    missing_sample_table,
    missing_sample_description,
    missing_time_to_sample,
    missing_sample_to_chunk,
    missing_sample_size,
    missing_chunk_offset,
    malformed_table,
    table_limit_reached,
    invalid_timestamp_delta,
    timestamp_sample_count_mismatch,
    media_duration_mismatch,
    chunk_table_mismatch,
    invalid_sample_description_index,
    sample_chunk_count_mismatch,
    chunk_outside_media_data,
    sample_range_outside_media_data,
    track_limit_reached,
    malformed_fragment_header,
    missing_fragment_track_id,
    unknown_fragment_track_id,
    missing_fragment_decode_time,
    missing_fragment_run,
    malformed_fragment_run,
    fragment_sample_limit_reached,
    fragment_sequence_discontinuity,
    fragment_decode_time_discontinuity,
    fragment_run_outside_media_data,
    missing_fragment_movie_defaults
};

struct CorruptMediaFinding {
    CorruptMediaFindingCode code{CorruptMediaFindingCode::malformed_box_header};
    CorruptMediaSeverity severity{CorruptMediaSeverity::warning};
    // One-based order among trak atoms when the finding is track-specific.
    std::optional<std::size_t> track_index;
    // Offset in the supplied byte view; absent when the finding concerns the whole file.
    std::optional<std::size_t> byte_offset;
    // Fixed diagnostic text. It never includes payload strings, metadata values, or paths.
    std::string explanation;
};

struct CorruptMediaTrackSummary {
    std::size_t index{};
    std::optional<std::uint32_t> track_id;
    std::optional<std::uint64_t> sample_count;
    std::optional<std::uint64_t> chunk_count;
    std::optional<std::uint32_t> media_time_scale;
    std::optional<std::uint64_t> media_duration;
    std::optional<std::uint64_t> indexed_sample_duration;
    bool sample_index_complete{};
    std::optional<std::uint64_t> fragment_sample_count;
    bool fragment_index_complete{};
};

struct CorruptMediaTriageReport {
    CorruptMediaFormat format{CorruptMediaFormat::unknown};
    std::size_t input_bytes{};
    std::size_t boxes_examined{};
    std::size_t tracks_examined{};
    std::size_t movie_fragments_examined{};
    bool recognized{};
    // False when a structural, track, box, depth, or table-entry limit prevented a full scan.
    bool coverage_complete{true};
    std::vector<CorruptMediaFinding> findings;
    std::vector<CorruptMediaTrackSummary> tracks;
};

struct CorruptMediaTriageOptions {
    std::size_t maximum_input_bytes{kCorruptMediaTriageMaximumInputBytes};
    std::size_t maximum_boxes{kCorruptMediaTriageMaximumBoxes};
    std::size_t maximum_tracks{kCorruptMediaTriageMaximumTracks};
    std::size_t maximum_depth{kCorruptMediaTriageMaximumDepth};
    std::size_t maximum_table_entries{kCorruptMediaTriageMaximumTableEntries};
};

// Diagnoses ISO Base Media File Format boxes used by MP4 and QuickTime. It reads bounded
// container/index metadata only: it does not decode packets, repair files, or recover missing
// bytes. Unknown formats return unsupported. Findings use fixed text and do not expose metadata.
[[nodiscard]] OperationResult<CorruptMediaTriageReport>
triage_corrupt_media(std::string_view bytes, const CorruptMediaTriageOptions& options = {},
                     std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(CorruptMediaFormat format) noexcept;
[[nodiscard]] std::string_view to_string(CorruptMediaSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(CorruptMediaFindingCode code) noexcept;

} // namespace nudglet::diagnostics
