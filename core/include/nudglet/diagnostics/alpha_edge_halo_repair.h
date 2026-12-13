// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kAlphaEdgeRepairMaximumDimension = 16'384U;
inline constexpr std::size_t kAlphaEdgeRepairMaximumPixels = 16'000'000U;
inline constexpr std::size_t kAlphaEdgeRepairMaximumOutputBytes = 64U << 20U;
inline constexpr std::uint32_t kAlphaEdgeRepairMaximumColorBleedRadius = 4U;
inline constexpr std::uint32_t kAlphaEdgeRepairPreviewMaximumDimension = 512U;

struct AlphaEdgeRasterView {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t rgb24_row_stride{};
    std::span<const std::uint8_t> rgb24;
    std::span<const std::uint8_t> alpha8;
};

struct AlphaEdgeMatteColor {
    std::uint8_t red{};
    std::uint8_t green{};
    std::uint8_t blue{};
};

enum class AlphaEdgeStorage { straight, premultiplied };
enum class AlphaEdgeBackground { light, dark, checkerboard };

struct AlphaEdgeRepairOptions {
    // Callers may lower these limits, but cannot raise them above the constants above.
    std::uint32_t maximum_dimension{kAlphaEdgeRepairMaximumDimension};
    std::size_t maximum_pixels{kAlphaEdgeRepairMaximumPixels};
    std::size_t maximum_output_bytes{kAlphaEdgeRepairMaximumOutputBytes};
    AlphaEdgeStorage input_alpha_storage{AlphaEdgeStorage::straight};
    // Un-premultiplication is applied only when explicitly selected; the detector is heuristic.
    std::optional<AlphaEdgeMatteColor> known_matte;
    double matte_removal_strength{1.0};
    // A small optional alpha smoothing strength. Zero preserves the input alpha plane exactly.
    double alpha_smoothing_strength{};
    // Copies nearby visible edge colors into fully transparent pixels to reduce resampling fringes.
    std::uint32_t transparent_color_bleed_radius{};
};

struct AlphaEdgeRepairFinding {
    std::string code;
    std::string message;
    std::size_t affected_pixels{};
    double confidence{};
};

struct AlphaEdgeRepairReport {
    std::size_t width{};
    std::size_t height{};
    std::size_t pixel_count{};
    std::size_t partial_alpha_pixels{};
    std::size_t edge_pixels{};
    std::size_t suspected_premultiplied_pixels{};
    std::size_t suspected_white_matte_pixels{};
    std::size_t suspected_black_matte_pixels{};
    std::size_t suspected_color_fringe_pixels{};
    std::size_t diagonal_alpha_blocks{};
    std::size_t boundary_alpha_blocks{};
    double jagged_edge_indicator{};
    bool metadata_profiles_preserved{};
    bool source_pixels_decoded{};
    bool repair_applied{};
    AlphaEdgeStorage input_alpha_storage{AlphaEdgeStorage::straight};
    std::optional<AlphaEdgeMatteColor> known_matte;
    std::vector<AlphaEdgeRepairFinding> findings;
    std::vector<std::string> limitations;
};

struct AlphaEdgePreview {
    AlphaEdgeBackground background{AlphaEdgeBackground::light};
    std::uint32_t width{};
    std::uint32_t height{};
    // Packed, opaque RGB24 preview pixels, row-major.
    std::vector<std::uint8_t> rgb24;
};

struct AlphaEdgeRepairResult {
    AlphaEdgeRepairReport report;
    // Straight-alpha PNG-ready pixels. These are always returned for a valid request; callers
    // write them only when the user explicitly requested a repair.
    std::vector<std::uint8_t> rgb24;
    std::vector<std::uint8_t> alpha8;
    std::array<AlphaEdgePreview, 3U> previews;
};

// Diagnoses edge contamination and creates bounded, review-only repair pixels. The operation
// never writes files or changes source pixels. Color decontamination is an estimate based on the
// caller-supplied matte; alpha smoothing and transparent-pixel color bleed are opt-in.
[[nodiscard]] OperationResult<AlphaEdgeRepairResult>
inspect_and_repair_alpha_edges(const AlphaEdgeRasterView& source,
                               const AlphaEdgeRepairOptions& options = {},
                               std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AlphaEdgeStorage storage) noexcept;
[[nodiscard]] std::string_view to_string(AlphaEdgeBackground background) noexcept;

} // namespace nudglet::diagnostics
