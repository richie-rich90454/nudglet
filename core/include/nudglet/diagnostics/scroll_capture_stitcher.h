// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kScrollStitcherMaximumFrames = 32U;
inline constexpr std::size_t kScrollStitcherMaximumFramePixels = 16U << 20U;
inline constexpr std::size_t kScrollStitcherMaximumInputBytes = 512U << 20U;
inline constexpr std::size_t kScrollStitcherMaximumOutputBytes = 256U << 20U;
inline constexpr std::uint32_t kScrollStitcherMaximumFrameDimension = 8'192U;
inline constexpr std::uint32_t kScrollStitcherMaximumOutputDimension = 100'000U;
inline constexpr std::size_t kScrollStitcherMaximumPdfPages = 256U;

enum class ScrollCapturePixelFormat { luminance8, rgb24, bgr24, rgba32, bgra32 };

struct ScrollCaptureFrameView {
    // Non-owning caller memory. It remains read-only and must stay alive until stitching returns.
    std::span<const std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    // Bytes between rows. Zero means tightly packed.
    std::size_t row_stride{};
    ScrollCapturePixelFormat pixel_format{ScrollCapturePixelFormat::rgba32};
};

struct OwnedScrollCaptureFrame {
    std::vector<std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    ScrollCapturePixelFormat pixel_format{ScrollCapturePixelFormat::rgba32};
};

struct ScrollStitchOptions {
    std::size_t maximum_frames{16U};
    double minimum_overlap_ratio{0.15};
    double maximum_overlap_ratio{0.85};
    double minimum_alignment_confidence{0.20};
    double duplicate_similarity_threshold{2.0};
    double duplicate_advance_ratio{0.015};
    std::uint32_t maximum_horizontal_shift_pixels{64U};
    std::size_t maximum_output_bytes{kScrollStitcherMaximumOutputBytes};
};

struct ScrollFrameAlignment {
    std::size_t previous_frame_index{};
    std::size_t frame_index{};
    // Translation of this frame relative to the previous frame in source pixels.
    std::int32_t horizontal_shift{};
    std::uint32_t vertical_advance{};
    std::uint32_t overlap_height{};
    std::uint32_t seam_row_in_current_frame{};
    // 0..1. This is an image-match estimate, not proof of semantic correctness.
    double alignment_confidence{};
    double mean_absolute_luminance_error{};
    bool duplicate_section{};
    bool requires_review{};
    std::optional<std::size_t> duplicate_of_frame;
    // True when the join was an exact repeated frame and its later copy was collapsed entirely.
    bool collapsed_as_duplicate{};
};

struct StitchedScrollImage {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Tightly bounded, top-down RGBA8 pixels. Transparent areas indicate no capture covered that
    // location; captured pixels are made opaque. Source files are never modified.
    std::vector<std::uint8_t> rgba_pixels;
};

struct ScrollCaptureStitchReport {
    std::size_t input_frame_count{};
    std::size_t rendered_frame_count{};
    bool capture_frame_limit_reached{};
    bool requires_review{};
    std::vector<ScrollFrameAlignment> alignments;
    std::optional<StitchedScrollImage> image;
};

// The platform layer implements this seam with its own permission and capture UI. The core only
// asks for the next ordered frame; it does not capture screens, scroll windows, or control apps.
// Return an empty optional when the guided capture is complete. The provider must honor
// cancellation while waiting for user input and must return already-decoded pixels within the
// documented bounds.
class ScrollCaptureFrameProvider {
public:
    virtual ~ScrollCaptureFrameProvider() = default;
    [[nodiscard]] virtual OperationResult<std::optional<OwnedScrollCaptureFrame>>
    capture_next_frame(std::size_t frame_index, std::stop_token cancellation) = 0;
};

// Aligns an ordered sequence of already-captured viewport images. Images must have identical
// dimensions; supported pixel layouts are luminance8, RGB24, BGR24, RGBA32, and BGRA32. The core
// searches bounded thumbnail translations, refines the best match on source pixels, chooses a
// low-difference horizontal seam, flags duplicate sections, and returns an RGBA8 long image only
// when every nonduplicate join meets the confidence threshold. A low-confidence result includes
// its alignment records but no stitched image.
[[nodiscard]] OperationResult<ScrollCaptureStitchReport>
stitch_scroll_capture_frames(std::span<const ScrollCaptureFrameView> frames,
                             const ScrollStitchOptions& options = {},
                             std::stop_token cancellation = {});

// Re-renders a successful alignment after a person chooses the seam row for each join. Each seam
// row is expressed in the current frame's coordinates and must stay within that join's overlap.
[[nodiscard]] OperationResult<StitchedScrollImage>
rerender_scroll_capture_with_seams(std::span<const ScrollCaptureFrameView> frames,
                                   const ScrollCaptureStitchReport& alignment,
                                   std::span<const std::uint32_t> seam_rows_in_current_frames,
                                   std::size_t maximum_output_bytes = kScrollStitcherMaximumOutputBytes,
                                   std::stop_token cancellation = {});

// Pulls frames from an application-provided platform seam and immediately validates each frame's
// byte count before retaining it. The provider is called at most maximum_frames times. If that cap
// is reached, capture_frame_limit_reached is set because the core cannot know whether more frames
// remained without asking for an extra capture.
[[nodiscard]] OperationResult<ScrollCaptureStitchReport>
capture_and_stitch_scroll(ScrollCaptureFrameProvider& provider, const ScrollStitchOptions& options = {},
                          std::stop_token cancellation = {});

struct PdfRasterPageSlice {
    std::size_t page_index{};
    std::uint32_t source_x{};
    std::uint32_t source_y{};
    std::uint32_t source_width{};
    std::uint32_t source_height{};
    double page_width_points{};
    double page_height_points{};
    double content_x_points{};
    double content_y_points{};
    double content_width_points{};
    double content_height_points{};
};

struct PdfRasterExportOptions {
    double page_width_points{612.0};
    double page_height_points{792.0};
    double margin_points{36.0};
    double overlap_points{};
    std::size_t maximum_pages{kScrollStitcherMaximumPdfPages};
};

struct PdfRasterExportPlan {
    std::uint32_t image_width{};
    std::uint32_t image_height{};
    double source_pixels_to_points{};
    std::vector<PdfRasterPageSlice> pages;
};

// Produces a precise raster-page plan for the shared bounded PDF encoder: each source rectangle is
// RGBA8 from StitchedScrollImage and must be scaled uniformly into the supplied page content
// rectangle. It does not itself encode or write PDF bytes.
[[nodiscard]] OperationResult<PdfRasterExportPlan>
make_scroll_pdf_export_plan(const StitchedScrollImage& image,
                            const PdfRasterExportOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ScrollCapturePixelFormat format) noexcept;

} // namespace nudglet::diagnostics
