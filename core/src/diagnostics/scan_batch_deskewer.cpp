// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scan_batch_deskewer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kAnalysisMaximumDimension = 128U;
constexpr std::size_t kMaximumSinglePageBytes = 64U << 20U;
constexpr double kMinimumBoundaryCoverage = 0.20;
constexpr double kMinimumBoundaryBoxCoverage = 0.25;

struct Raster {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> rgba;
};

struct ForegroundSummary {
    bool found{};
    ScanRasterRect bounds{};
    std::size_t count{};
};

struct BoundarySummary {
    bool found{};
    ScanRasterRect bounds{};
    double confidence{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Scan batch deskew preview was cancelled."};
}

[[nodiscard]] std::size_t bytes_per_pixel(ScanRasterPixelFormat format) noexcept {
    switch (format) {
    case ScanRasterPixelFormat::luminance8:
        return 1U;
    case ScanRasterPixelFormat::rgb24:
    case ScanRasterPixelFormat::bgr24:
        return 3U;
    case ScanRasterPixelFormat::rgba32:
    case ScanRasterPixelFormat::bgra32:
        return 4U;
    }
    return 0U;
}

[[nodiscard]] bool valid_options(const ScanDeskewerOptions& options) noexcept {
    const bool orientation_valid = options.target_orientation == ScanTargetOrientation::preserve ||
                                   options.target_orientation == ScanTargetOrientation::portrait ||
                                   options.target_orientation == ScanTargetOrientation::landscape;
    return orientation_valid && options.maximum_pages > 0U &&
           options.maximum_pages <= kScanBatchDeskewerMaximumPages && options.maximum_batch_pixels > 0U &&
           options.maximum_batch_pixels <= kScanBatchDeskewerMaximumBatchPixels &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kScanBatchDeskewerMaximumOutputBytes &&
           std::isfinite(options.maximum_skew_degrees) && options.maximum_skew_degrees >= 0.0 &&
           options.maximum_skew_degrees <= 10.0 && std::isfinite(options.skew_search_step_degrees) &&
           options.skew_search_step_degrees >= 0.05 && options.skew_search_step_degrees <= 1.0 &&
           std::isfinite(options.minimum_deskew_confidence) &&
           options.minimum_deskew_confidence >= 0.0 && options.minimum_deskew_confidence <= 1.0 &&
           std::isfinite(options.blank_foreground_ratio_threshold) &&
           options.blank_foreground_ratio_threshold >= 0.0 && options.blank_foreground_ratio_threshold <= 1.0 &&
           std::isfinite(options.target_margin_ratio) && options.target_margin_ratio >= 0.0 &&
           options.target_margin_ratio <= 0.25 && options.minimum_foreground_pixels_for_nonblank > 0U;
}

[[nodiscard]] OperationResult<std::size_t> required_input_bytes(const ScanRasterView& image) {
    if (image.width == 0U || image.height == 0U || image.width > kScanBatchDeskewerMaximumDimension ||
        image.height > kScanBatchDeskewerMaximumDimension) {
        return invalid_input("Scan dimensions must be nonzero and at most 8192 pixels per side.");
    }
    const auto pixels = static_cast<std::uint64_t>(image.width) * image.height;
    if (pixels > kScanBatchDeskewerMaximumPagePixels) {
        return invalid_input("A scan page exceeds the 16-megapixel limit.");
    }
    const auto bpp = bytes_per_pixel(image.pixel_format);
    if (bpp == 0U) {
        return invalid_input("Scan page uses an unsupported pixel format.");
    }
    const auto tight_stride = static_cast<std::size_t>(image.width) * bpp;
    const auto stride = image.row_stride == 0U ? tight_stride : image.row_stride;
    if (stride < tight_stride || stride > kMaximumSinglePageBytes ||
        stride > std::numeric_limits<std::size_t>::max() / image.height) {
        return invalid_input("Scan row stride is inconsistent or exceeds the 64 MiB page limit.");
    }
    const auto required = stride * image.height;
    if (required > kMaximumSinglePageBytes || image.pixels.size() < required ||
        image.pixels.size() > kMaximumSinglePageBytes) {
        return invalid_input("Scan pixel buffer does not cover every row or exceeds the 64 MiB page limit.");
    }
    return required;
}

[[nodiscard]] std::uint8_t luminance_at(const Raster& raster, std::uint32_t x, std::uint32_t y) noexcept {
    const auto offset = (static_cast<std::size_t>(y) * raster.width + x) * 4U;
    const auto red = static_cast<unsigned>(raster.rgba[offset]);
    const auto green = static_cast<unsigned>(raster.rgba[offset + 1U]);
    const auto blue = static_cast<unsigned>(raster.rgba[offset + 2U]);
    return static_cast<std::uint8_t>((306U * red + 601U * green + 117U * blue + 512U) >> 10U);
}

[[nodiscard]] std::uint8_t source_channel(const ScanRasterView& image, std::uint32_t x, std::uint32_t y,
                                          std::size_t channel) noexcept {
    const auto bpp = bytes_per_pixel(image.pixel_format);
    const auto stride = image.row_stride == 0U ? static_cast<std::size_t>(image.width) * bpp : image.row_stride;
    const auto* pixel = image.pixels.data() + static_cast<std::size_t>(y) * stride +
                        static_cast<std::size_t>(x) * bpp;
    if (image.pixel_format == ScanRasterPixelFormat::luminance8) {
        return channel == 3U ? static_cast<std::uint8_t>(255U) : pixel[0U];
    }
    const bool bgr = image.pixel_format == ScanRasterPixelFormat::bgr24 ||
                     image.pixel_format == ScanRasterPixelFormat::bgra32;
    if (channel == 0U) {
        return pixel[bgr ? 2U : 0U];
    }
    if (channel == 1U) {
        return pixel[1U];
    }
    if (channel == 2U) {
        return pixel[bgr ? 0U : 2U];
    }
    return bpp == 4U ? pixel[3U] : static_cast<std::uint8_t>(255U);
}

[[nodiscard]] std::uint8_t composite_channel(std::uint8_t channel, std::uint8_t alpha) noexcept {
    return static_cast<std::uint8_t>((static_cast<unsigned>(channel) * alpha +
                                      255U * (255U - alpha) + 127U) /
                                     255U);
}

[[nodiscard]] bool make_rgba(const ScanRasterView& input, Raster& output, std::stop_token cancellation) {
    output.width = input.width;
    output.height = input.height;
    const auto pixels = static_cast<std::size_t>(input.width) * input.height;
    output.rgba.resize(pixels * 4U);
    for (std::uint32_t y = 0U; y < input.height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        for (std::uint32_t x = 0U; x < input.width; ++x) {
            const auto destination = (static_cast<std::size_t>(y) * input.width + x) * 4U;
            const auto alpha = source_channel(input, x, y, 3U);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                output.rgba[destination + channel] =
                    composite_channel(source_channel(input, x, y, channel), alpha);
            }
            output.rgba[destination + 3U] = 255U;
        }
    }
    return true;
}

[[nodiscard]] bool rotate_quarter_turns(Raster& raster, std::uint8_t turns, std::stop_token cancellation) {
    turns = static_cast<std::uint8_t>(turns % 4U);
    while (turns-- > 0U) {
        const auto output_width = raster.height;
        const auto output_height = raster.width;
        std::vector<std::uint8_t> rotated(static_cast<std::size_t>(output_width) * output_height * 4U, 255U);
        for (std::uint32_t y = 0U; y < raster.height; ++y) {
            if ((y & 31U) == 0U && cancellation.stop_requested()) {
                return false;
            }
            for (std::uint32_t x = 0U; x < raster.width; ++x) {
                const auto output_x = raster.height - 1U - y;
                const auto output_y = x;
                const auto source = (static_cast<std::size_t>(y) * raster.width + x) * 4U;
                const auto destination = (static_cast<std::size_t>(output_y) * output_width + output_x) * 4U;
                std::copy_n(raster.rgba.begin() + static_cast<std::ptrdiff_t>(source), 4U,
                            rotated.begin() + static_cast<std::ptrdiff_t>(destination));
            }
        }
        raster.width = output_width;
        raster.height = output_height;
        raster.rgba = std::move(rotated);
    }
    return true;
}

[[nodiscard]] std::uint8_t median_border_luminance(const Raster& raster, const ScanRasterRect& bounds) {
    std::vector<std::uint8_t> samples;
    const auto step = std::max(1U, std::max(bounds.width, bounds.height) / 64U);
    const auto right = bounds.x + bounds.width - 1U;
    const auto bottom = bounds.y + bounds.height - 1U;
    samples.reserve(static_cast<std::size_t>(bounds.width / step + bounds.height / step + 2U) * 2U);
    for (std::uint32_t x = bounds.x; x <= right; x += step) {
        samples.push_back(luminance_at(raster, x, bounds.y));
        if (bottom != bounds.y) {
            samples.push_back(luminance_at(raster, x, bottom));
        }
    }
    for (std::uint32_t y = bounds.y + step; y < bottom; y += step) {
        samples.push_back(luminance_at(raster, bounds.x, y));
        if (right != bounds.x) {
            samples.push_back(luminance_at(raster, right, y));
        }
    }
    if (samples.empty()) {
        return 255U;
    }
    const auto middle = samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2U);
    std::nth_element(samples.begin(), middle, samples.end());
    return *middle;
}

[[nodiscard]] BoundarySummary detect_page_boundary(const Raster& raster, std::uint8_t contrast,
                                                    std::stop_token cancellation, bool& was_cancelled) {
    BoundarySummary result;
    result.bounds = {0U, 0U, raster.width, raster.height};
    const auto full = result.bounds;
    const auto background = median_border_luminance(raster, full);
    const auto scale_x = std::max(1U, (raster.width + kAnalysisMaximumDimension - 1U) /
                                          kAnalysisMaximumDimension);
    const auto scale_y = std::max(1U, (raster.height + kAnalysisMaximumDimension - 1U) /
                                          kAnalysisMaximumDimension);
    const auto columns = (raster.width + scale_x - 1U) / scale_x;
    const auto rows = (raster.height + scale_y - 1U) / scale_y;
    std::uint32_t min_x = columns;
    std::uint32_t min_y = rows;
    std::uint32_t max_x = 0U;
    std::uint32_t max_y = 0U;
    std::size_t contrasted = 0U;
    const auto total = static_cast<std::size_t>(columns) * rows;
    for (std::uint32_t gy = 0U; gy < rows; ++gy) {
        if ((gy & 15U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return result;
        }
        const auto y = std::min(raster.height - 1U, gy * scale_y + scale_y / 2U);
        for (std::uint32_t gx = 0U; gx < columns; ++gx) {
            const auto x = std::min(raster.width - 1U, gx * scale_x + scale_x / 2U);
            const auto value = luminance_at(raster, x, y);
            const auto difference = value > background ? value - background : background - value;
            if (difference >= contrast) {
                ++contrasted;
                min_x = std::min(min_x, gx);
                min_y = std::min(min_y, gy);
                max_x = std::max(max_x, gx);
                max_y = std::max(max_y, gy);
            }
        }
    }
    if (contrasted == 0U || total == 0U) {
        return result;
    }
    const auto occupancy = static_cast<double>(contrasted) / static_cast<double>(total);
    const auto box_width = max_x - min_x + 1U;
    const auto box_height = max_y - min_y + 1U;
    const auto box_coverage = static_cast<double>(box_width) * box_height / static_cast<double>(total);
    result.confidence = std::clamp(std::min(occupancy / 0.5, box_coverage / 0.75), 0.0, 1.0);
    if (occupancy < kMinimumBoundaryCoverage || box_coverage < kMinimumBoundaryBoxCoverage) {
        return result;
    }
    const auto x = min_x * scale_x;
    const auto y = min_y * scale_y;
    const auto right = std::min(raster.width, (max_x + 1U) * scale_x);
    const auto bottom = std::min(raster.height, (max_y + 1U) * scale_y);
    if (right <= x || bottom <= y) {
        return result;
    }
    result.bounds = {x, y, right - x, bottom - y};
    result.found = true;
    return result;
}

[[nodiscard]] bool is_foreground(std::uint8_t luminance, std::uint8_t background,
                                 std::uint8_t threshold) noexcept {
    if (background >= 128U) {
        return luminance < threshold;
    }
    return luminance > static_cast<std::uint8_t>(255U - threshold);
}

[[nodiscard]] ForegroundSummary find_foreground(const Raster& raster, const ScanRasterRect& region,
                                                std::uint8_t threshold, std::stop_token cancellation,
                                                bool& was_cancelled) {
    ForegroundSummary result;
    const auto background = median_border_luminance(raster, region);
    const auto right = region.x + region.width;
    const auto bottom = region.y + region.height;
    auto min_x = right;
    auto min_y = bottom;
    auto max_x = region.x;
    auto max_y = region.y;
    for (std::uint32_t y = region.y; y < bottom; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return result;
        }
        for (std::uint32_t x = region.x; x < right; ++x) {
            if (is_foreground(luminance_at(raster, x, y), background, threshold)) {
                ++result.count;
                min_x = std::min(min_x, x);
                min_y = std::min(min_y, y);
                max_x = std::max(max_x, x);
                max_y = std::max(max_y, y);
            }
        }
    }
    if (result.count > 0U) {
        result.found = true;
        result.bounds = {min_x, min_y, max_x - min_x + 1U, max_y - min_y + 1U};
    }
    return result;
}

[[nodiscard]] bool remove_isolated_speckles(Raster& raster, const ScanRasterRect& region,
                                            std::uint8_t threshold, std::stop_token cancellation,
                                            std::size_t& removed) {
    const auto background = median_border_luminance(raster, region);
    const auto area = static_cast<std::size_t>(region.width) * region.height;
    std::vector<std::uint8_t> mask(area, 0U);
    for (std::uint32_t y = 0U; y < region.height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        for (std::uint32_t x = 0U; x < region.width; ++x) {
            mask[static_cast<std::size_t>(y) * region.width + x] =
                is_foreground(luminance_at(raster, region.x + x, region.y + y), background, threshold) ? 1U : 0U;
        }
    }
    for (std::uint32_t y = 0U; y < region.height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        for (std::uint32_t x = 0U; x < region.width; ++x) {
            const auto index = static_cast<std::size_t>(y) * region.width + x;
            if (mask[index] == 0U) {
                continue;
            }
            bool neighbor = false;
            const auto y0 = y == 0U ? 0U : y - 1U;
            const auto y1 = std::min(region.height - 1U, y + 1U);
            const auto x0 = x == 0U ? 0U : x - 1U;
            const auto x1 = std::min(region.width - 1U, x + 1U);
            for (auto ny = y0; ny <= y1 && !neighbor; ++ny) {
                for (auto nx = x0; nx <= x1; ++nx) {
                    if (nx != x || ny != y) {
                        neighbor = mask[static_cast<std::size_t>(ny) * region.width + nx] != 0U;
                        if (neighbor) {
                            break;
                        }
                    }
                }
            }
            if (!neighbor) {
                const auto absolute_x = x + region.x;
                const auto absolute_y = y + region.y;
                const auto offset = (static_cast<std::size_t>(absolute_y) * raster.width + absolute_x) * 4U;
                raster.rgba[offset] = 255U;
                raster.rgba[offset + 1U] = 255U;
                raster.rgba[offset + 2U] = 255U;
                ++removed;
            }
        }
    }
    return true;
}

struct SkewEstimate {
    double correction_degrees{};
    double confidence{};
};

[[nodiscard]] SkewEstimate estimate_skew(const Raster& raster, const ScanRasterRect& region,
                                         const ScanDeskewerOptions& options, std::stop_token cancellation,
                                         bool& was_cancelled) {
    SkewEstimate estimate;
    if (options.maximum_skew_degrees == 0.0 || region.width < 8U || region.height < 8U) {
        return estimate;
    }
    const auto background = median_border_luminance(raster, region);
    const auto scale_x = std::max(1U, (region.width + kAnalysisMaximumDimension - 1U) /
                                          kAnalysisMaximumDimension);
    const auto scale_y = std::max(1U, (region.height + kAnalysisMaximumDimension - 1U) /
                                          kAnalysisMaximumDimension);
    const auto columns = (region.width + scale_x - 1U) / scale_x;
    const auto rows = (region.height + scale_y - 1U) / scale_y;
    std::vector<std::pair<double, double>> points;
    points.reserve(static_cast<std::size_t>(columns) * rows / 3U);
    for (std::uint32_t gy = 0U; gy < rows; ++gy) {
        if ((gy & 15U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return estimate;
        }
        const auto y = std::min(region.height - 1U, gy * scale_y + scale_y / 2U);
        for (std::uint32_t gx = 0U; gx < columns; ++gx) {
            const auto x = std::min(region.width - 1U, gx * scale_x + scale_x / 2U);
            if (is_foreground(luminance_at(raster, region.x + x, region.y + y), background,
                              options.foreground_threshold)) {
                points.emplace_back(static_cast<double>(x), static_cast<double>(y));
            }
        }
    }
    if (points.size() < 12U) {
        return estimate;
    }
    const auto max_steps = static_cast<std::size_t>(std::ceil(2.0 * options.maximum_skew_degrees /
                                                              options.skew_search_step_degrees)) + 1U;
    std::vector<std::pair<double, double>> scores;
    scores.reserve(max_steps);
    const auto center_x = (static_cast<double>(columns) - 1.0) / 2.0;
    const auto center_y = (static_cast<double>(rows) - 1.0) / 2.0;
    const auto padding = static_cast<std::uint32_t>(std::ceil(columns *
        std::sin(options.maximum_skew_degrees * kPi / 180.0))) + 2U;
    for (std::size_t step = 0U; step < max_steps; ++step) {
        if (cancellation.stop_requested()) {
            was_cancelled = true;
            return estimate;
        }
        const auto transform_angle = -options.maximum_skew_degrees +
                                     static_cast<double>(step) * options.skew_search_step_degrees;
        if (transform_angle > options.maximum_skew_degrees + 1e-9) {
            break;
        }
        const auto radians = transform_angle * kPi / 180.0;
        const auto cosine = std::cos(radians);
        const auto sine = std::sin(radians);
        std::vector<std::uint32_t> projection(static_cast<std::size_t>(rows) + 2U * padding + 2U, 0U);
        for (const auto& point : points) {
            const auto y = (point.second - center_y) * cosine - (point.first - center_x) * sine + center_y;
            const auto bin_signed = static_cast<std::int64_t>(std::llround(y)) + padding;
            if (bin_signed >= 0 && static_cast<std::size_t>(bin_signed) < projection.size()) {
                ++projection[static_cast<std::size_t>(bin_signed)];
            }
        }
        long double concentration = 0.0L;
        for (const auto count : projection) {
            concentration += static_cast<long double>(count) * count;
        }
        scores.emplace_back(transform_angle, static_cast<double>(concentration));
    }
    if (scores.size() < 3U) {
        return estimate;
    }
    const auto best = std::max_element(scores.begin(), scores.end(), [](const auto& left, const auto& right) {
        return left.second < right.second;
    });
    const auto zero = std::min_element(scores.begin(), scores.end(), [](const auto& left, const auto& right) {
        return std::abs(left.first) < std::abs(right.first);
    });
    double runner_up = 0.0;
    for (const auto& candidate : scores) {
        if (std::abs(candidate.first - best->first) > options.skew_search_step_degrees * 1.5) {
            runner_up = std::max(runner_up, candidate.second);
        }
    }
    if (best->second <= 0.0 || zero->second <= 0.0) {
        return estimate;
    }
    const auto improvement = std::clamp((best->second - zero->second) / best->second, 0.0, 1.0);
    const auto distinct_peak = std::clamp((best->second - runner_up) / best->second * 6.0, 0.0, 1.0);
    estimate.confidence = std::clamp(0.75 * improvement + 0.25 * distinct_peak, 0.0, 1.0);
    // Projection coordinates use the opposite sign from a clockwise image rotation.
    estimate.correction_degrees = -best->first;
    return estimate;
}

[[nodiscard]] bool rotate_arbitrary(Raster& raster, double clockwise_degrees,
                                    std::size_t max_output_pixels, std::stop_token cancellation) {
    const auto radians = clockwise_degrees * kPi / 180.0;
    const auto cosine = std::cos(radians);
    const auto sine = std::sin(radians);
    const auto center_x = (static_cast<double>(raster.width) - 1.0) / 2.0;
    const auto center_y = (static_cast<double>(raster.height) - 1.0) / 2.0;
    const std::array<std::pair<double, double>, 4U> corners{{
        {-center_x, -center_y}, {center_x, -center_y}, {-center_x, center_y}, {center_x, center_y}}};
    auto min_x = std::numeric_limits<double>::infinity();
    auto min_y = min_x;
    auto max_x = -min_x;
    auto max_y = -min_x;
    for (const auto& corner : corners) {
        const auto x = cosine * corner.first - sine * corner.second;
        const auto y = sine * corner.first + cosine * corner.second;
        min_x = std::min(min_x, x);
        max_x = std::max(max_x, x);
        min_y = std::min(min_y, y);
        max_y = std::max(max_y, y);
    }
    const auto output_width_d = std::ceil(max_x - min_x + 1.0);
    const auto output_height_d = std::ceil(max_y - min_y + 1.0);
    if (!std::isfinite(output_width_d) || !std::isfinite(output_height_d) || output_width_d < 1.0 ||
        output_height_d < 1.0 || output_width_d > kScanBatchDeskewerMaximumDimension ||
        output_height_d > kScanBatchDeskewerMaximumDimension ||
        output_width_d * output_height_d > static_cast<double>(max_output_pixels)) {
        return false;
    }
    const auto output_width = static_cast<std::uint32_t>(output_width_d);
    const auto output_height = static_cast<std::uint32_t>(output_height_d);
    std::vector<std::uint8_t> output(static_cast<std::size_t>(output_width) * output_height * 4U, 255U);
    const auto output_center_x = (static_cast<double>(output_width) - 1.0) / 2.0;
    const auto output_center_y = (static_cast<double>(output_height) - 1.0) / 2.0;
    for (std::uint32_t y = 0U; y < output_height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        for (std::uint32_t x = 0U; x < output_width; ++x) {
            const auto dx = static_cast<double>(x) - output_center_x;
            const auto dy = static_cast<double>(y) - output_center_y;
            const auto source_x = cosine * dx + sine * dy + center_x;
            const auto source_y = -sine * dx + cosine * dy + center_y;
            if (source_x < 0.0 || source_y < 0.0 || source_x > raster.width - 1U ||
                source_y > raster.height - 1U) {
                continue;
            }
            const auto x0 = static_cast<std::uint32_t>(std::floor(source_x));
            const auto y0 = static_cast<std::uint32_t>(std::floor(source_y));
            const auto x1 = std::min(raster.width - 1U, x0 + 1U);
            const auto y1 = std::min(raster.height - 1U, y0 + 1U);
            const auto fx = source_x - x0;
            const auto fy = source_y - y0;
            const auto dst = (static_cast<std::size_t>(y) * output_width + x) * 4U;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const auto at = [&](std::uint32_t sx, std::uint32_t sy) {
                    return static_cast<double>(raster.rgba[(static_cast<std::size_t>(sy) * raster.width + sx) * 4U +
                                                           channel]);
                };
                const auto top = at(x0, y0) * (1.0 - fx) + at(x1, y0) * fx;
                const auto bottom = at(x0, y1) * (1.0 - fx) + at(x1, y1) * fx;
                output[dst + channel] = static_cast<std::uint8_t>(std::clamp(
                    std::lround(top * (1.0 - fy) + bottom * fy), 0L, 255L));
            }
            output[dst + 3U] = 255U;
        }
    }
    raster.width = output_width;
    raster.height = output_height;
    raster.rgba = std::move(output);
    return true;
}

[[nodiscard]] Raster crop_raster(const Raster& raster, const ScanRasterRect& bounds,
                                 std::stop_token cancellation, bool& was_cancelled) {
    Raster output;
    output.width = bounds.width;
    output.height = bounds.height;
    output.rgba.resize(static_cast<std::size_t>(output.width) * output.height * 4U, 255U);
    for (std::uint32_t y = 0U; y < bounds.height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return {};
        }
        const auto source = (static_cast<std::size_t>(bounds.y + y) * raster.width + bounds.x) * 4U;
        const auto destination = static_cast<std::size_t>(y) * bounds.width * 4U;
        std::copy_n(raster.rgba.begin() + static_cast<std::ptrdiff_t>(source),
                    static_cast<std::size_t>(bounds.width) * 4U,
                    output.rgba.begin() + static_cast<std::ptrdiff_t>(destination));
    }
    return output;
}

[[nodiscard]] bool normalize_margins(Raster& raster, const ScanRasterRect& region,
                                     const ForegroundSummary& content, double margin_ratio,
                                     std::stop_token cancellation) {
    if (!content.found || region.width < 3U || region.height < 3U) {
        return true;
    }
    const auto margin_x = static_cast<std::uint32_t>(std::round(std::min(region.width, region.height) * margin_ratio));
    const auto margin_y = margin_x;
    const auto inner_width = region.width > 2U * margin_x ? region.width - 2U * margin_x : 1U;
    const auto inner_height = region.height > 2U * margin_y ? region.height - 2U * margin_y : 1U;
    const auto scale = std::min(static_cast<double>(inner_width) / content.bounds.width,
                                static_cast<double>(inner_height) / content.bounds.height);
    if (!std::isfinite(scale) || scale <= 0.0 || scale > 4.0) {
        return true;
    }
    const auto scaled_width = std::max(1U, static_cast<std::uint32_t>(std::round(content.bounds.width * scale)));
    const auto scaled_height = std::max(1U, static_cast<std::uint32_t>(std::round(content.bounds.height * scale)));
    const auto left = region.x + (region.width - scaled_width) / 2U;
    const auto top = region.y + (region.height - scaled_height) / 2U;
    Raster output{raster.width, raster.height,
                  std::vector<std::uint8_t>(static_cast<std::size_t>(raster.width) * raster.height * 4U, 255U)};
    for (std::uint32_t y = 0U; y < scaled_height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto source_y = content.bounds.y +
                              std::min(content.bounds.height - 1U,
                                       static_cast<std::uint32_t>((static_cast<double>(y) + 0.5) / scale));
        for (std::uint32_t x = 0U; x < scaled_width; ++x) {
            const auto source_x = content.bounds.x +
                                  std::min(content.bounds.width - 1U,
                                           static_cast<std::uint32_t>((static_cast<double>(x) + 0.5) / scale));
            const auto source = (static_cast<std::size_t>(source_y) * raster.width + source_x) * 4U;
            const auto destination = (static_cast<std::size_t>(top + y) * raster.width + left + x) * 4U;
            std::copy_n(raster.rgba.begin() + static_cast<std::ptrdiff_t>(source), 4U,
                        output.rgba.begin() + static_cast<std::ptrdiff_t>(destination));
        }
    }
    raster.rgba = std::move(output.rgba);
    return true;
}

[[nodiscard]] ScanPageMargins margins_for(const ScanRasterRect& region, const ForegroundSummary& foreground) {
    if (!foreground.found || foreground.bounds.x < region.x || foreground.bounds.y < region.y) {
        return {};
    }
    const auto right = foreground.bounds.x + foreground.bounds.width;
    const auto bottom = foreground.bounds.y + foreground.bounds.height;
    const auto region_right = region.x + region.width;
    const auto region_bottom = region.y + region.height;
    if (right > region_right || bottom > region_bottom) {
        return {};
    }
    return {foreground.bounds.x - region.x, foreground.bounds.y - region.y,
            region_right - right, region_bottom - bottom};
}

[[nodiscard]] std::optional<std::uint64_t> last_numeric_run(std::string_view label) noexcept {
    std::size_t end = label.size();
    while (end > 0U && (label[end - 1U] < '0' || label[end - 1U] > '9')) {
        --end;
    }
    if (end == 0U) {
        return std::nullopt;
    }
    std::size_t begin = end;
    while (begin > 0U && label[begin - 1U] >= '0' && label[begin - 1U] <= '9') {
        --begin;
    }
    std::uint64_t value = 0U;
    for (std::size_t index = begin; index < end; ++index) {
        const auto digit = static_cast<std::uint64_t>(label[index] - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return std::nullopt;
        }
        value = value * 10U + digit;
    }
    return value;
}

template <typename Key>
[[nodiscard]] bool all_unique(const std::vector<Key>& keys) {
    auto sorted = keys;
    std::sort(sorted.begin(), sorted.end());
    return std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end();
}

void make_order_suggestion(std::span<const ScanBatchPageView> pages, ScanBatchDeskewReport& report) {
    report.suggested_page_order.resize(pages.size());
    std::iota(report.suggested_page_order.begin(), report.suggested_page_order.end(), 0U);
    bool all_explicit = std::all_of(pages.begin(), pages.end(), [](const auto& page) {
        return page.source_order_hint.has_value();
    });
    if (all_explicit) {
        std::vector<std::uint64_t> hints;
        hints.reserve(pages.size());
        for (const auto& page : pages) {
            hints.push_back(*page.source_order_hint);
        }
        if (all_unique(hints)) {
            std::stable_sort(report.suggested_page_order.begin(), report.suggested_page_order.end(),
                             [&](std::size_t left, std::size_t right) {
                                 return *pages[left].source_order_hint < *pages[right].source_order_hint;
                             });
            report.page_order_basis = ScanPageOrderBasis::explicit_order_hints;
            report.page_order_confidence = 1.0;
            return;
        }
    }
    std::vector<std::optional<std::uint64_t>> numeric;
    numeric.reserve(pages.size());
    bool all_numeric = true;
    std::vector<std::uint64_t> values;
    values.reserve(pages.size());
    for (const auto& page : pages) {
        numeric.push_back(last_numeric_run(page.source_label));
        if (!numeric.back()) {
            all_numeric = false;
        } else {
            values.push_back(*numeric.back());
        }
    }
    if (all_numeric && values.size() == pages.size() && all_unique(values)) {
        std::stable_sort(report.suggested_page_order.begin(), report.suggested_page_order.end(),
                         [&](std::size_t left, std::size_t right) { return *numeric[left] < *numeric[right]; });
        report.page_order_basis = ScanPageOrderBasis::numeric_source_labels;
        report.page_order_confidence = 0.75;
    } else {
        report.page_order_basis = ScanPageOrderBasis::input_order;
        report.page_order_confidence = pages.size() <= 1U ? 1.0 : 0.0;
    }
}

} // namespace

OperationResult<ScanBatchDeskewReport> deskew_scan_batch(std::span<const ScanBatchPageView> pages,
                                                          const ScanDeskewerOptions& options,
                                                          std::stop_token cancellation) {
    if (!valid_options(options)) {
        return invalid_input("Scan batch options contain values outside their supported ranges.");
    }
    if (pages.empty() || pages.size() > options.maximum_pages || pages.size() > kScanBatchDeskewerMaximumPages) {
        return invalid_input("Scan batch page count must be within the configured limit of 1 to maximum_pages.");
    }
    std::size_t batch_pixels = 0U;
    std::size_t input_bytes = 0U;
    for (const auto& page : pages) {
        if (page.source_label.size() > kScanBatchDeskewerMaximumLabelBytes) {
            return invalid_input("A scan source label exceeds the 4096-byte limit.");
        }
        if (page.clockwise_quarter_turns && *page.clockwise_quarter_turns > 3U) {
            return invalid_input("Explicit page rotation must be from zero through three clockwise quarter turns.");
        }
        auto input_size = required_input_bytes(page.image);
        if (const auto* error = std::get_if<OperationError>(&input_size)) {
            return *error;
        }
        const auto pixels = static_cast<std::size_t>(page.image.width) * page.image.height;
        if (pixels > options.maximum_batch_pixels - batch_pixels) {
            return invalid_input("Combined scan dimensions exceed the configured batch pixel limit.");
        }
        batch_pixels += pixels;
        const auto buffer_size = page.image.pixels.size();
        if (buffer_size > kScanBatchDeskewerMaximumInputBytes - input_bytes) {
            return invalid_input("Combined scan buffers exceed the 256 MiB input limit.");
        }
        input_bytes += buffer_size;
    }

    ScanBatchDeskewReport report;
    report.input_page_count = pages.size();
    report.total_input_pixels = batch_pixels;
    make_order_suggestion(pages, report);
    if (report.page_order_basis == ScanPageOrderBasis::input_order && pages.size() > 1U) {
        report.requires_review = true;
    }
    report.pages.reserve(pages.size());
    for (std::size_t page_index = 0U; page_index < pages.size(); ++page_index) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const auto& input = pages[page_index];
        Raster raster;
        if (!make_rgba(input.image, raster, cancellation)) {
            return cancelled();
        }
        ScanPageDeskewResult page_result;
        page_result.input_index = page_index;
        page_result.input_width = input.image.width;
        page_result.input_height = input.image.height;
        std::uint8_t turns = input.clockwise_quarter_turns.value_or(0U);
        if (!input.clockwise_quarter_turns && options.target_orientation != ScanTargetOrientation::preserve) {
            const bool want_portrait = options.target_orientation == ScanTargetOrientation::portrait;
            const bool is_portrait = raster.height >= raster.width;
            if (want_portrait != is_portrait) {
                turns = 1U;
            }
        }
        if (!rotate_quarter_turns(raster, turns, cancellation)) {
            return cancellation.stop_requested() ? OperationResult<ScanBatchDeskewReport>{cancelled()}
                                                 : OperationResult<ScanBatchDeskewReport>{invalid_input(
                                                       "Quarter-turn rotation could not be completed within bounds.")};
        }
        page_result.applied_clockwise_quarter_turns = turns;

        BoundarySummary boundary;
        boundary.bounds = {0U, 0U, raster.width, raster.height};
        if (options.detect_page_boundaries) {
            bool was_cancelled = false;
            boundary = detect_page_boundary(raster, options.page_boundary_contrast, cancellation, was_cancelled);
            if (was_cancelled) {
                return cancelled();
            }
        }
        page_result.page_boundary_detected = boundary.found;
        page_result.page_boundary_confidence = boundary.confidence;
        page_result.detected_page_bounds = boundary.bounds;
        if (options.detect_page_boundaries && !boundary.found) {
            page_result.requires_review = true;
        }

        ScanRasterRect analysis_region = boundary.found ? boundary.bounds
                                                        : ScanRasterRect{0U, 0U, raster.width, raster.height};
        if (options.remove_isolated_speckles) {
            if (!remove_isolated_speckles(raster, analysis_region, options.foreground_threshold, cancellation,
                                          page_result.isolated_speckles_removed)) {
                return cancelled();
            }
        }
        bool was_cancelled = false;
        const auto skew = options.estimate_and_apply_deskew
                              ? estimate_skew(raster, analysis_region, options, cancellation, was_cancelled)
                              : SkewEstimate{};
        if (was_cancelled) {
            return cancelled();
        }
        page_result.estimated_correction_degrees = skew.correction_degrees;
        page_result.deskew_confidence = skew.confidence;
        if (options.estimate_and_apply_deskew && options.maximum_skew_degrees > 0.0 &&
            std::abs(skew.correction_degrees) > options.skew_search_step_degrees * 0.5) {
            if (skew.confidence > 0.0 && skew.confidence >= options.minimum_deskew_confidence) {
                if (!rotate_arbitrary(raster, skew.correction_degrees,
                                      kScanBatchDeskewerMaximumPagePixels, cancellation)) {
                    if (cancellation.stop_requested()) {
                        return cancelled();
                    }
                    page_result.requires_review = true;
                } else {
                    page_result.deskew_applied = true;
                }
            } else {
                page_result.requires_review = true;
            }
        }

        if (page_result.deskew_applied) {
            page_result.detected_page_bounds = {0U, 0U, raster.width, raster.height};
            analysis_region = page_result.detected_page_bounds;
            if (options.detect_page_boundaries) {
                bool boundary_cancelled = false;
                const auto post_skew_boundary = detect_page_boundary(raster, options.page_boundary_contrast,
                                                                      cancellation, boundary_cancelled);
                if (boundary_cancelled) {
                    return cancelled();
                }
                if (post_skew_boundary.found) {
                    page_result.detected_page_bounds = post_skew_boundary.bounds;
                    page_result.page_boundary_confidence = post_skew_boundary.confidence;
                    boundary = post_skew_boundary;
                    analysis_region = boundary.bounds;
                } else {
                    boundary = {};
                    boundary.bounds = {0U, 0U, raster.width, raster.height};
                    page_result.page_boundary_detected = false;
                    page_result.page_boundary_confidence = 0.0;
                    page_result.detected_page_bounds = boundary.bounds;
                    page_result.requires_review = true;
                }
                page_result.page_boundary_detected = boundary.found;
            }
        }
        if (options.crop_to_detected_page_boundary && boundary.found) {
            auto cropped = crop_raster(raster, boundary.bounds, cancellation, was_cancelled);
            if (was_cancelled) {
                return cancelled();
            }
            raster = std::move(cropped);
            analysis_region = {0U, 0U, raster.width, raster.height};
        } else if (page_result.deskew_applied) {
            analysis_region = {0U, 0U, raster.width, raster.height};
        }

        auto foreground = find_foreground(raster, analysis_region, options.foreground_threshold,
                                          cancellation, was_cancelled);
        if (was_cancelled) {
            return cancelled();
        }
        page_result.foreground_detected = foreground.found;
        page_result.foreground_bounds = foreground.bounds;
        page_result.foreground_pixel_count = foreground.count;
        const auto analysis_pixels = static_cast<double>(analysis_region.width) * analysis_region.height;
        const auto foreground_ratio = analysis_pixels > 0.0
                                          ? static_cast<double>(foreground.count) / analysis_pixels
                                          : 0.0;
        page_result.is_blank_page = foreground.count < options.minimum_foreground_pixels_for_nonblank ||
                                    foreground_ratio <= options.blank_foreground_ratio_threshold;
        if (page_result.is_blank_page) {
            ++report.blank_page_count;
        }
        page_result.measured_margins = margins_for(analysis_region, foreground);
        if (options.normalize_margins && foreground.found && !page_result.is_blank_page) {
            if (!normalize_margins(raster, analysis_region, foreground, options.target_margin_ratio, cancellation)) {
                return cancelled();
            }
            foreground = find_foreground(raster, analysis_region, options.foreground_threshold,
                                         cancellation, was_cancelled);
            if (was_cancelled) {
                return cancelled();
            }
            page_result.foreground_detected = foreground.found;
            page_result.foreground_bounds = foreground.bounds;
            page_result.foreground_pixel_count = foreground.count;
            page_result.measured_margins = margins_for(analysis_region, foreground);
        }

        const auto preview_bytes = raster.rgba.size();
        if (preview_bytes > options.maximum_output_bytes - report.total_preview_bytes) {
            return invalid_input("Combined RGBA previews exceed the configured output byte limit.");
        }
        report.total_preview_bytes += preview_bytes;
        page_result.output_width = raster.width;
        page_result.output_height = raster.height;
        page_result.preview_rgba = std::move(raster.rgba);
        if (page_result.requires_review) {
            report.requires_review = true;
        }
        report.pages.push_back(std::move(page_result));
    }
    return report;
}

std::string_view to_string(ScanRasterPixelFormat format) noexcept {
    switch (format) {
    case ScanRasterPixelFormat::luminance8:
        return "luminance8";
    case ScanRasterPixelFormat::rgb24:
        return "rgb24";
    case ScanRasterPixelFormat::bgr24:
        return "bgr24";
    case ScanRasterPixelFormat::rgba32:
        return "rgba32";
    case ScanRasterPixelFormat::bgra32:
        return "bgra32";
    }
    return "unknown";
}

std::string_view to_string(ScanTargetOrientation orientation) noexcept {
    switch (orientation) {
    case ScanTargetOrientation::preserve:
        return "preserve";
    case ScanTargetOrientation::portrait:
        return "portrait";
    case ScanTargetOrientation::landscape:
        return "landscape";
    }
    return "unknown";
}

std::string_view to_string(ScanPageOrderBasis basis) noexcept {
    switch (basis) {
    case ScanPageOrderBasis::input_order:
        return "input_order";
    case ScanPageOrderBasis::explicit_order_hints:
        return "explicit_order_hints";
    case ScanPageOrderBasis::numeric_source_labels:
        return "numeric_source_labels";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
