// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstdint>
#include <optional>
#include <stop_token>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kImagePrintPreflightMaximumPixelDimension = 1'000'000U;
inline constexpr double kImagePrintPreflightMaximumDpi = 100'000.0;
inline constexpr double kImagePrintPreflightMaximumPhysicalDimensionInches = 100'000.0;
inline constexpr std::uint64_t kImagePrintPreflightMaximumRequiredPixelDimension = 100'000'000ULL;

struct ImagePrintPreflightRequest {
    std::uint32_t pixel_width{};
    std::uint32_t pixel_height{};
    std::optional<double> metadata_dpi_x;
    std::optional<double> metadata_dpi_y;
    std::optional<double> target_print_width_inches;
    std::optional<double> target_print_height_inches;
    std::optional<double> minimum_required_ppi;
};

struct ImagePrintPreflightReport {
    std::uint32_t pixel_width{};
    std::uint32_t pixel_height{};
    std::optional<double> metadata_dpi_x;
    std::optional<double> metadata_dpi_y;
    std::optional<double> metadata_print_width_inches;
    std::optional<double> metadata_print_height_inches;
    std::optional<double> target_print_width_inches;
    std::optional<double> target_print_height_inches;
    std::optional<double> maximum_print_width_inches;
    std::optional<double> maximum_print_height_inches;
    std::optional<double> effective_ppi_x;
    std::optional<double> effective_ppi_y;
    std::optional<double> minimum_required_ppi;
    std::optional<std::uint64_t> required_pixel_width;
    std::optional<std::uint64_t> required_pixel_height;
    std::optional<double> horizontal_upscale_factor;
    std::optional<double> vertical_upscale_factor;
    bool upscaling_required{};
    bool effective_ppi_evaluated{};
    bool minimum_ppi_evaluated{};
    bool metadata_dpi_differs_from_effective_ppi{};
    bool pixel_dimensions_are_sufficient{};
    bool resampling_quality_can_be_assessed{};
};

// Computes physical size and effective PPI from pixel geometry. DPI metadata is reported
// separately and never substitutes for the actual pixel dimensions. No pixels are resampled.
[[nodiscard]] OperationResult<ImagePrintPreflightReport>
inspect_image_print_size(const ImagePrintPreflightRequest& request,
                         std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
