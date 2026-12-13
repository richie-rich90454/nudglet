// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kWatermarkStudioMaximumDimension = 16'384U;
inline constexpr std::size_t kWatermarkStudioMaximumPixels = 16'000'000U;
inline constexpr std::size_t kWatermarkStudioMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kWatermarkStudioMaximumOutputBytes = 64U << 20U;
inline constexpr std::size_t kWatermarkStudioMaximumTextBytes = 1'024U;
inline constexpr std::size_t kWatermarkStudioMaximumBatchItems = 100U;
inline constexpr std::size_t kWatermarkStudioMaximumBatchOutputBytes = 256U << 20U;

struct WatermarkRasterView {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t rgb24_row_stride{};
    std::span<const std::uint8_t> rgb24;
    // Optional one-byte-per-pixel straight alpha plane. An empty plane means fully opaque.
    std::span<const std::uint8_t> alpha8;
};

struct WatermarkColor {
    std::uint8_t red{};
    std::uint8_t green{};
    std::uint8_t blue{};
};

struct WatermarkTextLayer {
    std::string text;
    WatermarkColor color{255U, 255U, 255U};
};

struct WatermarkImageLayer {
    WatermarkRasterView image;
};

using WatermarkLayer = std::variant<WatermarkTextLayer, WatermarkImageLayer>;

enum class WatermarkPlacement {
    top_left,
    top_center,
    top_right,
    middle_left,
    center,
    middle_right,
    bottom_left,
    bottom_center,
    bottom_right,
    custom,
    tiled
};

enum class WatermarkExportFormat { png, pdf };

struct WatermarkSpec {
    WatermarkLayer layer;
    WatermarkPlacement placement{WatermarkPlacement::bottom_right};
    // Text height, or image width, as a fraction of the corresponding base-image dimension.
    double size_fraction{0.12};
    // Alpha multiplier: zero is invisible and one uses the layer's full opacity.
    double opacity{0.35};
    // Clockwise rotation in degrees, limited to [-180, 180].
    double rotation_degrees{};
    // Fraction of the shorter image dimension used as inset for edge-aligned placements.
    double edge_inset_fraction{0.02};
    // Normalized top-left location within the available travel area for custom placement.
    double custom_x_fraction{0.5};
    double custom_y_fraction{0.5};
    // Gap between repeated marks as a fraction of the mark's rotated width/height.
    double tile_gap_fraction{0.35};
};

struct WatermarkRenderOptions {
    // Callers may lower these hard bounds, but cannot raise them.
    std::uint32_t maximum_dimension{kWatermarkStudioMaximumDimension};
    std::size_t maximum_pixels{kWatermarkStudioMaximumPixels};
    std::size_t maximum_output_bytes{kWatermarkStudioMaximumOutputBytes};
    std::uint32_t preview_maximum_dimension{512U};
    std::size_t maximum_tile_count{100'000U};
};

struct WatermarkArtifact {
    std::uint32_t width{};
    std::uint32_t height{};
    WatermarkExportFormat format{WatermarkExportFormat::png};
    std::string mime_type;
    std::vector<std::uint8_t> bytes;
    std::uint32_t preview_width{};
    std::uint32_t preview_height{};
    // Actual post-watermark preview pixels in straight RGBA8 form, plus a PNG for native preview.
    std::vector<std::uint8_t> preview_rgba8;
    std::vector<std::uint8_t> preview_png;
    std::size_t watermark_placements{};
};

struct WatermarkBatchInput {
    std::string id;
    WatermarkRasterView image;
};

struct WatermarkFileBatchInput {
    std::string id;
    std::filesystem::path path;
};

struct WatermarkBatchItemResult {
    std::string id;
    std::variant<WatermarkArtifact, OperationError> outcome;
};

struct WatermarkBatchReport {
    std::vector<WatermarkBatchItemResult> items;
    std::size_t succeeded{};
    std::size_t failed{};
    std::size_t output_bytes{};
    std::size_t retained_bytes{};
};

// Raster watermarking preserves the source pixel geometry and alpha. The watermark is rendered
// into real pixels and encoded as PNG, or exported as a single-page PDF containing the rendered
// raster. PDF export uses one PDF point per source pixel; it is an image export, not a vector PDF
// overlay and does not accept an existing PDF document as input. Text uses a built-in 5x7 glyph
// set for printable ASCII; unsupported Unicode characters return an explicit unsupported error.
// The source and image-layer spans remain caller-owned and must stay valid for the operation.
[[nodiscard]] OperationResult<WatermarkArtifact>
render_visible_watermark(const WatermarkRasterView& source, const WatermarkSpec& spec,
                         WatermarkExportFormat format = WatermarkExportFormat::png,
                         const WatermarkRenderOptions& options = {},
                         std::stop_token cancellation = {});

// Decodes a supported local still image, renders the watermark, and returns the complete output
// artifact in memory. The existing bounded FFmpeg raster decoder supports PNG, JPEG, BMP, TIFF,
// and WebP input. File-backed source alpha is retained for transparent PNG output and PDF soft
// masks. File-system writes are deliberately left to the host application.
[[nodiscard]] OperationResult<WatermarkArtifact>
render_visible_watermark_file(const std::filesystem::path& source_path, const WatermarkSpec& spec,
                              WatermarkExportFormat format = WatermarkExportFormat::png,
                              const WatermarkRenderOptions& options = {},
                              std::stop_token cancellation = {});

// Processes a bounded ordered batch. A malformed individual raster is recorded as a per-item
// failure and later items continue; cancellation and invalid shared settings stop the operation.
[[nodiscard]] OperationResult<WatermarkBatchReport>
render_visible_watermark_batch(std::span<const WatermarkBatchInput> inputs, const WatermarkSpec& spec,
                               WatermarkExportFormat format = WatermarkExportFormat::png,
                               const WatermarkRenderOptions& options = {},
                               std::size_t maximum_total_output_bytes = kWatermarkStudioMaximumBatchOutputBytes,
                               std::stop_token cancellation = {});

// File-backed batch variant decodes one bounded still image at a time and isolates per-file errors.
[[nodiscard]] OperationResult<WatermarkBatchReport>
render_visible_watermark_file_batch(std::span<const WatermarkFileBatchInput> inputs,
                                    const WatermarkSpec& spec,
                                    WatermarkExportFormat format = WatermarkExportFormat::png,
                                    const WatermarkRenderOptions& options = {},
                                    std::size_t maximum_total_output_bytes = kWatermarkStudioMaximumBatchOutputBytes,
                                    std::stop_token cancellation = {});

[[nodiscard]] const char* to_string(WatermarkPlacement placement) noexcept;
[[nodiscard]] const char* to_string(WatermarkExportFormat format) noexcept;

} // namespace nudglet::diagnostics
