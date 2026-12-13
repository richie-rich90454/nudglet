// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/corrupt_media_triage.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <string>
#include <utility>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumFindings = 4'096U;
constexpr std::uint64_t kMaxUInt64 = std::numeric_limits<std::uint64_t>::max();

struct Box {
    std::string type;
    std::size_t start{};
    std::size_t payload{};
    std::size_t end{};
    std::optional<std::size_t> parent;
    std::vector<std::size_t> children;
};

struct BoxRange {
    std::size_t begin{};
    std::size_t end{};
    std::optional<std::size_t> parent;
    std::size_t depth{};
};

struct MediaRange {
    std::uint64_t begin{};
    std::uint64_t end{};
};

struct SampleSizes {
    bool present{};
    bool valid{};
    bool constant{};
    std::uint32_t constant_size{};
    std::vector<std::uint32_t> values;
    std::uint64_t count{};
};

struct SampleToChunkEntry {
    std::uint32_t first_chunk{};
    std::uint32_t samples_per_chunk{};
    std::uint32_t sample_description_index{};
};

struct StscTable {
    bool present{};
    bool valid{};
    std::vector<SampleToChunkEntry> entries;
};

struct OffsetTable {
    bool present{};
    bool valid{};
    std::vector<std::uint64_t> offsets;
};

struct TimeTable {
    bool present{};
    bool valid{};
    std::uint64_t sample_count{};
    std::uint64_t duration{};
};

struct FragmentDefaults {
    std::uint32_t track_id{};
    std::uint32_t sample_duration{};
    std::uint32_t sample_size{};
};

std::uint32_t read_be32(std::string_view bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U]));
}

std::uint16_t read_be16(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset])) << 8U) |
                                      static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[offset + 1U])));
}

std::uint64_t read_be64(std::string_view bytes, std::size_t offset) {
    return (static_cast<std::uint64_t>(read_be32(bytes, offset)) << 32U) | read_be32(bytes, offset + 4U);
}

bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) {
    if (right > kMaxUInt64 - left) return false;
    result = left + right;
    return true;
}

bool checked_multiply(std::uint64_t left, std::uint64_t right, std::uint64_t& result) {
    if (left != 0U && right > kMaxUInt64 / left) return false;
    result = left * right;
    return true;
}

std::string_view code_message(CorruptMediaFindingCode code) noexcept {
    switch (code) {
    case CorruptMediaFindingCode::malformed_box_header: return "A box header is malformed.";
    case CorruptMediaFindingCode::truncated_box: return "A box extends beyond its containing data.";
    case CorruptMediaFindingCode::box_limit_reached: return "The configured box scan limit was reached.";
    case CorruptMediaFindingCode::nesting_limit_reached: return "The configured container nesting limit was reached.";
    case CorruptMediaFindingCode::missing_file_type_atom: return "The required file type atom is missing.";
    case CorruptMediaFindingCode::invalid_file_type_atom: return "The file type atom has invalid framing or contents.";
    case CorruptMediaFindingCode::missing_movie_index: return "The movie index atom is missing.";
    case CorruptMediaFindingCode::duplicate_movie_index: return "More than one movie index atom was found.";
    case CorruptMediaFindingCode::missing_media_data: return "No media data atom was found.";
    case CorruptMediaFindingCode::empty_media_data: return "A media data atom contains no payload bytes.";
    case CorruptMediaFindingCode::missing_movie_header: return "The movie header atom is missing or malformed.";
    case CorruptMediaFindingCode::invalid_movie_timescale: return "The movie time scale is zero or invalid.";
    case CorruptMediaFindingCode::missing_track_metadata: return "A track is missing required media metadata.";
    case CorruptMediaFindingCode::missing_media_header: return "A track media header atom is missing or malformed.";
    case CorruptMediaFindingCode::invalid_media_timescale: return "A track media time scale is zero or invalid.";
    case CorruptMediaFindingCode::missing_handler_atom: return "A track handler atom is missing or malformed.";
    case CorruptMediaFindingCode::missing_media_information: return "A track media information atom is missing.";
    case CorruptMediaFindingCode::missing_sample_table: return "A track sample table atom is missing.";
    case CorruptMediaFindingCode::missing_sample_description: return "A track sample description table is missing or malformed.";
    case CorruptMediaFindingCode::missing_time_to_sample: return "A track time-to-sample index is missing or malformed.";
    case CorruptMediaFindingCode::missing_sample_to_chunk: return "A track sample-to-chunk index is missing or malformed.";
    case CorruptMediaFindingCode::missing_sample_size: return "A track sample-size index is missing or malformed.";
    case CorruptMediaFindingCode::missing_chunk_offset: return "A track chunk-offset index is missing or malformed.";
    case CorruptMediaFindingCode::malformed_table: return "A sample index table has invalid framing or values.";
    case CorruptMediaFindingCode::table_limit_reached: return "A sample index table exceeds the configured entry limit.";
    case CorruptMediaFindingCode::invalid_timestamp_delta: return "A non-empty sample run has a zero timestamp delta.";
    case CorruptMediaFindingCode::timestamp_sample_count_mismatch: return "Timestamp and sample-size indexes describe different sample counts.";
    case CorruptMediaFindingCode::media_duration_mismatch: return "The media header duration disagrees with its sample timing index.";
    case CorruptMediaFindingCode::chunk_table_mismatch: return "Sample-to-chunk entries are invalid or do not cover the chunk index.";
    case CorruptMediaFindingCode::invalid_sample_description_index: return "A chunk references a missing sample description.";
    case CorruptMediaFindingCode::sample_chunk_count_mismatch: return "The chunk index does not map exactly to the declared samples.";
    case CorruptMediaFindingCode::chunk_outside_media_data: return "A chunk offset does not point into a media data payload.";
    case CorruptMediaFindingCode::sample_range_outside_media_data: return "A chunk's sample bytes extend outside media data.";
    case CorruptMediaFindingCode::track_limit_reached: return "The configured track scan limit was reached.";
    case CorruptMediaFindingCode::malformed_fragment_header: return "A movie fragment header is missing or malformed.";
    case CorruptMediaFindingCode::missing_fragment_track_id: return "A fragment track header has no valid track identifier.";
    case CorruptMediaFindingCode::unknown_fragment_track_id: return "A movie fragment references a track absent from the movie header.";
    case CorruptMediaFindingCode::missing_fragment_decode_time: return "A fragment track is missing a valid decode-time base.";
    case CorruptMediaFindingCode::missing_fragment_run: return "A fragment track has no sample run index.";
    case CorruptMediaFindingCode::malformed_fragment_run: return "A fragment sample run has invalid framing or values.";
    case CorruptMediaFindingCode::fragment_sample_limit_reached: return "The configured fragmented sample limit was reached.";
    case CorruptMediaFindingCode::fragment_sequence_discontinuity: return "Movie fragment sequence numbers are not consecutive.";
    case CorruptMediaFindingCode::fragment_decode_time_discontinuity: return "A fragment decode-time base is discontinuous for its track.";
    case CorruptMediaFindingCode::fragment_run_outside_media_data: return "A fragment sample run does not fit within a media data payload.";
    case CorruptMediaFindingCode::missing_fragment_movie_defaults: return "A fragment sample run has no usable default duration or size.";
    }
    return "A media structure issue was detected.";
}

std::optional<std::uint32_t> parse_track_id(std::string_view bytes, const Box& box) {
    if (box.end - box.payload < 4U) return std::nullopt;
    const auto version = static_cast<unsigned char>(bytes[box.payload]);
    const auto offset = version == 0U ? 12U : (version == 1U ? 20U : 0U);
    if (offset == 0U || box.end - box.payload < offset + 4U) return std::nullopt;
    const auto id = read_be32(bytes, box.payload + offset);
    if (id == 0U) return std::nullopt;
    return id;
}

bool is_container(std::string_view type) {
    return type == "moov" || type == "trak" || type == "mdia" || type == "minf" || type == "stbl" ||
           type == "edts" || type == "dinf" || type == "udta" || type == "mvex" || type == "moof" ||
           type == "traf" || type == "mfra" || type == "sinf" || type == "schi" || type == "ipro" ||
           type == "tref" || type == "meco" || type == "mere" || type == "hnti" || type == "hinf";
}

bool contains_type(const std::vector<Box>& boxes, std::optional<std::size_t> parent, std::string_view type) {
    return std::any_of(boxes.begin(), boxes.end(), [&](const Box& box) {
        return box.parent == parent && box.type == type;
    });
}

std::vector<std::size_t> children_of(const std::vector<Box>& boxes, std::optional<std::size_t> parent,
                                     std::string_view type) {
    std::vector<std::size_t> found;
    for (std::size_t i = 0U; i < boxes.size(); ++i) {
        if (boxes[i].parent == parent && boxes[i].type == type) found.push_back(i);
    }
    return found;
}

std::optional<std::uint64_t> read_duration(std::string_view bytes, const Box& box, bool movie_header,
                                           bool& version_valid, std::optional<std::uint32_t>& timescale) {
    const auto payload_size = box.end - box.payload;
    if (payload_size < 4U) {
        version_valid = false;
        return std::nullopt;
    }
    const auto version = static_cast<unsigned char>(bytes[box.payload]);
    std::size_t time_offset{};
    std::size_t duration_offset{};
    std::size_t duration_width{};
    std::size_t minimum_size{};
    if (version == 0U) {
        time_offset = 12U;
        duration_offset = 16U;
        duration_width = 4U;
        minimum_size = movie_header ? 100U : 24U;
    } else if (version == 1U) {
        time_offset = 20U;
        duration_offset = 24U;
        duration_width = 8U;
        minimum_size = movie_header ? 112U : 36U;
    } else {
        version_valid = false;
        return std::nullopt;
    }
    if (payload_size < minimum_size || payload_size < duration_offset + duration_width) {
        version_valid = false;
        return std::nullopt;
    }
    timescale = read_be32(bytes, box.payload + time_offset);
    if (duration_width == 4U) return read_be32(bytes, box.payload + duration_offset);
    return read_be64(bytes, box.payload + duration_offset);
}

bool parse_file_type(std::string_view bytes, const Box& box) {
    const auto size = box.end - box.payload;
    return size >= 8U && ((size - 8U) % 4U) == 0U;
}

std::optional<std::uint32_t> parse_sample_description_count(std::string_view bytes, const Box& box) {
    if (box.end - box.payload < 8U) return std::nullopt;
    const auto count = read_be32(bytes, box.payload + 4U);
    std::size_t cursor = box.payload + 8U;
    std::size_t read_count = 0U;
    while (cursor < box.end && read_count < count) {
        if (box.end - cursor < 8U) return std::nullopt;
        const auto size32 = read_be32(bytes, cursor);
        std::uint64_t size = size32;
        std::size_t header_size = 8U;
        if (size32 == 1U) {
            if (box.end - cursor < 16U) return std::nullopt;
            size = read_be64(bytes, cursor + 8U);
            header_size = 16U;
        } else if (size32 == 0U) {
            return std::nullopt;
        }
        if (size < header_size || size > box.end - cursor) return std::nullopt;
        cursor += static_cast<std::size_t>(size);
        ++read_count;
    }
    if (read_count != count || cursor != box.end) return std::nullopt;
    return count;
}

template <typename AddFinding>
TimeTable parse_stts(std::string_view bytes, const Box& box, std::size_t max_entries, std::size_t track,
                     AddFinding&& add_finding) {
    TimeTable table{true, false, 0U, 0U};
    if (box.end - box.payload < 8U) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    const auto count = read_be32(bytes, box.payload + 4U);
    if (count > max_entries) {
        add_finding(CorruptMediaFindingCode::table_limit_reached, CorruptMediaSeverity::warning, track, box.start);
        return table;
    }
    const auto available = box.end - (box.payload + 8U);
    if (static_cast<std::uint64_t>(count) * 8U > available) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    table.valid = true;
    for (std::uint32_t i = 0U; i < count; ++i) {
        const auto offset = box.payload + 8U + static_cast<std::size_t>(i) * 8U;
        const auto samples = read_be32(bytes, offset);
        const auto delta = read_be32(bytes, offset + 4U);
        std::uint64_t next{};
        if (samples == 0U || !checked_add(table.sample_count, samples, next)) {
            table.valid = false;
            add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
            return table;
        }
        table.sample_count = next;
        if (delta == 0U) {
            add_finding(CorruptMediaFindingCode::invalid_timestamp_delta, CorruptMediaSeverity::error, track,
                        offset + 4U);
        }
        std::uint64_t run_duration{};
        if (!checked_multiply(samples, delta, run_duration) || !checked_add(table.duration, run_duration, next)) {
            table.valid = false;
            add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
            return table;
        }
        table.duration = next;
    }
    return table;
}

template <typename AddFinding>
SampleSizes parse_sample_sizes(std::string_view bytes, const Box& box, bool compact, std::size_t max_entries,
                               std::size_t track, AddFinding&& add_finding) {
    SampleSizes table;
    table.present = true;
    if ((!compact && box.end - box.payload < 12U) || (compact && box.end - box.payload < 12U)) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    std::uint32_t sample_count{};
    std::size_t values_begin{};
    unsigned int field_size{};
    if (!compact) {
        table.constant_size = read_be32(bytes, box.payload + 4U);
        sample_count = read_be32(bytes, box.payload + 8U);
        table.constant = table.constant_size != 0U;
        values_begin = box.payload + 12U;
    } else {
        field_size = static_cast<unsigned char>(bytes[box.payload + 7U]);
        sample_count = read_be32(bytes, box.payload + 8U);
        values_begin = box.payload + 12U;
        if (field_size != 4U && field_size != 8U && field_size != 16U) {
            add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
            return table;
        }
    }
    table.count = sample_count;
    if (sample_count > max_entries) {
        add_finding(CorruptMediaFindingCode::table_limit_reached, CorruptMediaSeverity::warning, track, box.start);
        return table;
    }
    if (!compact && table.constant) {
        table.valid = true;
        return table;
    }
    const std::uint64_t required = compact ? (static_cast<std::uint64_t>(sample_count) * field_size + 7U) / 8U
                                           : static_cast<std::uint64_t>(sample_count) * 4U;
    if (required > box.end - values_begin) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    table.values.reserve(sample_count);
    if (!compact) {
        for (std::uint32_t i = 0U; i < sample_count; ++i) {
            table.values.push_back(read_be32(bytes, values_begin + static_cast<std::size_t>(i) * 4U));
        }
    } else if (field_size == 4U) {
        for (std::uint32_t i = 0U; i < sample_count; ++i) {
            const auto packed = static_cast<unsigned char>(bytes[values_begin + i / 2U]);
            table.values.push_back(static_cast<std::uint32_t>((i & 1U) == 0U ? packed >> 4U : packed & 0x0FU));
        }
    } else if (field_size == 8U) {
        for (std::uint32_t i = 0U; i < sample_count; ++i) {
            table.values.push_back(static_cast<unsigned char>(bytes[values_begin + i]));
        }
    } else {
        for (std::uint32_t i = 0U; i < sample_count; ++i) {
            table.values.push_back(read_be16(bytes, values_begin + static_cast<std::size_t>(i) * 2U));
        }
    }
    table.valid = true;
    return table;
}

template <typename AddFinding>
StscTable parse_stsc(std::string_view bytes, const Box& box, std::size_t max_entries, std::size_t track,
                     AddFinding&& add_finding) {
    StscTable table{true, false, {}};
    if (box.end - box.payload < 8U) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    const auto count = read_be32(bytes, box.payload + 4U);
    if (count > max_entries) {
        add_finding(CorruptMediaFindingCode::table_limit_reached, CorruptMediaSeverity::warning, track, box.start);
        return table;
    }
    if (static_cast<std::uint64_t>(count) * 12U > box.end - (box.payload + 8U)) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    table.valid = true;
    table.entries.reserve(count);
    for (std::uint32_t i = 0U; i < count; ++i) {
        const auto offset = box.payload + 8U + static_cast<std::size_t>(i) * 12U;
        SampleToChunkEntry entry{read_be32(bytes, offset), read_be32(bytes, offset + 4U), read_be32(bytes, offset + 8U)};
        if (entry.first_chunk == 0U || entry.samples_per_chunk == 0U || entry.sample_description_index == 0U ||
            (!table.entries.empty() && entry.first_chunk <= table.entries.back().first_chunk)) {
            table.valid = false;
            add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, offset);
            return table;
        }
        table.entries.push_back(entry);
    }
    return table;
}

template <typename AddFinding>
OffsetTable parse_offsets(std::string_view bytes, const Box& box, bool wide, std::size_t max_entries,
                          std::size_t track, AddFinding&& add_finding) {
    OffsetTable table{true, false, {}};
    if (box.end - box.payload < 8U) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    const auto count = read_be32(bytes, box.payload + 4U);
    const auto width = wide ? 8U : 4U;
    if (count > max_entries) {
        add_finding(CorruptMediaFindingCode::table_limit_reached, CorruptMediaSeverity::warning, track, box.start);
        return table;
    }
    if (static_cast<std::uint64_t>(count) * width > box.end - (box.payload + 8U)) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return table;
    }
    table.valid = true;
    table.offsets.reserve(count);
    for (std::uint32_t i = 0U; i < count; ++i) {
        const auto offset = box.payload + 8U + static_cast<std::size_t>(i) * width;
        table.offsets.push_back(wide ? read_be64(bytes, offset) : read_be32(bytes, offset));
    }
    return table;
}

template <typename AddFinding>
bool validate_composition_offsets(std::string_view bytes, const Box& box, std::uint64_t expected_samples,
                                  std::size_t max_entries, std::size_t track, AddFinding&& add_finding) {
    if (box.end - box.payload < 8U) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return false;
    }
    const auto version = static_cast<unsigned char>(bytes[box.payload]);
    if (version > 1U) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return false;
    }
    const auto count = read_be32(bytes, box.payload + 4U);
    if (count > max_entries) {
        add_finding(CorruptMediaFindingCode::table_limit_reached, CorruptMediaSeverity::warning, track, box.start);
        return false;
    }
    if (static_cast<std::uint64_t>(count) * 8U > box.end - (box.payload + 8U)) {
        add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
        return false;
    }
    std::uint64_t total = 0U;
    for (std::uint32_t i = 0U; i < count; ++i) {
        const auto samples = read_be32(bytes, box.payload + 8U + static_cast<std::size_t>(i) * 8U);
        std::uint64_t next{};
        if (samples == 0U || !checked_add(total, samples, next)) {
            add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error, track, box.start);
            return false;
        }
        total = next;
    }
    if (total != expected_samples) {
        add_finding(CorruptMediaFindingCode::timestamp_sample_count_mismatch, CorruptMediaSeverity::error, track,
                    box.start);
        return false;
    }
    return true;
}

bool offset_in_media(std::uint64_t offset, const std::vector<MediaRange>& media) {
    return std::any_of(media.begin(), media.end(), [&](const MediaRange& range) {
        return offset >= range.begin && offset < range.end;
    });
}

bool range_in_media(std::uint64_t offset, std::uint64_t size, const std::vector<MediaRange>& media) {
    std::uint64_t end{};
    if (!checked_add(offset, size, end)) return false;
    return std::any_of(media.begin(), media.end(), [&](const MediaRange& range) {
        return offset >= range.begin && end <= range.end;
    });
}

} // namespace

OperationResult<CorruptMediaTriageReport> triage_corrupt_media(std::string_view bytes,
                                                               const CorruptMediaTriageOptions& options,
                                                               std::stop_token cancellation) {
    if (bytes.empty()) return OperationError{OperationErrorCode::invalid_input, "Input is empty."};
    const auto maximum_input = std::min(options.maximum_input_bytes, kCorruptMediaTriageMaximumInputBytes);
    if (bytes.size() > maximum_input) {
        return OperationError{OperationErrorCode::invalid_input, "Input exceeds the configured size limit."};
    }
    if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};

    const auto maximum_boxes = std::min(options.maximum_boxes, kCorruptMediaTriageMaximumBoxes);
    const auto maximum_tracks = std::min(options.maximum_tracks, kCorruptMediaTriageMaximumTracks);
    const auto maximum_depth = std::min(options.maximum_depth, kCorruptMediaTriageMaximumDepth);
    const auto maximum_entries = std::min(options.maximum_table_entries, kCorruptMediaTriageMaximumTableEntries);
    CorruptMediaTriageReport report;
    report.input_bytes = bytes.size();
    std::vector<Box> boxes;
    std::vector<BoxRange> pending{{0U, bytes.size(), std::nullopt, 0U}};
    bool recognized_signature = false;

    auto add_finding = [&](CorruptMediaFindingCode code, CorruptMediaSeverity severity,
                           std::optional<std::size_t> track = std::nullopt,
                           std::optional<std::size_t> offset = std::nullopt) {
        if (code == CorruptMediaFindingCode::table_limit_reached) report.coverage_complete = false;
        if (report.findings.size() >= kMaximumFindings) {
            report.coverage_complete = false;
            return;
        }
        report.findings.push_back(CorruptMediaFinding{code, severity, track, offset, std::string(code_message(code))});
    };

    while (!pending.empty()) {
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
        const auto range = pending.back();
        pending.pop_back();
        std::size_t cursor = range.begin;
        while (cursor < range.end) {
            if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
            if (boxes.size() >= maximum_boxes) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::box_limit_reached, CorruptMediaSeverity::warning,
                            std::nullopt, cursor);
                break;
            }
            const auto remaining = range.end - cursor;
            if (remaining < 8U) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::malformed_box_header, CorruptMediaSeverity::error,
                            std::nullopt, cursor);
                break;
            }
            const auto size32 = read_be32(bytes, cursor);
            const std::string type(bytes.substr(cursor + 4U, 4U));
            if (!range.parent && (type == "ftyp" || type == "moov" || type == "mdat" || type == "moof")) {
                recognized_signature = true;
            }
            std::uint64_t declared_size = size32;
            std::size_t header_size = 8U;
            if (size32 == 1U) {
                if (remaining < 16U) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::malformed_box_header, CorruptMediaSeverity::error,
                                std::nullopt, cursor);
                    break;
                }
                declared_size = read_be64(bytes, cursor + 8U);
                header_size = 16U;
            }
            if (type == "uuid") header_size += 16U;
            if (header_size > remaining || (size32 != 0U && declared_size < header_size)) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::malformed_box_header, CorruptMediaSeverity::error,
                            std::nullopt, cursor);
                break;
            }
            if (size32 == 0U) declared_size = remaining;
            if (declared_size > remaining) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::truncated_box, CorruptMediaSeverity::error,
                            std::nullopt, cursor);
                break;
            }
            const auto box_size = static_cast<std::size_t>(declared_size);
            const auto index = boxes.size();
            boxes.push_back(Box{type, cursor, cursor + header_size, cursor + box_size, range.parent, {}});
            if (range.parent) boxes[*range.parent].children.push_back(index);
            ++report.boxes_examined;

            std::size_t child_begin = cursor + header_size;
            bool container = is_container(type);
            if (type == "meta") {
                container = true;
                if (boxes[index].end - child_begin < 4U) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::malformed_box_header, CorruptMediaSeverity::error,
                                std::nullopt, cursor);
                    container = false;
                } else {
                    child_begin += 4U; // FullBox version and flags.
                }
            }
            if (container && child_begin < boxes[index].end) {
                if (range.depth >= maximum_depth) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::nesting_limit_reached, CorruptMediaSeverity::warning,
                                std::nullopt, cursor);
                } else {
                    pending.push_back(BoxRange{child_begin, boxes[index].end, index, range.depth + 1U});
                }
            }
            cursor += box_size;
        }
    }

    const bool has_root_moov = contains_type(boxes, std::nullopt, "moov");
    const bool has_root_mdat = contains_type(boxes, std::nullopt, "mdat");
    const bool has_root_ftyp = contains_type(boxes, std::nullopt, "ftyp");
    if (!recognized_signature && !has_root_ftyp && !has_root_moov && !has_root_mdat) {
        // A damaged first box can still be recognized from its intact four-character type.
        if (bytes.size() >= 8U) {
            const auto type = bytes.substr(4U, 4U);
            recognized_signature = type == "ftyp" || type == "moov" || type == "mdat";
        }
    }
    if (!recognized_signature && !has_root_ftyp && !has_root_moov && !has_root_mdat) {
        return OperationError{OperationErrorCode::unsupported, "Input is not a recognized ISO Base Media file."};
    }
    report.recognized = true;
    report.format = CorruptMediaFormat::iso_base_media;

    const auto root_ftypes = children_of(boxes, std::nullopt, "ftyp");
    const auto root_moovs = children_of(boxes, std::nullopt, "moov");
    const auto root_mdats = children_of(boxes, std::nullopt, "mdat");
    if (root_ftypes.empty()) {
        add_finding(CorruptMediaFindingCode::missing_file_type_atom, CorruptMediaSeverity::warning);
    } else {
        for (const auto i : root_ftypes) {
            if (!parse_file_type(bytes, boxes[i])) {
                add_finding(CorruptMediaFindingCode::invalid_file_type_atom, CorruptMediaSeverity::error,
                            std::nullopt, boxes[i].start);
            }
        }
    }
    if (root_moovs.empty()) {
        add_finding(CorruptMediaFindingCode::missing_movie_index, CorruptMediaSeverity::error);
    } else if (root_moovs.size() > 1U) {
        add_finding(CorruptMediaFindingCode::duplicate_movie_index, CorruptMediaSeverity::error,
                    std::nullopt, boxes[root_moovs[1U]].start);
    }

    std::vector<MediaRange> media_ranges;
    for (const auto i : root_mdats) {
        const auto& box = boxes[i];
        media_ranges.push_back(MediaRange{box.payload, box.end});
        if (box.payload == box.end) {
            add_finding(CorruptMediaFindingCode::empty_media_data, CorruptMediaSeverity::warning,
                        std::nullopt, box.start);
        }
    }
    if (root_mdats.empty()) add_finding(CorruptMediaFindingCode::missing_media_data, CorruptMediaSeverity::error);

    for (const auto moov_index : root_moovs) {
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
        const auto movie_headers = children_of(boxes, moov_index, "mvhd");
        if (movie_headers.empty()) {
            add_finding(CorruptMediaFindingCode::missing_movie_header, CorruptMediaSeverity::error,
                        std::nullopt, boxes[moov_index].start);
        } else {
            bool valid = true;
            std::optional<std::uint32_t> scale;
            const auto duration = read_duration(bytes, boxes[movie_headers.front()], true, valid, scale);
            if (!valid || !duration) {
                add_finding(CorruptMediaFindingCode::missing_movie_header, CorruptMediaSeverity::error,
                            std::nullopt, boxes[movie_headers.front()].start);
            } else if (!scale || *scale == 0U) {
                add_finding(CorruptMediaFindingCode::invalid_movie_timescale, CorruptMediaSeverity::error,
                            std::nullopt, boxes[movie_headers.front()].start);
            }
        }

        const auto track_boxes = children_of(boxes, moov_index, "trak");
        const auto track_count = std::min(track_boxes.size(), maximum_tracks);
        if (track_boxes.size() > maximum_tracks) {
            report.coverage_complete = false;
            add_finding(CorruptMediaFindingCode::track_limit_reached, CorruptMediaSeverity::warning,
                        std::nullopt, boxes[track_boxes[track_count]].start);
        }
        for (std::size_t track_pos = 0U; track_pos < track_count; ++track_pos) {
            if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
            const auto track_box = track_boxes[track_pos];
            const auto track_number = report.tracks_examined + 1U;
            ++report.tracks_examined;
            CorruptMediaTrackSummary summary;
            summary.index = track_number;
            const auto track_headers = children_of(boxes, track_box, "tkhd");
            if (!track_headers.empty()) {
                summary.track_id = parse_track_id(bytes, boxes[track_headers.front()]);
                if (!summary.track_id) {
                    add_finding(CorruptMediaFindingCode::missing_track_metadata, CorruptMediaSeverity::error,
                                track_number, boxes[track_headers.front()].start);
                }
            } else {
                add_finding(CorruptMediaFindingCode::missing_track_metadata, CorruptMediaSeverity::error,
                            track_number, boxes[track_box].start);
            }

            const auto mdias = children_of(boxes, track_box, "mdia");
            if (mdias.empty()) {
                add_finding(CorruptMediaFindingCode::missing_track_metadata, CorruptMediaSeverity::error,
                            track_number, boxes[track_box].start);
                report.tracks.push_back(std::move(summary));
                continue;
            }
            const auto mdia = mdias.front();
            const auto mdhds = children_of(boxes, mdia, "mdhd");
            std::optional<std::uint64_t> media_duration;
            if (mdhds.empty()) {
                add_finding(CorruptMediaFindingCode::missing_media_header, CorruptMediaSeverity::error,
                            track_number, boxes[mdia].start);
            } else {
                bool valid = true;
                std::optional<std::uint32_t> scale;
                media_duration = read_duration(bytes, boxes[mdhds.front()], false, valid, scale);
                if (!valid || !media_duration) {
                    add_finding(CorruptMediaFindingCode::missing_media_header, CorruptMediaSeverity::error,
                                track_number, boxes[mdhds.front()].start);
                } else if (!scale || *scale == 0U) {
                    add_finding(CorruptMediaFindingCode::invalid_media_timescale, CorruptMediaSeverity::error,
                                track_number, boxes[mdhds.front()].start);
                } else {
                    summary.media_time_scale = *scale;
                    summary.media_duration = *media_duration;
                }
            }
            const auto handlers = children_of(boxes, mdia, "hdlr");
            if (handlers.empty() || boxes[handlers.front()].end - boxes[handlers.front()].payload < 24U) {
                add_finding(CorruptMediaFindingCode::missing_handler_atom, CorruptMediaSeverity::error,
                            track_number, handlers.empty() ? boxes[mdia].start : boxes[handlers.front()].start);
            }

            const auto minfs = children_of(boxes, mdia, "minf");
            if (minfs.empty()) {
                add_finding(CorruptMediaFindingCode::missing_media_information, CorruptMediaSeverity::error,
                            track_number, boxes[mdia].start);
                report.tracks.push_back(std::move(summary));
                continue;
            }
            const auto stbls = children_of(boxes, minfs.front(), "stbl");
            if (stbls.empty()) {
                add_finding(CorruptMediaFindingCode::missing_sample_table, CorruptMediaSeverity::error,
                            track_number, boxes[minfs.front()].start);
                report.tracks.push_back(std::move(summary));
                continue;
            }
            const auto stbl = stbls.front();
            const auto descriptions = children_of(boxes, stbl, "stsd");
            std::optional<std::uint32_t> description_count;
            if (descriptions.empty() || !(description_count = parse_sample_description_count(bytes, boxes[descriptions.front()]))) {
                add_finding(CorruptMediaFindingCode::missing_sample_description, CorruptMediaSeverity::error,
                            track_number, descriptions.empty() ? boxes[stbl].start : boxes[descriptions.front()].start);
            }

            const auto stts_boxes = children_of(boxes, stbl, "stts");
            TimeTable timestamps;
            if (stts_boxes.empty()) {
                add_finding(CorruptMediaFindingCode::missing_time_to_sample, CorruptMediaSeverity::error,
                            track_number, boxes[stbl].start);
            } else {
                timestamps = parse_stts(bytes, boxes[stts_boxes.front()], maximum_entries, track_number, add_finding);
                if (!timestamps.valid) add_finding(CorruptMediaFindingCode::missing_time_to_sample,
                                                   CorruptMediaSeverity::error, track_number,
                                                   boxes[stts_boxes.front()].start);
                else summary.indexed_sample_duration = timestamps.duration;
            }

            const auto stsz_boxes = children_of(boxes, stbl, "stsz");
            const auto stz2_boxes = children_of(boxes, stbl, "stz2");
            SampleSizes sizes;
            if (stsz_boxes.empty() && stz2_boxes.empty()) {
                add_finding(CorruptMediaFindingCode::missing_sample_size, CorruptMediaSeverity::error,
                            track_number, boxes[stbl].start);
            } else {
                const auto& size_box = boxes[stsz_boxes.empty() ? stz2_boxes.front() : stsz_boxes.front()];
                sizes = parse_sample_sizes(bytes, size_box, stsz_boxes.empty(), maximum_entries, track_number,
                                           add_finding);
                if (!sizes.valid) add_finding(CorruptMediaFindingCode::missing_sample_size,
                                              CorruptMediaSeverity::error, track_number, size_box.start);
                else summary.sample_count = sizes.count;
            }
            if (timestamps.valid && sizes.valid && timestamps.sample_count != sizes.count) {
                add_finding(CorruptMediaFindingCode::timestamp_sample_count_mismatch, CorruptMediaSeverity::error,
                            track_number, boxes[stbl].start);
            }
            if (timestamps.valid && media_duration && summary.media_time_scale &&
                !contains_type(boxes, track_box, "edts") && timestamps.duration != *media_duration) {
                add_finding(CorruptMediaFindingCode::media_duration_mismatch, CorruptMediaSeverity::warning,
                            track_number, boxes[mdhds.front()].start);
            }
            bool auxiliary_indexes_valid = true;
            const auto ctts_boxes = children_of(boxes, stbl, "ctts");
            if (!ctts_boxes.empty() && timestamps.valid) {
                auxiliary_indexes_valid = validate_composition_offsets(
                    bytes, boxes[ctts_boxes.front()], timestamps.sample_count, maximum_entries, track_number,
                    add_finding);
            }

            const auto stsc_boxes = children_of(boxes, stbl, "stsc");
            StscTable mapping;
            if (stsc_boxes.empty()) {
                add_finding(CorruptMediaFindingCode::missing_sample_to_chunk, CorruptMediaSeverity::error,
                            track_number, boxes[stbl].start);
            } else {
                mapping = parse_stsc(bytes, boxes[stsc_boxes.front()], maximum_entries, track_number, add_finding);
                if (!mapping.valid) add_finding(CorruptMediaFindingCode::missing_sample_to_chunk,
                                                CorruptMediaSeverity::error, track_number,
                                                boxes[stsc_boxes.front()].start);
            }

            const auto stco_boxes = children_of(boxes, stbl, "stco");
            const auto co64_boxes = children_of(boxes, stbl, "co64");
            OffsetTable offsets;
            if (stco_boxes.empty() && co64_boxes.empty()) {
                add_finding(CorruptMediaFindingCode::missing_chunk_offset, CorruptMediaSeverity::error,
                            track_number, boxes[stbl].start);
            } else {
                const bool wide = stco_boxes.empty();
                const auto& offset_box = boxes[wide ? co64_boxes.front() : stco_boxes.front()];
                offsets = parse_offsets(bytes, offset_box, wide, maximum_entries, track_number, add_finding);
                if (!offsets.valid) add_finding(CorruptMediaFindingCode::missing_chunk_offset,
                                                CorruptMediaSeverity::error, track_number, offset_box.start);
                else summary.chunk_count = offsets.offsets.size();
            }

            const auto sync_boxes = children_of(boxes, stbl, "stss");
            if (!sync_boxes.empty()) {
                const auto& sync = boxes[sync_boxes.front()];
                if (sync.end - sync.payload < 8U) {
                    auxiliary_indexes_valid = false;
                    add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error,
                                track_number, sync.start);
                } else {
                    const auto sync_count = read_be32(bytes, sync.payload + 4U);
                    if (sync_count > maximum_entries || static_cast<std::uint64_t>(sync_count) * 4U >
                                                         sync.end - (sync.payload + 8U)) {
                        auxiliary_indexes_valid = false;
                        add_finding(sync_count > maximum_entries ? CorruptMediaFindingCode::table_limit_reached
                                                                 : CorruptMediaFindingCode::malformed_table,
                                    CorruptMediaSeverity::error, track_number, sync.start);
                    } else {
                        std::uint32_t previous = 0U;
                        for (std::uint32_t i = 0U; i < sync_count; ++i) {
                            const auto sample = read_be32(bytes, sync.payload + 8U + static_cast<std::size_t>(i) * 4U);
                            if (sample == 0U || sample <= previous || (sizes.valid && sample > sizes.count)) {
                                auxiliary_indexes_valid = false;
                                add_finding(CorruptMediaFindingCode::malformed_table, CorruptMediaSeverity::error,
                                            track_number, sync.start);
                                break;
                            }
                            previous = sample;
                        }
                    }
                }
            }

            bool sample_mapping_complete = false;
            if (mapping.valid && offsets.valid && sizes.valid) {
                const auto chunk_count = offsets.offsets.size();
                std::uint64_t mapped_samples = 0U;
                std::size_t mapping_index = 0U;
                bool mapping_ok = true;
                for (std::size_t chunk = 1U; chunk <= chunk_count; ++chunk) {
                    if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled,
                                                                             "Operation cancelled."};
                    while (mapping_index + 1U < mapping.entries.size() &&
                           mapping.entries[mapping_index + 1U].first_chunk <= chunk) {
                        ++mapping_index;
                    }
                    if (mapping.entries.empty() || mapping.entries.front().first_chunk != 1U) {
                        mapping_ok = false;
                        break;
                    }
                    const auto& entry = mapping.entries[mapping_index];
                    if (entry.sample_description_index > description_count.value_or(0U)) {
                        add_finding(CorruptMediaFindingCode::invalid_sample_description_index,
                                    CorruptMediaSeverity::error, track_number,
                                    boxes[stsc_boxes.front()].start);
                        mapping_ok = false;
                        break;
                    }
                    std::uint64_t next_mapped{};
                    if (!checked_add(mapped_samples, entry.samples_per_chunk, next_mapped) ||
                        next_mapped > sizes.count) {
                        mapping_ok = false;
                        break;
                    }
                    std::uint64_t chunk_bytes{};
                    if (sizes.constant) {
                        if (!checked_multiply(entry.samples_per_chunk, sizes.constant_size, chunk_bytes)) {
                            mapping_ok = false;
                            break;
                        }
                    } else {
                        for (std::uint32_t sample_in_chunk = 0U; sample_in_chunk < entry.samples_per_chunk;
                             ++sample_in_chunk) {
                            const auto sample_index = mapped_samples + sample_in_chunk;
                            std::uint64_t next_bytes{};
                            if (!checked_add(chunk_bytes, sizes.values[static_cast<std::size_t>(sample_index)],
                                             next_bytes)) {
                                mapping_ok = false;
                                break;
                            }
                            chunk_bytes = next_bytes;
                        }
                        if (!mapping_ok) break;
                    }
                    const auto chunk_offset = offsets.offsets[chunk - 1U];
                    if (!offset_in_media(chunk_offset, media_ranges)) {
                        add_finding(CorruptMediaFindingCode::chunk_outside_media_data,
                                    CorruptMediaSeverity::error, track_number,
                                    static_cast<std::size_t>(std::min<std::uint64_t>(chunk_offset, bytes.size())));
                        mapping_ok = false;
                        break;
                    }
                    if (!range_in_media(chunk_offset, chunk_bytes, media_ranges)) {
                        add_finding(CorruptMediaFindingCode::sample_range_outside_media_data,
                                    CorruptMediaSeverity::error, track_number,
                                    static_cast<std::size_t>(std::min<std::uint64_t>(chunk_offset, bytes.size())));
                        mapping_ok = false;
                        break;
                    }
                    mapped_samples = next_mapped;
                }
                if (mapping_ok && mapped_samples != sizes.count) {
                    add_finding(CorruptMediaFindingCode::sample_chunk_count_mismatch,
                                CorruptMediaSeverity::error, track_number, boxes[stbl].start);
                } else if (mapping_ok) {
                    sample_mapping_complete = true;
                } else if (offsets.offsets.size() != 0U || sizes.count != 0U) {
                    add_finding(CorruptMediaFindingCode::chunk_table_mismatch,
                                CorruptMediaSeverity::error, track_number, boxes[stbl].start);
                }
            }
            summary.sample_index_complete = timestamps.valid && sizes.valid && mapping.valid && offsets.valid &&
                                            auxiliary_indexes_valid && sample_mapping_complete &&
                                            description_count.has_value();
            report.tracks.push_back(std::move(summary));
        }
    }

    const auto movie_fragments = children_of(boxes, std::nullopt, "moof");
    report.movie_fragments_examined = movie_fragments.size();
    if (!movie_fragments.empty()) {
        std::vector<FragmentDefaults> movie_defaults;
        for (const auto moov_index : root_moovs) {
            for (const auto mvex_index : children_of(boxes, moov_index, "mvex")) {
                for (const auto trex_index : children_of(boxes, mvex_index, "trex")) {
                    const auto& trex = boxes[trex_index];
                    if (trex.end - trex.payload < 24U || static_cast<unsigned char>(bytes[trex.payload]) != 0U) {
                        report.coverage_complete = false;
                        add_finding(CorruptMediaFindingCode::malformed_fragment_header,
                                    CorruptMediaSeverity::error, std::nullopt, trex.start);
                        continue;
                    }
                    FragmentDefaults defaults{read_be32(bytes, trex.payload + 4U),
                                              read_be32(bytes, trex.payload + 12U),
                                              read_be32(bytes, trex.payload + 16U)};
                    if (defaults.track_id == 0U ||
                        std::any_of(movie_defaults.begin(), movie_defaults.end(), [&](const auto& existing) {
                            return existing.track_id == defaults.track_id;
                        })) {
                        report.coverage_complete = false;
                        add_finding(CorruptMediaFindingCode::malformed_fragment_header,
                                    CorruptMediaSeverity::error, std::nullopt, trex.start);
                        continue;
                    }
                    movie_defaults.push_back(defaults);
                }
            }
        }

        struct TrackFragmentState {
            std::uint64_t sample_count{};
            std::optional<std::uint64_t> expected_decode_time;
            bool complete{true};
        };
        std::vector<TrackFragmentState> fragment_states(report.tracks.size());
        std::optional<std::uint32_t> previous_sequence;
        std::size_t total_fragment_samples = 0U;

        for (const auto moof_index : movie_fragments) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
            }
            const auto& moof = boxes[moof_index];
            const auto movie_headers = children_of(boxes, moof_index, "mfhd");
            if (movie_headers.size() != 1U || boxes[movie_headers.front()].end - boxes[movie_headers.front()].payload < 8U ||
                static_cast<unsigned char>(bytes[boxes[movie_headers.front()].payload]) != 0U) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::malformed_fragment_header, CorruptMediaSeverity::error,
                            std::nullopt, moof.start);
            } else {
                const auto sequence = read_be32(bytes, boxes[movie_headers.front()].payload + 4U);
                if (sequence == 0U) {
                    add_finding(CorruptMediaFindingCode::malformed_fragment_header, CorruptMediaSeverity::error,
                                std::nullopt, boxes[movie_headers.front()].start);
                }
                if (previous_sequence && sequence != static_cast<std::uint32_t>(*previous_sequence + 1U)) {
                    add_finding(CorruptMediaFindingCode::fragment_sequence_discontinuity,
                                CorruptMediaSeverity::warning, std::nullopt, boxes[movie_headers.front()].start);
                }
                previous_sequence = sequence;
            }

            const auto trafs = children_of(boxes, moof_index, "traf");
            if (trafs.empty()) {
                report.coverage_complete = false;
                add_finding(CorruptMediaFindingCode::missing_fragment_run, CorruptMediaSeverity::error,
                            std::nullopt, moof.start);
                continue;
            }
            std::optional<std::uint64_t> previous_traf_data_end;
            for (std::size_t traf_position = 0U; traf_position < trafs.size(); ++traf_position) {
                if (cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
                }
                const auto traf_index = trafs[traf_position];
                const auto& traf = boxes[traf_index];
                const auto tfhd_boxes = children_of(boxes, traf_index, "tfhd");
                if (tfhd_boxes.size() != 1U || boxes[tfhd_boxes.front()].end - boxes[tfhd_boxes.front()].payload < 8U ||
                    static_cast<unsigned char>(bytes[boxes[tfhd_boxes.front()].payload]) != 0U) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::missing_fragment_track_id, CorruptMediaSeverity::error,
                                std::nullopt, traf.start);
                    continue;
                }

                const auto& tfhd = boxes[tfhd_boxes.front()];
                const auto tfhd_flags = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[tfhd.payload + 1U])) << 16U) |
                                         (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[tfhd.payload + 2U])) << 8U) |
                                         static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[tfhd.payload + 3U]));
                constexpr std::uint32_t kKnownTfhdFlags = 0x03003BU;
                std::size_t tfhd_cursor = tfhd.payload + 8U;
                const auto tfhd_end = tfhd.end;
                const auto track_id = read_be32(bytes, tfhd.payload + 4U);
                bool tfhd_valid = track_id != 0U && (tfhd_flags & ~kKnownTfhdFlags) == 0U;
                std::optional<std::uint64_t> explicit_base_offset;
                std::optional<std::uint32_t> default_duration;
                std::optional<std::uint32_t> default_size;
                if ((tfhd_flags & 0x000001U) != 0U) {
                    if (tfhd_end - tfhd_cursor < 8U) tfhd_valid = false;
                    else {
                        explicit_base_offset = read_be64(bytes, tfhd_cursor);
                        tfhd_cursor += 8U;
                    }
                }
                if ((tfhd_flags & 0x000002U) != 0U) {
                    if (tfhd_end - tfhd_cursor < 4U) tfhd_valid = false;
                    else tfhd_cursor += 4U;
                }
                if ((tfhd_flags & 0x000008U) != 0U) {
                    if (tfhd_end - tfhd_cursor < 4U) tfhd_valid = false;
                    else {
                        default_duration = read_be32(bytes, tfhd_cursor);
                        tfhd_cursor += 4U;
                    }
                }
                if ((tfhd_flags & 0x000010U) != 0U) {
                    if (tfhd_end - tfhd_cursor < 4U) tfhd_valid = false;
                    else {
                        default_size = read_be32(bytes, tfhd_cursor);
                        tfhd_cursor += 4U;
                    }
                }
                if ((tfhd_flags & 0x000020U) != 0U) {
                    if (tfhd_end - tfhd_cursor < 4U) tfhd_valid = false;
                    else tfhd_cursor += 4U;
                }
                if (tfhd_cursor != tfhd_end) tfhd_valid = false;
                if (!tfhd_valid) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::malformed_fragment_header,
                                CorruptMediaSeverity::error, std::nullopt, tfhd.start);
                    continue;
                }

                const auto track_it = std::find_if(report.tracks.begin(), report.tracks.end(), [&](const auto& track) {
                    return track.track_id == track_id;
                });
                if (track_it == report.tracks.end()) {
                    report.coverage_complete = false;
                    add_finding(CorruptMediaFindingCode::unknown_fragment_track_id,
                                CorruptMediaSeverity::error, std::nullopt, tfhd.start);
                    continue;
                }
                const auto track_position = static_cast<std::size_t>(std::distance(report.tracks.begin(), track_it));
                auto& state = fragment_states[track_position];
                const auto default_it = std::find_if(movie_defaults.begin(), movie_defaults.end(), [&](const auto& value) {
                    return value.track_id == track_id;
                });
                if (!default_duration && default_it != movie_defaults.end()) default_duration = default_it->sample_duration;
                if (!default_size && default_it != movie_defaults.end()) default_size = default_it->sample_size;

                const auto tfdt_boxes = children_of(boxes, traf_index, "tfdt");
                std::optional<std::uint64_t> decode_time;
                if (tfdt_boxes.size() == 1U) {
                    const auto& tfdt = boxes[tfdt_boxes.front()];
                    const auto version = static_cast<unsigned char>(bytes[tfdt.payload]);
                    if (version == 0U && tfdt.end - tfdt.payload >= 8U) {
                        decode_time = read_be32(bytes, tfdt.payload + 4U);
                    } else if (version == 1U && tfdt.end - tfdt.payload >= 12U) {
                        decode_time = read_be64(bytes, tfdt.payload + 4U);
                    }
                }
                if (!decode_time) {
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::missing_fragment_decode_time,
                                CorruptMediaSeverity::error, track_it->index, traf.start);
                } else if (state.expected_decode_time && *decode_time != *state.expected_decode_time) {
                    add_finding(CorruptMediaFindingCode::fragment_decode_time_discontinuity,
                                CorruptMediaSeverity::warning, track_it->index,
                                tfdt_boxes.empty() ? std::optional<std::size_t>(traf.start)
                                                   : std::optional<std::size_t>(boxes[tfdt_boxes.front()].start));
                }

                const auto runs = children_of(boxes, traf_index, "trun");
                if (runs.empty()) {
                    if ((tfhd_flags & 0x010000U) != 0U) continue;
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::missing_fragment_run,
                                CorruptMediaSeverity::error, track_it->index, traf.start);
                    continue;
                }

                const bool default_base_is_moof = (tfhd_flags & 0x020000U) != 0U;
                std::optional<std::uint64_t> data_base = explicit_base_offset;
                if (!data_base && default_base_is_moof) data_base = moof.start;
                if (!data_base && traf_position == 0U) data_base = moof.start;
                if (!data_base && previous_traf_data_end) data_base = previous_traf_data_end;
                std::optional<std::uint64_t> previous_run_end;
                std::uint64_t fragment_duration = 0U;
                std::uint64_t fragment_samples = 0U;
                bool durations_complete = decode_time.has_value();
                bool sizes_complete = true;
                bool fragment_valid = true;

                for (const auto run_index : runs) {
                    const auto& run = boxes[run_index];
                    if (run.end - run.payload < 8U) {
                        fragment_valid = false;
                        break;
                    }
                    const auto version = static_cast<unsigned char>(bytes[run.payload]);
                    const auto flags = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[run.payload + 1U])) << 16U) |
                                       (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[run.payload + 2U])) << 8U) |
                                       static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[run.payload + 3U]));
                    constexpr std::uint32_t kKnownTrunFlags = 0x000F05U;
                    if (version > 1U || (flags & ~kKnownTrunFlags) != 0U) {
                        fragment_valid = false;
                        break;
                    }
                    const auto sample_count = read_be32(bytes, run.payload + 4U);
                    if ((tfhd_flags & 0x010000U) != 0U && sample_count != 0U) {
                        fragment_valid = false;
                        break;
                    }
                    if (sample_count > maximum_entries || total_fragment_samples > maximum_entries - sample_count) {
                        report.coverage_complete = false;
                        state.complete = false;
                        add_finding(CorruptMediaFindingCode::fragment_sample_limit_reached,
                                    CorruptMediaSeverity::warning, track_it->index, run.start);
                        fragment_valid = false;
                        break;
                    }
                    total_fragment_samples += sample_count;
                    std::size_t cursor = run.payload + 8U;
                    std::optional<std::int32_t> run_data_offset;
                    if ((flags & 0x000001U) != 0U) {
                        if (run.end - cursor < 4U) { fragment_valid = false; break; }
                        run_data_offset = std::bit_cast<std::int32_t>(read_be32(bytes, cursor));
                        cursor += 4U;
                    }
                    if ((flags & 0x000004U) != 0U) {
                        if (run.end - cursor < 4U) { fragment_valid = false; break; }
                        cursor += 4U;
                    }
                    const bool has_duration = (flags & 0x000100U) != 0U;
                    const bool has_size = (flags & 0x000200U) != 0U;
                    const bool has_sample_flags = (flags & 0x000400U) != 0U;
                    const bool has_composition_offset = (flags & 0x000800U) != 0U;
                    const std::size_t fields_per_sample = static_cast<std::size_t>(has_duration) +
                                                          static_cast<std::size_t>(has_size) +
                                                          static_cast<std::size_t>(has_sample_flags) +
                                                          static_cast<std::size_t>(has_composition_offset);
                    if (fields_per_sample != 0U &&
                        static_cast<std::uint64_t>(sample_count) * fields_per_sample * 4U > run.end - cursor) {
                        fragment_valid = false;
                        break;
                    }
                    std::uint64_t run_duration = 0U;
                    std::uint64_t run_size = 0U;
                    bool run_durations_known = true;
                    bool run_sizes_known = true;
                    for (std::uint32_t sample = 0U; sample < sample_count; ++sample) {
                        std::uint32_t duration = default_duration.value_or(0U);
                        std::uint32_t sample_size = default_size.value_or(0U);
                        if (has_duration) { duration = read_be32(bytes, cursor); cursor += 4U; }
                        if (has_size) { sample_size = read_be32(bytes, cursor); cursor += 4U; }
                        if (has_sample_flags) cursor += 4U;
                        if (has_composition_offset) cursor += 4U;
                        if (duration == 0U) run_durations_known = false;
                        else if (!checked_add(run_duration, duration, run_duration)) { fragment_valid = false; break; }
                        if (sample_size == 0U) run_sizes_known = false;
                        else if (!checked_add(run_size, sample_size, run_size)) { fragment_valid = false; break; }
                    }
                    if (!fragment_valid || cursor != run.end) { fragment_valid = false; break; }
                    fragment_samples += sample_count;
                    if (run_durations_known) {
                        if (!checked_add(fragment_duration, run_duration, fragment_duration)) {
                            fragment_valid = false;
                            break;
                        }
                    } else {
                        durations_complete = false;
                    }
                    if (!run_sizes_known) sizes_complete = false;

                    std::optional<std::uint64_t> run_begin;
                    if (run_data_offset && data_base) {
                        if (*run_data_offset >= 0) {
                            std::uint64_t adjusted{};
                            if (checked_add(*data_base, static_cast<std::uint32_t>(*run_data_offset), adjusted)) {
                                run_begin = adjusted;
                            }
                        } else {
                            const auto magnitude = static_cast<std::uint64_t>(-
                                static_cast<std::int64_t>(*run_data_offset));
                            if (*data_base >= magnitude) run_begin = *data_base - magnitude;
                        }
                    } else if (previous_run_end) {
                        run_begin = previous_run_end;
                    }
                    if (run_begin && run_sizes_known) {
                        if (!range_in_media(*run_begin, run_size, media_ranges)) {
                            add_finding(CorruptMediaFindingCode::fragment_run_outside_media_data,
                                        CorruptMediaSeverity::error, track_it->index, run.start);
                            state.complete = false;
                        }
                        std::uint64_t next_end{};
                        if (checked_add(*run_begin, run_size, next_end)) previous_run_end = next_end;
                        else { fragment_valid = false; break; }
                    } else {
                        report.coverage_complete = false;
                        state.complete = false;
                    }
                }

                if (!fragment_valid) {
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::malformed_fragment_run,
                                CorruptMediaSeverity::error, track_it->index, traf.start);
                    continue;
                }
                std::uint64_t updated_count{};
                if (!checked_add(state.sample_count, fragment_samples, updated_count)) {
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::fragment_sample_limit_reached,
                                CorruptMediaSeverity::warning, track_it->index, traf.start);
                } else {
                    state.sample_count = updated_count;
                }
                if (!durations_complete) {
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::missing_fragment_movie_defaults,
                                CorruptMediaSeverity::warning, track_it->index, traf.start);
                } else if (decode_time) {
                    std::uint64_t expected{};
                    if (checked_add(*decode_time, fragment_duration, expected)) state.expected_decode_time = expected;
                    else {
                        report.coverage_complete = false;
                        state.complete = false;
                    }
                }
                if (!sizes_complete) {
                    report.coverage_complete = false;
                    state.complete = false;
                    add_finding(CorruptMediaFindingCode::missing_fragment_movie_defaults,
                                CorruptMediaSeverity::warning, track_it->index, traf.start);
                }
                previous_traf_data_end = previous_run_end;
            }
        }

        for (std::size_t i = 0U; i < report.tracks.size(); ++i) {
            if (fragment_states[i].sample_count != 0U) {
                report.tracks[i].fragment_sample_count = fragment_states[i].sample_count;
                report.tracks[i].fragment_index_complete = fragment_states[i].complete;
            }
        }
    }
    return report;
}

std::string_view to_string(CorruptMediaFormat format) noexcept {
    switch (format) {
    case CorruptMediaFormat::unknown: return "unknown";
    case CorruptMediaFormat::iso_base_media: return "iso_base_media";
    }
    return "unknown";
}

std::string_view to_string(CorruptMediaSeverity severity) noexcept {
    switch (severity) {
    case CorruptMediaSeverity::information: return "information";
    case CorruptMediaSeverity::warning: return "warning";
    case CorruptMediaSeverity::error: return "error";
    }
    return "warning";
}

std::string_view to_string(CorruptMediaFindingCode code) noexcept {
    switch (code) {
    case CorruptMediaFindingCode::malformed_box_header: return "malformed_box_header";
    case CorruptMediaFindingCode::truncated_box: return "truncated_box";
    case CorruptMediaFindingCode::box_limit_reached: return "box_limit_reached";
    case CorruptMediaFindingCode::nesting_limit_reached: return "nesting_limit_reached";
    case CorruptMediaFindingCode::missing_file_type_atom: return "missing_file_type_atom";
    case CorruptMediaFindingCode::invalid_file_type_atom: return "invalid_file_type_atom";
    case CorruptMediaFindingCode::missing_movie_index: return "missing_movie_index";
    case CorruptMediaFindingCode::duplicate_movie_index: return "duplicate_movie_index";
    case CorruptMediaFindingCode::missing_media_data: return "missing_media_data";
    case CorruptMediaFindingCode::empty_media_data: return "empty_media_data";
    case CorruptMediaFindingCode::missing_movie_header: return "missing_movie_header";
    case CorruptMediaFindingCode::invalid_movie_timescale: return "invalid_movie_timescale";
    case CorruptMediaFindingCode::missing_track_metadata: return "missing_track_metadata";
    case CorruptMediaFindingCode::missing_media_header: return "missing_media_header";
    case CorruptMediaFindingCode::invalid_media_timescale: return "invalid_media_timescale";
    case CorruptMediaFindingCode::missing_handler_atom: return "missing_handler_atom";
    case CorruptMediaFindingCode::missing_media_information: return "missing_media_information";
    case CorruptMediaFindingCode::missing_sample_table: return "missing_sample_table";
    case CorruptMediaFindingCode::missing_sample_description: return "missing_sample_description";
    case CorruptMediaFindingCode::missing_time_to_sample: return "missing_time_to_sample";
    case CorruptMediaFindingCode::missing_sample_to_chunk: return "missing_sample_to_chunk";
    case CorruptMediaFindingCode::missing_sample_size: return "missing_sample_size";
    case CorruptMediaFindingCode::missing_chunk_offset: return "missing_chunk_offset";
    case CorruptMediaFindingCode::malformed_table: return "malformed_table";
    case CorruptMediaFindingCode::table_limit_reached: return "table_limit_reached";
    case CorruptMediaFindingCode::invalid_timestamp_delta: return "invalid_timestamp_delta";
    case CorruptMediaFindingCode::timestamp_sample_count_mismatch: return "timestamp_sample_count_mismatch";
    case CorruptMediaFindingCode::media_duration_mismatch: return "media_duration_mismatch";
    case CorruptMediaFindingCode::chunk_table_mismatch: return "chunk_table_mismatch";
    case CorruptMediaFindingCode::invalid_sample_description_index: return "invalid_sample_description_index";
    case CorruptMediaFindingCode::sample_chunk_count_mismatch: return "sample_chunk_count_mismatch";
    case CorruptMediaFindingCode::chunk_outside_media_data: return "chunk_outside_media_data";
    case CorruptMediaFindingCode::sample_range_outside_media_data: return "sample_range_outside_media_data";
    case CorruptMediaFindingCode::track_limit_reached: return "track_limit_reached";
    case CorruptMediaFindingCode::malformed_fragment_header: return "malformed_fragment_header";
    case CorruptMediaFindingCode::missing_fragment_track_id: return "missing_fragment_track_id";
    case CorruptMediaFindingCode::unknown_fragment_track_id: return "unknown_fragment_track_id";
    case CorruptMediaFindingCode::missing_fragment_decode_time: return "missing_fragment_decode_time";
    case CorruptMediaFindingCode::missing_fragment_run: return "missing_fragment_run";
    case CorruptMediaFindingCode::malformed_fragment_run: return "malformed_fragment_run";
    case CorruptMediaFindingCode::fragment_sample_limit_reached: return "fragment_sample_limit_reached";
    case CorruptMediaFindingCode::fragment_sequence_discontinuity: return "fragment_sequence_discontinuity";
    case CorruptMediaFindingCode::fragment_decode_time_discontinuity: return "fragment_decode_time_discontinuity";
    case CorruptMediaFindingCode::fragment_run_outside_media_data: return "fragment_run_outside_media_data";
    case CorruptMediaFindingCode::missing_fragment_movie_defaults: return "missing_fragment_movie_defaults";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
