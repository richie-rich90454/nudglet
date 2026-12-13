// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scan_batch_deskewer_pdf.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Scan batch PDF export was cancelled."};
}

} // namespace

OperationResult<std::vector<std::uint8_t>> encode_scan_batch_deskewer_pdf(
    const ScanBatchDeskewReport& report, const ScanBatchPdfExportOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (!std::isfinite(options.dpi) || options.dpi < kScanBatchDeskewerPdfMinimumDpi ||
        options.dpi > kScanBatchDeskewerPdfMaximumDpi) {
        return invalid_input("Scan PDF resolution must be finite and between 36 and 2,400 DPI.");
    }
    if (report.input_page_count == 0U || report.input_page_count > kScanBatchDeskewerMaximumPages ||
        report.pages.size() != report.input_page_count) {
        return invalid_input("The scan report must contain every bounded input page before PDF export.");
    }
    if (options.encoder.maximum_pages == 0U ||
        options.encoder.maximum_pages > kRasterPdfEncoderMaximumPages ||
        report.pages.size() > options.encoder.maximum_pages ||
        options.encoder.maximum_output_bytes == 0U ||
        options.encoder.maximum_output_bytes > kScanBatchDeskewerMaximumOutputBytes ||
        options.encoder.maximum_total_pixels == 0U ||
        options.encoder.maximum_total_pixels > kRasterPdfEncoderMaximumTotalPixels) {
        return invalid_input("Scan PDF encoder limits exceed the supported bounds.");
    }

    std::vector<RasterPdfPageView> page_views;
    page_views.reserve(report.pages.size());
    std::size_t total_pixels = 0U;
    constexpr double kPointsPerInch = 72.0;
    for (std::size_t index = 0U; index < report.pages.size(); ++index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto& page = report.pages[index];
        if (page.input_index != index) {
            return invalid_input("Scan PDF export preserves original input order; report pages must not be reordered.");
        }
        if (page.output_width == 0U || page.output_height == 0U ||
            page.output_width > kScanBatchDeskewerMaximumDimension ||
            page.output_height > kScanBatchDeskewerMaximumDimension) {
            return invalid_input("A processed scan page has invalid dimensions for PDF export.");
        }
        const auto width = static_cast<std::size_t>(page.output_width);
        const auto height = static_cast<std::size_t>(page.output_height);
        if (width > std::numeric_limits<std::size_t>::max() / height) {
            return invalid_input("A processed scan page exceeds the PDF pixel bound.");
        }
        const auto pixels = width * height;
        if (pixels > kScanBatchDeskewerMaximumPagePixels ||
            pixels > kScanBatchDeskewerMaximumBatchPixels -
                         std::min(total_pixels, kScanBatchDeskewerMaximumBatchPixels) ||
            pixels > options.encoder.maximum_total_pixels -
                         std::min(total_pixels, options.encoder.maximum_total_pixels) ||
            pixels > std::numeric_limits<std::size_t>::max() / 4U ||
            page.preview_rgba.size() != pixels * 4U) {
            return invalid_input("Processed scan previews exceed the PDF pixel limit or have incomplete RGBA data.");
        }
        total_pixels += pixels;
        const double page_width_points = static_cast<double>(page.output_width) * kPointsPerInch / options.dpi;
        const double page_height_points = static_cast<double>(page.output_height) * kPointsPerInch / options.dpi;
        page_views.push_back({page.preview_rgba, page.output_width, page.output_height,
                              width * 4U, 0U, 0U, page.output_width, page.output_height,
                              page_width_points, page_height_points, 0.0, 0.0,
                              page_width_points, page_height_points});
    }

    if (cancellation.stop_requested()) return cancelled();
    return encode_raster_pdf(page_views, options.encoder, cancellation);
}

} // namespace nudglet::diagnostics
