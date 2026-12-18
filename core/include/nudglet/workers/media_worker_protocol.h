// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

inline constexpr std::uint32_t kMediaWorkerProtocolVersion = 1U;
// The selected media file is a local regular file opened without following links; its path is
// carried as bounded UTF-8.
inline constexpr std::size_t kMediaWorkerMaximumMediaPathBytes = 32'768U;
// Hard cap on the declared size of the selected file. Probing reads only a bounded prefix, so
// this is a sanity bound rather than an in-memory allocation.
inline constexpr std::uint64_t kMediaWorkerMaximumInputBytes = 32ULL << 30U;
// Total bytes libavformat may read from the file while probing. Seeking is bounded separately by
// the file size, but every read is counted against this budget.
inline constexpr std::size_t kMediaWorkerMaximumProbeBytes = 64U << 20U;
// Request envelopes carry one path plus small integers and stay far below the framed JSON limit.
inline constexpr std::size_t kMediaWorkerMaximumRequestBytes = 64U << 10U;
inline constexpr std::size_t kMediaWorkerMaximumStreams = 256U;
inline constexpr std::size_t kMediaWorkerMaximumStringBytes = 256U;
inline constexpr std::uint32_t kMediaWorkerMaximumDimension = 1'000'000U;
inline constexpr std::uint32_t kMediaWorkerMaximumSampleRateHz = 768'000U;
inline constexpr std::uint32_t kMediaWorkerMaximumChannels = 64U;
// The framed JSON envelope is limited to 1 MiB; the probe report keeps headroom for it.
inline constexpr std::size_t kMediaWorkerMaximumReportBytes = 768U << 10U;

enum class MediaWorkerStreamType { video, audio, subtitle, data, attachment, other };

struct MediaWorkerStream {
    std::uint32_t index{};
    MediaWorkerStreamType type{MediaWorkerStreamType::other};
    std::string codec_name;
    // Zero means the field does not apply to this stream kind or was not reported.
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t sample_rate_hz{};
    std::uint32_t channels{};
};

struct MediaWorkerProbe {
    // Short libavformat demuxer name, such as mov,mp4,m4a,3gp,3g2,mj2.
    std::string format_name;
    // Human-readable demuxer description. Empty when the engine reports none.
    std::string format_long_name;
    // Absent when the container does not report a known duration.
    std::optional<std::uint64_t> duration_microseconds;
    std::vector<MediaWorkerStream> streams;
};

struct MediaWorkerProbeRequest {
    // Absolute normalized local path as UTF-8. Filesystem and regular-file checks happen in the
    // client and again in the worker.
    std::string media_path;
    // Caller-selected read budget; never above kMediaWorkerMaximumProbeBytes.
    std::size_t maximum_probe_bytes{kMediaWorkerMaximumProbeBytes};
};

[[nodiscard]] std::string_view to_string(MediaWorkerStreamType type) noexcept;
[[nodiscard]] OperationResult<MediaWorkerStreamType>
media_stream_type_from_string(std::string_view value);

// True only for a nonempty path within the byte bound, free of NUL bytes, and not written as a
// remote or pseudo protocol such as https://, ftp://, file:, concat:, pipe:, or data:. The
// absolute-path and regular-file policy is enforced by the client and worker before opening.
[[nodiscard]] bool media_path_within_bounds(std::string_view path) noexcept;

// Decodes one bounded probe request. The object must contain exactly protocol_version, operation,
// media_path, and maximum_probe_bytes. Operation must be "probe" and the probe budget must be
// nonzero and within the hard cap.
[[nodiscard]] OperationResult<MediaWorkerProbeRequest>
decode_media_worker_probe_request(std::string_view payload_json);

// Decodes and validates one bounded probe response. Stream indices must be sequential, every
// count and dimension must stay within the hard caps, strings must be bounded printable ASCII,
// and stream_count must equal the number of listed streams.
[[nodiscard]] OperationResult<MediaWorkerProbe> decode_media_worker_probe(std::string_view payload_json);

} // namespace nudglet::workers
