// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kDocumentPhotoRectifierMaximumPixels = 16'000'000U;
inline constexpr std::size_t kDocumentPhotoRectifierMaximumBytes = 64U << 20U;
inline constexpr std::size_t kDocumentPhotoRectifierMaximumPreviewBytes = 64U << 20U;
inline constexpr std::uint32_t kDocumentPhotoRectifierMaximumDimension = 8'192U;

struct DocumentPhotoPoint {
    double x{};
    double y{};
};

// Corners are in image pixel coordinates, ordered top-left, top-right, bottom-right,
// bottom-left as viewed by the user. Points may lie on the image's outermost pixel row/column.
struct DocumentPhotoQuadrilateral {
    std::array<DocumentPhotoPoint, 4U> corners{};
};

enum class DocumentPhotoOrientation { upright, clockwise_90, clockwise_180, clockwise_270 };

struct DocumentPhotoRasterView {
    // Read-only, top-down RGB24 pixels. The span and row stride must cover every pixel.
    std::span<const std::uint8_t> rgb24;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
};

struct DocumentPhotoRectifierOptions {
    DocumentPhotoOrientation orientation{DocumentPhotoOrientation::upright};
    // Optional low-frequency paper illumination/shadow normalization. Zero leaves colors intact.
    // Values are restricted to [0, 0.8] to keep the operation conservative.
    double illumination_correction_strength{};
    // Optional post-normalization white-background threshold. Pixels whose all three channels
    // meet the threshold are set to white. Restricted to 200..255 to avoid erasing ordinary text.
    std::optional<std::uint8_t> background_whiten_threshold;
    std::size_t maximum_input_bytes{kDocumentPhotoRectifierMaximumBytes};
    std::size_t maximum_output_bytes{kDocumentPhotoRectifierMaximumBytes};
    std::size_t maximum_pixels{kDocumentPhotoRectifierMaximumPixels};
    std::uint32_t maximum_dimension{kDocumentPhotoRectifierMaximumDimension};
    // Approximate page curl with independent inward top and bottom edge displacement. Each
    // value is a fraction of the estimated page height in [0.0, 0.15]; zero disables that edge.
    // The model uses a half-sine displacement across the page width and does not recover detail.
    double top_edge_sag_fraction{};
    double bottom_edge_sag_fraction{};
};

struct RectifiedDocumentPreview {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Owned, top-down RGB24 preview pixels. This is a proposed result only; no source file is
    // read or modified by this API.
    std::vector<std::uint8_t> rgb24;
};

struct DocumentPhotoRectifierMetadata {
    std::uint32_t source_width{};
    std::uint32_t source_height{};
    std::uint32_t preview_width{};
    std::uint32_t preview_height{};
    DocumentPhotoQuadrilateral selected_corners;
    DocumentPhotoOrientation orientation{DocumentPhotoOrientation::upright};
    double estimated_document_width_pixels{};
    double estimated_document_height_pixels{};
    bool perspective_corrected{};
    bool orientation_corrected{};
    bool illumination_corrected{};
    bool background_cleanup_applied{};
    // True when the bounded half-sine top/bottom edge approximation was applied.
    bool curvature_corrected{};
    double top_edge_sag_fraction{};
    double bottom_edge_sag_fraction{};
    // All output is a preview and should be reviewed before it is saved or shared.
    bool review_recommended{true};
};

struct DocumentPhotoRectifierResult {
    RectifiedDocumentPreview preview;
    DocumentPhotoRectifierMetadata metadata;
};

struct DocumentPhotoCornerDetectionOptions {
    std::size_t maximum_input_bytes{kDocumentPhotoRectifierMaximumBytes};
    std::size_t maximum_pixels{kDocumentPhotoRectifierMaximumPixels};
    std::uint32_t maximum_dimension{kDocumentPhotoRectifierMaximumDimension};
    // Detection downsamples the raster to this long-edge bound before edge analysis.
    // Supported values are 128 through 2,048 pixels.
    std::uint32_t maximum_analysis_dimension{1'024U};
};

struct DocumentPhotoCornerDetection {
    DocumentPhotoQuadrilateral quadrilateral;
    // Heuristic edge-geometry score in [0, 1], not a probability. The result is always a
    // suggestion and must be inspected and, where needed, manually refined.
    double confidence{};
    double edge_support{};
    bool review_required{true};
};

// Suggests a document quadrilateral using a bounded, downsampled edge/Hough-line analysis.
// Detection may fail on low-contrast, borderless, cluttered, curved, or strongly occluded pages;
// callers must present the suggestion for user review and preserve manual corner selection.
[[nodiscard]] OperationResult<DocumentPhotoCornerDetection>
detect_document_photo_quadrilateral(const DocumentPhotoRasterView& image,
                                    const DocumentPhotoCornerDetectionOptions& options = {},
                                    std::stop_token cancellation = {});

// Encodes a rectified preview as a binary PPM (P6) byte vector. This provides a useful
// non-PNG export without external codec dependencies. Limits and cancellation are enforced;
// no files are written by this API.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>>
encode_document_photo_preview_ppm(const RectifiedDocumentPreview& preview,
                                  std::size_t maximum_output_bytes = kDocumentPhotoRectifierMaximumPreviewBytes,
                                  std::stop_token cancellation = {});

// Warps a caller-selected document quadrilateral into a rectangular RGB24 review preview.
// Perspective correction and crop are derived solely from the supplied four corners. Optional
// low-frequency illumination normalization and conservative near-white background cleanup may
// be enabled. Rectification performs no automatic detection or curved-page dewarping.
[[nodiscard]] OperationResult<DocumentPhotoRectifierResult>
rectify_document_photo(const DocumentPhotoRasterView& image,
                       const DocumentPhotoQuadrilateral& quadrilateral,
                       const DocumentPhotoRectifierOptions& options = {},
                       std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
