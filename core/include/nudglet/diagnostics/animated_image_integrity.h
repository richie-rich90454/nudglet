// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kAnimatedImageIntegrityMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kAnimatedImageIntegrityMaximumFrames = 4096U;
inline constexpr std::size_t kAnimatedImageIntegrityMaximumChunks = 100'000U;
inline constexpr std::uint64_t kAnimatedImageIntegrityMaximumFramePixels = 16'000'000U;
inline constexpr std::uint64_t kAnimatedImageIntegrityMaximumTotalDecodedPixels = 128'000'000U;

enum class AnimatedImageFormat { gif, apng, webp };
enum class AnimatedImageSeverity { information, warning, error };
enum class AnimatedImageDisposal { unspecified, none, background, previous, unknown };
enum class AnimatedImageBlend { unspecified, source, over, unknown };
enum class AnimatedImageDecodeStatus { not_attempted, complete, partial, unsupported, failed };
enum class AnimatedImageFindingCode {
    zero_duration,
    unusually_long_duration,
    disposal_previous,
    disposal_background,
    disposal_previous_on_first_frame,
    invalid_frame_rectangle,
    duplicate_encoded_frame,
    duplicate_decoded_frame,
    declared_frame_count_mismatch,
    infinite_loop,
    finite_loop_count,
    missing_loop_extension,
    palette_index_out_of_range,
    transparency_flag_mismatch,
    missing_palette,
    reserved_disposal_value,
    invalid_sequence_number,
    frame_limit_reached,
    decode_incomplete,
    decode_unavailable,
    payload_not_decoded,
    metadata_scan_limited
};

struct AnimatedImageFrame {
    std::size_t index{};
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::optional<std::uint32_t> duration_ms;
    AnimatedImageDisposal disposal{AnimatedImageDisposal::unspecified};
    AnimatedImageBlend blend{AnimatedImageBlend::unspecified};
    bool uses_local_palette{};
    bool transparency_enabled{};
    std::optional<std::uint16_t> transparent_palette_index;
    std::size_t palette_entries{};
    std::size_t compressed_payload_bytes{};
};

struct AnimatedImageFinding {
    AnimatedImageSeverity severity{AnimatedImageSeverity::information};
    AnimatedImageFindingCode code{AnimatedImageFindingCode::metadata_scan_limited};
    std::optional<std::size_t> frame_index;
    std::string message;
};

struct AnimatedImageIntegrityReport {
    AnimatedImageFormat format{AnimatedImageFormat::gif};
    std::size_t input_bytes{};
    std::uint32_t canvas_width{};
    std::uint32_t canvas_height{};
    std::optional<std::size_t> declared_frame_count;
    std::optional<std::uint32_t> loop_count;
    bool loops_forever{};
    bool loop_metadata_present{};
    bool transparency_present{};
    std::size_t global_palette_entries{};
    std::size_t frames_examined{};
    std::size_t chunks_examined{};
    bool metadata_scan_complete{};
    AnimatedImageDecodeStatus decode_status{AnimatedImageDecodeStatus::not_attempted};
    std::size_t decoded_frame_count{};
    std::vector<AnimatedImageFrame> frames;
    std::vector<AnimatedImageFinding> findings;
};

struct AnimatedImageIntegrityOptions {
    std::size_t maximum_input_bytes{kAnimatedImageIntegrityMaximumInputBytes};
    std::size_t maximum_frames{kAnimatedImageIntegrityMaximumFrames};
    std::size_t maximum_chunks{kAnimatedImageIntegrityMaximumChunks};
    std::uint64_t maximum_frame_pixels{kAnimatedImageIntegrityMaximumFramePixels};
    std::uint64_t maximum_total_decoded_pixels{kAnimatedImageIntegrityMaximumTotalDecodedPixels};
    std::uint32_t long_frame_duration_ms{10'000U};
};

// Parses bounded animation container metadata and compressed frame payload boundaries. Exact
// compressed-payload matches are reported separately from decoded pixel matches. This byte-view
// overload never decodes pixels; use the local-file overload for bounded FFmpeg decoding.
[[nodiscard]] OperationResult<AnimatedImageIntegrityReport>
inspect_animated_image_integrity(std::string_view bytes,
                                 const AnimatedImageIntegrityOptions& options = {},
                                 std::stop_token cancellation = {});

// Reads one ordinary local file within the configured byte limit, runs the structural inspection,
// then decodes every animation frame under explicit frame, per-frame-pixel, and total-pixel caps.
[[nodiscard]] OperationResult<AnimatedImageIntegrityReport>
inspect_animated_image_file(const std::filesystem::path& path,
                           const AnimatedImageIntegrityOptions& options = {},
                           std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AnimatedImageFormat format) noexcept;
[[nodiscard]] std::string_view to_string(AnimatedImageSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(AnimatedImageDisposal disposal) noexcept;
[[nodiscard]] std::string_view to_string(AnimatedImageBlend blend) noexcept;
[[nodiscard]] std::string_view to_string(AnimatedImageDecodeStatus status) noexcept;
[[nodiscard]] std::string_view to_string(AnimatedImageFindingCode code) noexcept;

} // namespace nudglet::diagnostics
