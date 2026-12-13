// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_print_preflight.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_positive_bounded(const std::optional<double>& value, double maximum) noexcept {
    return !value || (std::isfinite(*value) && *value > 0.0 && *value <= maximum);
}

[[nodiscard]] std::optional<std::uint64_t> required_pixels(double inches, double ppi) noexcept {
    const double required = std::ceil(inches * ppi);
    if (!std::isfinite(required) || required < 1.0 ||
        required > static_cast<double>(kImagePrintPreflightMaximumRequiredPixelDimension)) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(required);
}

[[nodiscard]] bool differs(double left, double right) noexcept {
    const double scale = std::max({1.0, std::abs(left), std::abs(right)});
    return std::abs(left - right) > scale * 1.0e-6;
}

} // namespace

OperationResult<ImagePrintPreflightReport>
inspect_image_print_size(const ImagePrintPreflightRequest& request, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Image print preflight was cancelled."};
    }
    if (request.pixel_width == 0U || request.pixel_height == 0U ||
        request.pixel_width > kImagePrintPreflightMaximumPixelDimension ||
        request.pixel_height > kImagePrintPreflightMaximumPixelDimension ||
        !valid_positive_bounded(request.metadata_dpi_x, kImagePrintPreflightMaximumDpi) ||
        !valid_positive_bounded(request.metadata_dpi_y, kImagePrintPreflightMaximumDpi) ||
        !valid_positive_bounded(request.target_print_width_inches,
                                kImagePrintPreflightMaximumPhysicalDimensionInches) ||
        !valid_positive_bounded(request.target_print_height_inches,
                                kImagePrintPreflightMaximumPhysicalDimensionInches) ||
        !valid_positive_bounded(request.minimum_required_ppi, kImagePrintPreflightMaximumDpi)) {
        return invalid("Pixel dimensions and optional print measurements are outside the supported bounds.");
    }
    if (request.target_print_width_inches.has_value() != request.target_print_height_inches.has_value()) {
        return invalid("Target print width and height must be supplied together.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Image print preflight was cancelled."};
    }

    ImagePrintPreflightReport report;
    report.pixel_width = request.pixel_width;
    report.pixel_height = request.pixel_height;
    report.metadata_dpi_x = request.metadata_dpi_x;
    report.metadata_dpi_y = request.metadata_dpi_y;
    report.target_print_width_inches = request.target_print_width_inches;
    report.target_print_height_inches = request.target_print_height_inches;
    report.minimum_required_ppi = request.minimum_required_ppi;
    report.effective_ppi_evaluated = request.target_print_width_inches.has_value();
    report.minimum_ppi_evaluated = request.minimum_required_ppi.has_value();
    if (request.minimum_required_ppi) {
        report.maximum_print_width_inches = static_cast<double>(request.pixel_width) / *request.minimum_required_ppi;
        report.maximum_print_height_inches = static_cast<double>(request.pixel_height) / *request.minimum_required_ppi;
    }
    if (request.metadata_dpi_x) {
        report.metadata_print_width_inches = static_cast<double>(request.pixel_width) / *request.metadata_dpi_x;
    }
    if (request.metadata_dpi_y) {
        report.metadata_print_height_inches = static_cast<double>(request.pixel_height) / *request.metadata_dpi_y;
    }
    if (request.target_print_width_inches && request.target_print_height_inches) {
        report.effective_ppi_x = static_cast<double>(request.pixel_width) / *request.target_print_width_inches;
        report.effective_ppi_y = static_cast<double>(request.pixel_height) / *request.target_print_height_inches;
        report.metadata_dpi_differs_from_effective_ppi =
            (request.metadata_dpi_x && differs(*request.metadata_dpi_x, *report.effective_ppi_x)) ||
            (request.metadata_dpi_y && differs(*request.metadata_dpi_y, *report.effective_ppi_y));
    }
    if (request.minimum_required_ppi) {
        const auto required_width = request.target_print_width_inches
                                       ? required_pixels(*request.target_print_width_inches, *request.minimum_required_ppi)
                                       : std::nullopt;
        const auto required_height = request.target_print_height_inches
                                        ? required_pixels(*request.target_print_height_inches, *request.minimum_required_ppi)
                                        : std::nullopt;
        if (request.target_print_width_inches && (!required_width || !required_height)) {
            return invalid("The requested print size and PPI exceed the required pixel-dimension limit.");
        }
        report.required_pixel_width = required_width;
        report.required_pixel_height = required_height;
        if (required_width && required_height) {
            report.horizontal_upscale_factor = static_cast<double>(*required_width) / request.pixel_width;
            report.vertical_upscale_factor = static_cast<double>(*required_height) / request.pixel_height;
            report.upscaling_required = *required_width > request.pixel_width || *required_height > request.pixel_height;
            report.pixel_dimensions_are_sufficient = !report.upscaling_required;
        }
    }
    // Pixel dimensions alone cannot predict resampling quality or recover missing detail.
    report.resampling_quality_can_be_assessed = false;
    return report;
}

} // namespace nudglet::diagnostics
