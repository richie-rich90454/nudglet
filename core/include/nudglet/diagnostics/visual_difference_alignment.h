// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kVisualDifferenceMaximumPixelsPerImage = 16'000'000U;
inline constexpr std::size_t kVisualDifferenceMaximumInputBytes = 128U << 20U;
inline constexpr std::size_t kVisualDifferenceMaximumOutputBytes = 64U << 20U;
inline constexpr std::uint32_t kVisualDifferenceMaximumDimension = 8'192U;
inline constexpr std::size_t kVisualDifferenceMaximumRegionAxis = 32U;
inline constexpr std::int32_t kVisualDifferenceMaximumTranslation = 512;
inline constexpr std::size_t kVisualDifferenceMaximumTextLines = 4'096U;
inline constexpr std::size_t kVisualDifferenceMaximumTextBytes = 2U << 20U;
inline constexpr std::size_t kVisualDifferenceMaximumPreviewExportBytes = (64U << 20U) + 64U;

enum class VisualDifferencePixelFormat { rgb24 };
enum class VisualDifferenceAlignmentMode { identity, estimate_translation, supplied_affine };
enum class VisualDifferencePreviewMode { difference_heatmap, overlay };

struct VisualDifferenceRasterView {
    // Read-only, top-down caller-owned RGB24 data. Inputs are never modified or retained.
    std::span<const std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    VisualDifferencePixelFormat pixel_format{VisualDifferencePixelFormat::rgb24};
};

// Maps reference-image coordinates to comparison-image coordinates:
// x2 = xx*x1 + xy*y1 + x_offset; y2 = yx*x1 + yy*y1 + y_offset.
struct VisualDifferenceAffineTransform {
    double xx{1.0};
    double xy{};
    double x_offset{};
    double yx{};
    double yy{1.0};
    double y_offset{};
};

// Optional, caller-supplied UTF-8 text evidence. Lines are compared exactly after trimming and
// collapsing ASCII horizontal whitespace. The core does not extract text or claim semantic equivalence.
struct VisualDifferenceTextEvidenceView {
    bool reference_available{};
    bool comparison_available{};
    std::span<const std::string_view> reference_lines;
    std::span<const std::string_view> comparison_lines;
};

struct VisualDifferenceTextMetrics {
    bool evidence_available{};
    bool reference_evidence_available{};
    bool comparison_evidence_available{};
    bool exact_text_match{};
    std::size_t reference_line_count{};
    std::size_t comparison_line_count{};
    std::size_t matched_line_count{};
    std::size_t removed_line_count{};
    std::size_t added_line_count{};
    double matching_line_fraction{};
};

struct VisualDifferenceOptions {
    VisualDifferenceAlignmentMode alignment_mode{VisualDifferenceAlignmentMode::identity};
    VisualDifferenceAffineTransform supplied_alignment;
    std::int32_t maximum_translation_pixels{128};
    double minimum_alignment_confidence{0.65};
    std::uint8_t pixel_difference_threshold{20U};
    std::size_t region_columns{8U};
    std::size_t region_rows{8U};
    VisualDifferencePreviewMode preview_mode{VisualDifferencePreviewMode::difference_heatmap};
    double overlay_comparison_opacity{0.5};
    std::size_t maximum_input_bytes{kVisualDifferenceMaximumInputBytes};
    std::size_t maximum_output_bytes{kVisualDifferenceMaximumOutputBytes};
    std::size_t maximum_pixels_per_image{kVisualDifferenceMaximumPixelsPerImage};
    std::uint32_t maximum_dimension{kVisualDifferenceMaximumDimension};
    VisualDifferenceTextEvidenceView text_evidence;
};

struct VisualDifferenceRegionMetric {
    std::size_t column{};
    std::size_t row{};
    std::size_t compared_pixels{};
    double mean_absolute_difference{};
    double differing_pixel_fraction{};
    std::uint8_t maximum_absolute_difference{};
};

struct VisualDifferencePreview {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Owned top-down RGB24 preview. Heatmap uses grayscale for below-threshold pixels, red for
    // thresholded changes, and blue for coordinates without a comparison sample. Overlay mode
    // blends the reference with the aligned comparison and uses blue for uncovered coordinates.
    std::vector<std::uint8_t> rgb24;
};

struct VisualDifferenceMetadata {
    std::uint32_t reference_width{};
    std::uint32_t reference_height{};
    std::uint32_t comparison_width{};
    std::uint32_t comparison_height{};
    VisualDifferenceAlignmentMode alignment_mode{VisualDifferenceAlignmentMode::identity};
    VisualDifferenceAffineTransform applied_alignment;
    std::optional<std::int32_t> estimated_translation_x;
    std::optional<std::int32_t> estimated_translation_y;
    std::optional<double> alignment_confidence;
    bool alignment_applied{};
    bool alignment_review_required{};
    std::size_t total_reference_pixels{};
    std::size_t compared_pixels{};
    std::size_t uncovered_pixels{};
    double comparison_coverage_fraction{};
    double mean_absolute_difference{};
    double differing_pixel_fraction{};
    std::uint8_t maximum_absolute_difference{};
    bool review_recommended{true};
    // Text comparison uses caller-provided local UTF-8 line evidence. Semantic equivalence is never inferred.
    bool semantic_comparison_performed{};
    bool structural_comparison_performed{};
    std::size_t structural_compared_pixels{};
    std::uint8_t reference_foreground_threshold{};
    std::uint8_t comparison_foreground_threshold{};
    double reference_foreground_fraction{};
    double comparison_foreground_fraction{};
    double foreground_fraction_absolute_difference{};
    double luminance_ssim_similarity{};
    double luminance_ssim_difference{};
    double occupancy_grid_similarity{};
    double row_projection_similarity{};
    double column_projection_similarity{};
    VisualDifferenceTextMetrics text_metrics;
};

struct VisualDifferenceReport {
    VisualDifferenceMetadata metadata;
    std::vector<VisualDifferenceRegionMetric> regions;
    VisualDifferencePreview preview;
};

// Compares caller-decoded RGB24 rasters. Identity alignment is the default; optional translation
// estimation searches a bounded downsampled luminance grid and refines the local translation;
// supplied affine transforms map reference coordinates into the second image. Pixel differences
// are exact RGB channel differences after
// sampling; regional metrics aggregate those values. Structural metrics describe bounded foreground
// occupancy profiles only. Optional caller-provided UTF-8 lines are compared as exact text evidence;
// no OCR, semantic equivalence, or exact-document matching is performed.
[[nodiscard]] OperationResult<VisualDifferenceReport>
compare_visual_difference(const VisualDifferenceRasterView& reference,
                          const VisualDifferenceRasterView& comparison,
                          const VisualDifferenceOptions& options = {},
                          std::stop_token cancellation = {});

struct VisualDifferencePreviewExportResult {
    std::size_t bytes_written{};
    bool readback_verified{};
};

// Writes the in-memory preview as a binary PPM (P6). The destination must not already exist.
// Partial files are removed on cancellation or failure; successful output is read back before return.
[[nodiscard]] OperationResult<VisualDifferencePreviewExportResult>
write_visual_difference_preview_ppm(const std::filesystem::path& destination,
                                     const VisualDifferencePreview& preview,
                                     std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(VisualDifferenceAlignmentMode mode) noexcept;
[[nodiscard]] std::string_view to_string(VisualDifferencePreviewMode mode) noexcept;

} // namespace nudglet::diagnostics
