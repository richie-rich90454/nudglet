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

inline constexpr std::size_t kMediaCompatibilityDoctorMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kMediaCompatibilityDoctorMaximumTracks = 128U;
inline constexpr std::size_t kMediaCompatibilityDoctorMaximumBoxes = 100'000U;
inline constexpr std::size_t kMediaCompatibilityDoctorMaximumContainerDepth = 16U;

enum class MediaContainerKind { unknown, iso_base_media, avi, wave, matroska, webm, mpeg_transport_stream };
enum class MediaStreamKind { unknown, video, audio, subtitle, data };
enum class MediaFieldStatus { available, unavailable, unsupported, not_applicable };
enum class MediaTargetPreset { broad_mp4, webm };
enum class MediaCorrectionKind { no_change, remux_container, convert_selected_streams, external_probe_required };

struct MediaRational {
    std::uint64_t numerator{};
    std::uint64_t denominator{1U};

    [[nodiscard]] double value() const noexcept;
};

template <typename T> struct MediaProperty {
    MediaFieldStatus status{MediaFieldStatus::unavailable};
    std::optional<T> value;
    // A short explanation. It never contains media payload data.
    std::string explanation;
};

struct MediaTrackReport {
    std::size_t index{}; // One-based source track order.
    MediaStreamKind kind{MediaStreamKind::unknown};
    std::optional<std::uint16_t> transport_stream_program_number;
    std::optional<std::uint16_t> transport_stream_pid;
    MediaProperty<std::string> codec;
    MediaProperty<std::string> profile;
    MediaProperty<std::string> level;
    MediaProperty<std::uint32_t> bit_depth;
    MediaProperty<std::string> chroma_subsampling;
    MediaProperty<MediaRational> frame_rate;
    MediaProperty<std::string> audio_layout;
    MediaProperty<std::string> subtitle_format;
    MediaProperty<std::uint32_t> width;
    MediaProperty<std::uint32_t> height;
    MediaProperty<std::uint32_t> sample_rate_hz;
    MediaProperty<std::uint32_t> channel_count;
};

struct MediaRecommendation {
    MediaCorrectionKind kind{MediaCorrectionKind::external_probe_required};
    std::string target_container;
    // One-based indexes of only the streams that need conversion. Empty for remux/no-change.
    std::vector<std::size_t> affected_track_indexes;
    bool container_remux_also_required{};
    std::string explanation;
};

struct MediaCompatibilityReport {
    std::size_t input_bytes{};
    MediaContainerKind container_kind{MediaContainerKind::unknown};
    MediaProperty<std::string> container;
    MediaProperty<bool> stream_inventory;
    std::vector<MediaTrackReport> tracks;
    MediaRecommendation recommendation;
    std::size_t boxes_or_chunks_examined{};
    bool track_scan_truncated{};
    bool structure_scan_truncated{};
};

struct MediaCompatibilityOptions {
    std::size_t maximum_input_bytes{kMediaCompatibilityDoctorMaximumInputBytes};
    std::size_t maximum_tracks{kMediaCompatibilityDoctorMaximumTracks};
    std::size_t maximum_boxes_or_chunks{kMediaCompatibilityDoctorMaximumBoxes};
    std::size_t maximum_container_depth{kMediaCompatibilityDoctorMaximumContainerDepth};
    MediaTargetPreset target{MediaTargetPreset::broad_mp4};
};

// Inspects bounded ISO Base Media (MP4/QuickTime), AVI, WAVE, a bounded EBML subset for
  // Matroska/WebM tracks and selected codec configuration, and MPEG-TS PAT/PMT program and stream
  // metadata. MPEG-TS may inspect bounded headers in the first PES packet for selected codec
  // properties; encoded packets are never decoded. This never modifies media payloads.
[[nodiscard]] OperationResult<MediaCompatibilityReport>
inspect_media_compatibility(std::string_view bytes, const MediaCompatibilityOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(MediaContainerKind kind) noexcept;
[[nodiscard]] std::string_view to_string(MediaStreamKind kind) noexcept;
[[nodiscard]] std::string_view to_string(MediaFieldStatus status) noexcept;
[[nodiscard]] std::string_view to_string(MediaCorrectionKind kind) noexcept;

} // namespace nudglet::diagnostics
