// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kScanBatchDeskewerMaximumPages = 64U;
inline constexpr std::size_t kScanBatchDeskewerMaximumPagePixels = 16U << 20U;
inline constexpr std::size_t kScanBatchDeskewerMaximumBatchPixels = 64U << 20U;
inline constexpr std::size_t kScanBatchDeskewerMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kScanBatchDeskewerMaximumOutputBytes = 256U << 20U;
inline constexpr std::uint32_t kScanBatchDeskewerMaximumDimension = 8'192U;
inline constexpr std::size_t kScanBatchDeskewerMaximumLabelBytes = 4'096U;

enum class ScanRasterPixelFormat { luminance8, rgb24, bgr24, rgba32, bgra32 };
enum class ScanTargetOrientation { preserve, portrait, landscape };
enum class ScanPageOrderBasis { input_order, explicit_order_hints, numeric_source_labels };

struct ScanRasterView {
    // Non-owning, read-only pixel data. It remains unchanged by deskew and cleanup previews.
    std::span<const std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    // Bytes between rows. Zero means tightly packed.
    std::size_t row_stride{};
    ScanRasterPixelFormat pixel_format{ScanRasterPixelFormat::rgba32};
};

struct ScanBatchPageView {
    ScanRasterView image;
    // Optional bounded source label, used only for numeric page-order assistance.
    std::string_view source_label;
    // Optional caller-provided order. When every page has a unique hint, ascending hints are
    // returned as a suggestion. The core never silently reorders the input pages.
    std::optional<std::uint64_t> source_order_hint;
    // Explicit clockwise quarter turns, in [0, 3]. This takes precedence over aspect-ratio
    // orientation guidance.
    std::optional<std::uint8_t> clockwise_quarter_turns;
};

struct ScanDeskewerOptions {
    std::size_t maximum_pages{32U};
    std::size_t maximum_batch_pixels{kScanBatchDeskewerMaximumBatchPixels};
    std::size_t maximum_output_bytes{kScanBatchDeskewerMaximumOutputBytes};
    ScanTargetOrientation target_orientation{ScanTargetOrientation::preserve};
    double maximum_skew_degrees{7.0};
    double skew_search_step_degrees{0.25};
    double minimum_deskew_confidence{0.20};
    std::uint8_t foreground_threshold{210U};
    std::uint8_t page_boundary_contrast{32U};
    std::size_t minimum_foreground_pixels_for_nonblank{32U};
    double blank_foreground_ratio_threshold{0.00002};
    double target_margin_ratio{0.05};
    bool estimate_and_apply_deskew{true};
    bool detect_page_boundaries{true};
    bool crop_to_detected_page_boundary{};
    bool remove_isolated_speckles{};
    bool normalize_margins{};
};

struct ScanRasterRect {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
};

struct ScanPageMargins {
    std::uint32_t left{};
    std::uint32_t top{};
    std::uint32_t right{};
    std::uint32_t bottom{};
};

struct ScanPageDeskewResult {
    std::size_t input_index{};
    std::uint32_t input_width{};
    std::uint32_t input_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    std::uint8_t applied_clockwise_quarter_turns{};
    double estimated_correction_degrees{};
    double deskew_confidence{};
    bool deskew_applied{};
    bool page_boundary_detected{};
    double page_boundary_confidence{};
    // Coordinates in the orientation-corrected, pre-crop image.
    ScanRasterRect detected_page_bounds{};
    bool foreground_detected{};
    ScanRasterRect foreground_bounds{};
    ScanPageMargins measured_margins{};
    std::size_t foreground_pixel_count{};
    std::size_t isolated_speckles_removed{};
    bool is_blank_page{};
    bool requires_review{};
    // Candidate preview only, tightly packed top-down RGBA8. The caller decides whether to save it.
    std::vector<std::uint8_t> preview_rgba;
};

struct ScanBatchDeskewReport {
    std::size_t input_page_count{};
    std::size_t total_input_pixels{};
    std::size_t total_preview_bytes{};
    std::size_t blank_page_count{};
    std::vector<ScanPageDeskewResult> pages; // Kept in original input order.
    std::vector<std::size_t> suggested_page_order; // Input indexes, never applied automatically.
    ScanPageOrderBasis page_order_basis{ScanPageOrderBasis::input_order};
    double page_order_confidence{};
    bool requires_review{};
};

// Reviews and previews a bounded batch of caller-supplied scans. It supports 8-bit luminance,
// RGB, BGR, RGBA, and BGRA pixels, quarter-turn orientation correction, projection-profile deskew,
// scan-background page-boundary detection, optional boundary crop, isolated single-pixel speckle
// removal, foreground margin measurements, and optional content centering on normalized margins.
// The returned RGBA previews do not modify source buffers. Low-confidence deskew findings are
// reported and left unapplied. Page order is guidance only; no OCR or page-text recognition is
// performed.
[[nodiscard]] OperationResult<ScanBatchDeskewReport>
deskew_scan_batch(std::span<const ScanBatchPageView> pages,
                  const ScanDeskewerOptions& options = {},
                  std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ScanRasterPixelFormat format) noexcept;
[[nodiscard]] std::string_view to_string(ScanTargetOrientation orientation) noexcept;
[[nodiscard]] std::string_view to_string(ScanPageOrderBasis basis) noexcept;

} // namespace nudglet::diagnostics
