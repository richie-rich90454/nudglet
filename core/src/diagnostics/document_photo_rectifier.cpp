// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/document_photo_rectifier.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <queue>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError fail(OperationErrorCode code, const char* message) {
    return OperationError{code, message};
}

[[nodiscard]] double distance(DocumentPhotoPoint first, DocumentPhotoPoint second) noexcept {
    return std::hypot(second.x - first.x, second.y - first.y);
}

[[nodiscard]] double cross(DocumentPhotoPoint first, DocumentPhotoPoint second,
                           DocumentPhotoPoint third) noexcept {
    return (second.x - first.x) * (third.y - second.y) -
           (second.y - first.y) * (third.x - second.x);
}

[[nodiscard]] bool valid_quadrilateral(const DocumentPhotoQuadrilateral& quadrilateral,
                                       std::uint32_t width, std::uint32_t height) noexcept {
    const auto& points = quadrilateral.corners;
    for (const auto& point : points) {
        if (!std::isfinite(point.x) || !std::isfinite(point.y) || point.x < 0.0 || point.y < 0.0 ||
            point.x > static_cast<double>(width - 1U) || point.y > static_cast<double>(height - 1U)) {
            return false;
        }
    }
    // A strict positive cross product both rejects crossed/concave corners and enforces the
    // documented clockwise-in-image-space ordering (top-left through bottom-left).
    for (std::size_t index = 0U; index < points.size(); ++index) {
        if (cross(points[index], points[(index + 1U) % points.size()],
                  points[(index + 2U) % points.size()]) <= 1.0e-6) {
            return false;
        }
        if (distance(points[index], points[(index + 1U) % points.size()]) < 2.0) return false;
    }
    return true;
}

[[nodiscard]] bool solve_homography(const DocumentPhotoQuadrilateral& quadrilateral,
                                    std::array<double, 8U>& coefficients) noexcept {
    // Solve the eight unknowns of a unit-square-to-source projective transform using partial
    // pivoting. The final denominator coefficient is fixed at one, removing scale ambiguity.
    std::array<std::array<double, 9U>, 8U> matrix{};
    constexpr std::array<DocumentPhotoPoint, 4U> unit_corners{{
        {0.0, 0.0}, {1.0, 0.0}, {1.0, 1.0}, {0.0, 1.0},
    }};
    for (std::size_t index = 0U; index < 4U; ++index) {
        const double u = unit_corners[index].x;
        const double v = unit_corners[index].y;
        const double x = quadrilateral.corners[index].x;
        const double y = quadrilateral.corners[index].y;
        auto& x_row = matrix[index * 2U];
        x_row = {u, v, 1.0, 0.0, 0.0, 0.0, -x * u, -x * v, x};
        auto& y_row = matrix[index * 2U + 1U];
        y_row = {0.0, 0.0, 0.0, u, v, 1.0, -y * u, -y * v, y};
    }

    for (std::size_t column = 0U; column < coefficients.size(); ++column) {
        std::size_t pivot = column;
        for (std::size_t row = column + 1U; row < matrix.size(); ++row) {
            if (std::abs(matrix[row][column]) > std::abs(matrix[pivot][column])) pivot = row;
        }
        if (std::abs(matrix[pivot][column]) < 1.0e-10) return false;
        if (pivot != column) std::swap(matrix[pivot], matrix[column]);
        const double divisor = matrix[column][column];
        for (std::size_t entry = column; entry < matrix[column].size(); ++entry) {
            matrix[column][entry] /= divisor;
        }
        for (std::size_t row = 0U; row < matrix.size(); ++row) {
            if (row == column) continue;
            const double factor = matrix[row][column];
            for (std::size_t entry = column; entry < matrix[row].size(); ++entry) {
                matrix[row][entry] -= factor * matrix[column][entry];
            }
        }
    }
    for (std::size_t index = 0U; index < coefficients.size(); ++index) {
        coefficients[index] = matrix[index][8U];
        if (!std::isfinite(coefficients[index])) return false;
    }
    return true;
}

[[nodiscard]] bool map_unit_square(const std::array<double, 8U>& h, double u, double v,
                                   DocumentPhotoPoint& output) noexcept {
    const double denominator = h[6U] * u + h[7U] * v + 1.0;
    if (!std::isfinite(denominator) || std::abs(denominator) < 1.0e-10) return false;
    output.x = (h[0U] * u + h[1U] * v + h[2U]) / denominator;
    output.y = (h[3U] * u + h[4U] * v + h[5U]) / denominator;
    return std::isfinite(output.x) && std::isfinite(output.y);
}

[[nodiscard]] bool checked_image_size(std::uint32_t width, std::uint32_t height,
                                      std::size_t maximum_pixels, std::size_t maximum_bytes,
                                      std::size_t& row_stride, std::size_t& total_bytes) noexcept {
    if (width == 0U || height == 0U || width > kDocumentPhotoRectifierMaximumDimension ||
        height > kDocumentPhotoRectifierMaximumDimension ||
        static_cast<std::size_t>(width) > maximum_pixels / static_cast<std::size_t>(height) ||
        static_cast<std::size_t>(width) > std::numeric_limits<std::size_t>::max() / 3U) {
        return false;
    }
    row_stride = static_cast<std::size_t>(width) * 3U;
    if (static_cast<std::size_t>(height) > std::numeric_limits<std::size_t>::max() / row_stride) return false;
    total_bytes = row_stride * static_cast<std::size_t>(height);
    return total_bytes <= maximum_bytes;
}

[[nodiscard]] DocumentPhotoPoint oriented_unit_point(double output_u, double output_v,
                                                      DocumentPhotoOrientation orientation) noexcept {
    switch (orientation) {
    case DocumentPhotoOrientation::upright: return {output_u, output_v};
    case DocumentPhotoOrientation::clockwise_90: return {output_v, 1.0 - output_u};
    case DocumentPhotoOrientation::clockwise_180: return {1.0 - output_u, 1.0 - output_v};
    case DocumentPhotoOrientation::clockwise_270: return {1.0 - output_v, output_u};
    }
    return {output_u, output_v};
}

[[nodiscard]] DocumentPhotoPoint curve_corrected_unit_point(double u, double v,
                                                             const DocumentPhotoRectifierOptions& options) noexcept {
    if (options.top_edge_sag_fraction <= 0.0 && options.bottom_edge_sag_fraction <= 0.0) return {u, v};
    const double inward_profile = std::sin(std::numbers::pi_v<double> * u);
    const double observed_v = v + options.top_edge_sag_fraction * inward_profile * (1.0 - v) -
                              options.bottom_edge_sag_fraction * inward_profile * v;
    return {u, observed_v};
}

void sample_rgb(const DocumentPhotoRasterView& image, double x, double y,
                std::array<std::uint8_t, 3U>& pixel) noexcept {
    const double clamped_x = std::clamp(x, 0.0, static_cast<double>(image.width - 1U));
    const double clamped_y = std::clamp(y, 0.0, static_cast<double>(image.height - 1U));
    const auto x0 = static_cast<std::uint32_t>(std::floor(clamped_x));
    const auto y0 = static_cast<std::uint32_t>(std::floor(clamped_y));
    const auto x1 = std::min(x0 + 1U, image.width - 1U);
    const auto y1 = std::min(y0 + 1U, image.height - 1U);
    const double fx = clamped_x - static_cast<double>(x0);
    const double fy = clamped_y - static_cast<double>(y0);
    const std::array<std::size_t, 4U> offsets{{
        static_cast<std::size_t>(y0) * image.row_stride + static_cast<std::size_t>(x0) * 3U,
        static_cast<std::size_t>(y0) * image.row_stride + static_cast<std::size_t>(x1) * 3U,
        static_cast<std::size_t>(y1) * image.row_stride + static_cast<std::size_t>(x0) * 3U,
        static_cast<std::size_t>(y1) * image.row_stride + static_cast<std::size_t>(x1) * 3U,
    }};
    for (std::size_t channel = 0U; channel < pixel.size(); ++channel) {
        const double top = static_cast<double>(image.rgb24[offsets[0U] + channel]) * (1.0 - fx) +
                           static_cast<double>(image.rgb24[offsets[1U] + channel]) * fx;
        const double bottom = static_cast<double>(image.rgb24[offsets[2U] + channel]) * (1.0 - fx) +
                              static_cast<double>(image.rgb24[offsets[3U] + channel]) * fx;
        pixel[channel] = static_cast<std::uint8_t>(std::clamp(std::lround(top * (1.0 - fy) + bottom * fy),
                                                              0L, 255L));
    }
}

[[nodiscard]] std::uint8_t luminance(const std::uint8_t* pixel) noexcept {
    const auto value = (77U * static_cast<unsigned>(pixel[0U]) +
                        150U * static_cast<unsigned>(pixel[1U]) +
                        29U * static_cast<unsigned>(pixel[2U]) + 128U) >> 8U;
    return static_cast<std::uint8_t>(value);
}

[[nodiscard]] bool correct_illumination(RectifiedDocumentPreview& image, double strength,
                                        std::stop_token cancellation) {
    // Estimate the paper field with coarse 8x8-cell 90th-percentile luminance, then bilinearly
    // interpolate. Coarse cells avoid treating individual text strokes as illumination changes.
    if (strength <= 0.0 || image.width < 16U || image.height < 16U) return true;
    constexpr std::size_t grid_width = 8U;
    constexpr std::size_t grid_height = 8U;
    using Histogram = std::array<std::uint32_t, 256U>;
    std::vector<Histogram> histograms(grid_width * grid_height);
    for (std::uint32_t y = 0U; y < image.height; ++y) {
        if (cancellation.stop_requested()) return false;
        const auto cell_y = std::min(grid_height - 1U,
            static_cast<std::size_t>(y) * grid_height / image.height);
        for (std::uint32_t x = 0U; x < image.width; ++x) {
            const auto cell_x = std::min(grid_width - 1U,
                static_cast<std::size_t>(x) * grid_width / image.width);
            const auto offset = static_cast<std::size_t>(y) * image.row_stride + static_cast<std::size_t>(x) * 3U;
            ++histograms[cell_y * grid_width + cell_x][luminance(image.rgb24.data() + offset)];
        }
    }

    std::array<double, grid_width * grid_height> background{};
    for (std::size_t cell = 0U; cell < histograms.size(); ++cell) {
        std::uint64_t count = 0U;
        for (const auto value : histograms[cell]) count += value;
        if (count == 0U) return true;
        const std::uint64_t target = (count * 9U + 9U) / 10U;
        std::uint64_t cumulative = 0U;
        std::size_t level = 0U;
        for (; level < histograms[cell].size(); ++level) {
            cumulative += histograms[cell][level];
            if (cumulative >= target) break;
        }
        background[cell] = static_cast<double>(std::min<std::size_t>(level, 255U));
    }
    // The paper reference must be robust to cells dominated by dark content: averaging every
    // cell percentile would drag the reference below the actual paper level and darken clean
    // paper. The median of the cell estimates stays on the paper level.
    auto sorted_background = background;
    std::sort(sorted_background.begin(), sorted_background.end());
    const double global_background = sorted_background[sorted_background.size() / 2U];
    if (global_background < 32.0) return true;

    for (std::uint32_t y = 0U; y < image.height; ++y) {
        if (cancellation.stop_requested()) return false;
        const double grid_y = (static_cast<double>(y) + 0.5) * grid_height / image.height - 0.5;
        const auto gy0 = static_cast<std::size_t>(std::clamp(std::floor(grid_y), 0.0,
                                                            static_cast<double>(grid_height - 1U)));
        const auto gy1 = std::min(gy0 + 1U, grid_height - 1U);
        const double fy = std::clamp(grid_y - static_cast<double>(gy0), 0.0, 1.0);
        for (std::uint32_t x = 0U; x < image.width; ++x) {
            const double grid_x = (static_cast<double>(x) + 0.5) * grid_width / image.width - 0.5;
            const auto gx0 = static_cast<std::size_t>(std::clamp(std::floor(grid_x), 0.0,
                                                                static_cast<double>(grid_width - 1U)));
            const auto gx1 = std::min(gx0 + 1U, grid_width - 1U);
            const double fx = std::clamp(grid_x - static_cast<double>(gx0), 0.0, 1.0);
            const double top = background[gy0 * grid_width + gx0] * (1.0 - fx) +
                               background[gy0 * grid_width + gx1] * fx;
            const double bottom = background[gy1 * grid_width + gx0] * (1.0 - fx) +
                                  background[gy1 * grid_width + gx1] * fx;
            const double local = std::max(32.0, top * (1.0 - fy) + bottom * fy);
            const double correction = std::clamp(global_background / local, 0.75, 1.5);
            const double factor = 1.0 + strength * (correction - 1.0);
            const auto offset = static_cast<std::size_t>(y) * image.row_stride + static_cast<std::size_t>(x) * 3U;
            const double old_luma = static_cast<double>(luminance(image.rgb24.data() + offset));
            const double new_luma = std::clamp(old_luma * factor, 0.0, 255.0);
            const double scale = old_luma <= 1.0 ? 1.0 : new_luma / old_luma;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                image.rgb24[offset + channel] = static_cast<std::uint8_t>(std::clamp(
                    std::lround(static_cast<double>(image.rgb24[offset + channel]) * scale), 0L, 255L));
            }
        }
    }
    return true;
}

void cleanup_background(RectifiedDocumentPreview& image, std::uint8_t threshold) noexcept {
    for (std::size_t offset = 0U; offset < image.rgb24.size(); offset += 3U) {
        if (image.rgb24[offset] >= threshold && image.rgb24[offset + 1U] >= threshold &&
            image.rgb24[offset + 2U] >= threshold) {
            image.rgb24[offset] = 255U;
            image.rgb24[offset + 1U] = 255U;
            image.rgb24[offset + 2U] = 255U;
        }
    }
}

struct HoughLine { double theta{}; double rho{}; std::uint32_t votes{}; };
struct ParallelLinePair { HoughLine low; HoughLine high; double mean_theta{}; };

[[nodiscard]] double angular_distance(double first, double second) noexcept {
    constexpr double pi = std::numbers::pi_v<double>;
    double difference = std::fmod(std::abs(first - second), pi);
    return std::min(difference, pi - difference);
}

[[nodiscard]] double aligned_rho(const HoughLine& line, double reference_theta) noexcept {
    constexpr double pi = std::numbers::pi_v<double>;
    double difference = line.theta - reference_theta;
    bool flipped = false;
    while (difference > pi / 2.0) { difference -= pi; flipped = !flipped; }
    while (difference < -pi / 2.0) { difference += pi; flipped = !flipped; }
    return flipped ? -line.rho : line.rho;
}

[[nodiscard]] HoughLine line_aligned_to(HoughLine line, double reference_theta) noexcept {
    constexpr double pi = std::numbers::pi_v<double>;
    double difference = line.theta - reference_theta;
    while (difference > pi / 2.0) { difference -= pi; line.theta -= pi; line.rho = -line.rho; }
    while (difference < -pi / 2.0) { difference += pi; line.theta += pi; line.rho = -line.rho; }
    return line;
}

[[nodiscard]] double mean_normal(double first, double second) noexcept {
    double result = 0.5 * std::atan2(std::sin(2.0 * first) + std::sin(2.0 * second),
                                     std::cos(2.0 * first) + std::cos(2.0 * second));
    if (result < 0.0) result += std::numbers::pi_v<double>;
    return result;
}

[[nodiscard]] bool intersect_lines(const HoughLine& first, const HoughLine& second,
                                   DocumentPhotoPoint& point) noexcept {
    const double a1 = std::cos(first.theta), b1 = std::sin(first.theta);
    const double a2 = std::cos(second.theta), b2 = std::sin(second.theta);
    const double determinant = a1 * b2 - a2 * b1;
    if (!std::isfinite(determinant) || std::abs(determinant) < 0.2) return false;
    point.x = (first.rho * b2 - second.rho * b1) / determinant;
    point.y = (a1 * second.rho - a2 * first.rho) / determinant;
    return std::isfinite(point.x) && std::isfinite(point.y);
}

[[nodiscard]] double polygon_area(const std::array<DocumentPhotoPoint, 4U>& points) noexcept {
    double twice_area{};
    for (std::size_t index = 0U; index < points.size(); ++index) {
        const auto& current = points[index];
        const auto& next = points[(index + 1U) % points.size()];
        twice_area += current.x * next.y - next.x * current.y;
    }
    return std::abs(twice_area) * 0.5;
}

[[nodiscard]] bool order_detection_corners(std::array<DocumentPhotoPoint, 4U>& points,
                                           std::uint32_t width, std::uint32_t height) noexcept {
    DocumentPhotoPoint center{};
    for (const auto& point : points) { center.x += point.x * 0.25; center.y += point.y * 0.25; }
    std::sort(points.begin(), points.end(), [&](const auto& first, const auto& second) {
        return std::atan2(first.y - center.y, first.x - center.x) <
               std::atan2(second.y - center.y, second.x - center.x);
    });
    const auto first = std::min_element(points.begin(), points.end(), [](const auto& a, const auto& b) {
        return a.x + a.y == b.x + b.y ? a.y < b.y : a.x + a.y < b.x + b.y;
    });
    std::rotate(points.begin(), first, points.end());
    const double max_x = static_cast<double>(width - 1U), max_y = static_cast<double>(height - 1U);
    for (const auto& point : points)
        if (point.x < -0.02 * max_x || point.y < -0.02 * max_y ||
            point.x > 1.02 * max_x || point.y > 1.02 * max_y) return false;
    for (std::size_t index = 0U; index < points.size(); ++index)
        if (cross(points[index], points[(index + 1U) % 4U], points[(index + 2U) % 4U]) <= 1.0) return false;
    const double area = polygon_area(points);
    const double image_area = static_cast<double>(width) * height;
    if (area < image_area * 0.08 || area > image_area * 0.98) return false;
    const double page_width = (distance(points[0U], points[1U]) + distance(points[2U], points[3U])) * 0.5;
    const double page_height = (distance(points[1U], points[2U]) + distance(points[3U], points[0U])) * 0.5;
    if (page_width < 8.0 || page_height < 8.0) return false;
    const double aspect = page_width / page_height;
    return std::isfinite(aspect) && aspect >= 0.20 && aspect <= 5.0;
}

[[nodiscard]] double measure_edge_support(const std::array<DocumentPhotoPoint, 4U>& points,
                                          const std::vector<std::uint8_t>& nearby_edges,
                                          std::uint32_t width, std::uint32_t height,
                                          double& minimum_side_support) noexcept {
    double total{};
    minimum_side_support = 1.0;
    for (std::size_t side = 0U; side < 4U; ++side) {
        const auto& start = points[side];
        const auto& end = points[(side + 1U) % 4U];
        const auto samples = static_cast<std::size_t>(std::clamp(std::lround(distance(start, end)), 16L, 96L));
        std::size_t supported{};
        for (std::size_t sample = 0U; sample < samples; ++sample) {
            const double t = (static_cast<double>(sample) + 0.5) / static_cast<double>(samples);
            const auto x = static_cast<std::int64_t>(std::lround(start.x + (end.x - start.x) * t));
            const auto y = static_cast<std::int64_t>(std::lround(start.y + (end.y - start.y) * t));
            if (x >= 0 && y >= 0 && x < width && y < height &&
                nearby_edges[static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)] != 0U) ++supported;
        }
        const double support = static_cast<double>(supported) / static_cast<double>(samples);
        minimum_side_support = std::min(minimum_side_support, support);
        total += support;
    }
    return total * 0.25;
}

[[nodiscard]] bool valid_detection_raster(const DocumentPhotoRasterView& image,
                                         const DocumentPhotoCornerDetectionOptions& options) noexcept {
    if (image.width < 16U || image.height < 16U ||
        image.width > kDocumentPhotoRectifierMaximumDimension || image.height > kDocumentPhotoRectifierMaximumDimension ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kDocumentPhotoRectifierMaximumBytes ||
        options.maximum_pixels == 0U || options.maximum_pixels > kDocumentPhotoRectifierMaximumPixels ||
        options.maximum_dimension == 0U || options.maximum_dimension > kDocumentPhotoRectifierMaximumDimension ||
        options.maximum_analysis_dimension < 128U || options.maximum_analysis_dimension > 2'048U ||
        image.width > options.maximum_dimension || image.height > options.maximum_dimension ||
        static_cast<std::size_t>(image.width) > options.maximum_pixels / image.height ||
        static_cast<std::size_t>(image.width) > std::numeric_limits<std::size_t>::max() / 3U) return false;
    const auto minimum_stride = static_cast<std::size_t>(image.width) * 3U;
    if (image.row_stride < minimum_stride || image.height > std::numeric_limits<std::size_t>::max() / image.row_stride) return false;
    const auto bytes = image.row_stride * static_cast<std::size_t>(image.height);
    return bytes <= options.maximum_input_bytes && image.rgb24.size() >= bytes;
}

} // namespace

OperationResult<DocumentPhotoRectifierResult>
rectify_document_photo(const DocumentPhotoRasterView& image,
                       const DocumentPhotoQuadrilateral& quadrilateral,
                       const DocumentPhotoRectifierOptions& options,
                       std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document rectification was cancelled.");
    if (image.width == 0U || image.height == 0U ||
        image.width > kDocumentPhotoRectifierMaximumDimension ||
        image.height > kDocumentPhotoRectifierMaximumDimension ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kDocumentPhotoRectifierMaximumBytes ||
        options.maximum_output_bytes == 0U || options.maximum_output_bytes > kDocumentPhotoRectifierMaximumBytes ||
        options.maximum_pixels == 0U || options.maximum_pixels > kDocumentPhotoRectifierMaximumPixels ||
        options.maximum_dimension == 0U || options.maximum_dimension > kDocumentPhotoRectifierMaximumDimension ||
        !std::isfinite(options.illumination_correction_strength) ||
        options.illumination_correction_strength < 0.0 || options.illumination_correction_strength > 0.8 ||
        !std::isfinite(options.top_edge_sag_fraction) || options.top_edge_sag_fraction < 0.0 ||
        options.top_edge_sag_fraction > 0.15 || !std::isfinite(options.bottom_edge_sag_fraction) ||
        options.bottom_edge_sag_fraction < 0.0 || options.bottom_edge_sag_fraction > 0.15 ||
        (options.background_whiten_threshold && *options.background_whiten_threshold < 200U)) {
        return fail(OperationErrorCode::invalid_input, "Document rectifier input or limits are outside supported bounds.");
    }
    if (image.width > options.maximum_dimension || image.height > options.maximum_dimension) {
        return fail(OperationErrorCode::invalid_input, "Image dimensions exceed the configured rectifier limit.");
    }

    std::size_t minimum_row_stride{};
    std::size_t input_bytes{};
    if (!checked_image_size(image.width, image.height, options.maximum_pixels,
                            options.maximum_input_bytes, minimum_row_stride, input_bytes) ||
        image.row_stride < minimum_row_stride || image.height > std::numeric_limits<std::size_t>::max() / image.row_stride ||
        image.rgb24.size() < image.row_stride * static_cast<std::size_t>(image.height)) {
        return fail(OperationErrorCode::invalid_input, "RGB24 image layout is invalid or exceeds configured limits.");
    }
    const std::size_t actual_input_bytes = image.row_stride * static_cast<std::size_t>(image.height);
    if (actual_input_bytes > options.maximum_input_bytes || !valid_quadrilateral(quadrilateral, image.width, image.height)) {
        return fail(OperationErrorCode::invalid_input, "Image bytes or document corner selection are outside supported bounds.");
    }
    if (options.orientation != DocumentPhotoOrientation::upright &&
        options.orientation != DocumentPhotoOrientation::clockwise_90 &&
        options.orientation != DocumentPhotoOrientation::clockwise_180 &&
        options.orientation != DocumentPhotoOrientation::clockwise_270) {
        return fail(OperationErrorCode::invalid_input, "Document orientation is invalid.");
    }

    const auto& points = quadrilateral.corners;
    const double document_width = (distance(points[0U], points[1U]) + distance(points[3U], points[2U])) * 0.5;
    const double document_height = (distance(points[0U], points[3U]) + distance(points[1U], points[2U])) * 0.5;
    const bool quarter_turn = options.orientation == DocumentPhotoOrientation::clockwise_90 ||
                              options.orientation == DocumentPhotoOrientation::clockwise_270;
    const double raw_output_width = quarter_turn ? document_height : document_width;
    const double raw_output_height = quarter_turn ? document_width : document_height;
    if (!std::isfinite(raw_output_width) || !std::isfinite(raw_output_height) ||
        raw_output_width > static_cast<double>(options.maximum_dimension) + 1.0 ||
        raw_output_height > static_cast<double>(options.maximum_dimension) + 1.0) {
        return fail(OperationErrorCode::invalid_input, "Selected document output dimensions exceed configured limits.");
    }
    const auto output_width = static_cast<std::uint32_t>(std::max(2.0, std::round(raw_output_width)));
    const auto output_height = static_cast<std::uint32_t>(std::max(2.0, std::round(raw_output_height)));
    std::size_t output_row_stride{};
    std::size_t output_bytes{};
    if (!checked_image_size(output_width, output_height, options.maximum_pixels,
                            options.maximum_output_bytes, output_row_stride, output_bytes) ||
        output_width > options.maximum_dimension || output_height > options.maximum_dimension) {
        return fail(OperationErrorCode::invalid_input, "Rectified preview exceeds configured output limits.");
    }

    std::array<double, 8U> homography{};
    if (!solve_homography(quadrilateral, homography)) {
        return fail(OperationErrorCode::invalid_input, "Selected document corners do not define a stable perspective transform.");
    }
    DocumentPhotoRectifierResult result;
    result.preview.width = output_width;
    result.preview.height = output_height;
    result.preview.row_stride = output_row_stride;
    result.preview.rgb24.resize(output_bytes);
    for (std::uint32_t y = 0U; y < output_height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document rectification was cancelled.");
        const double output_v = static_cast<double>(y) / static_cast<double>(output_height - 1U);
        for (std::uint32_t x = 0U; x < output_width; ++x) {
            const double output_u = static_cast<double>(x) / static_cast<double>(output_width - 1U);
            const auto oriented_point = oriented_unit_point(output_u, output_v, options.orientation);
            const auto document_point = curve_corrected_unit_point(oriented_point.x, oriented_point.y, options);
            DocumentPhotoPoint source_point{};
            if (!map_unit_square(homography, document_point.x, document_point.y, source_point) ||
                source_point.x < -1.0e-5 || source_point.y < -1.0e-5 ||
                source_point.x > static_cast<double>(image.width - 1U) + 1.0e-5 ||
                source_point.y > static_cast<double>(image.height - 1U) + 1.0e-5) {
                return fail(OperationErrorCode::invalid_input, "Perspective transform maps outside the selected image.");
            }
            std::array<std::uint8_t, 3U> pixel{};
            sample_rgb(image, source_point.x, source_point.y, pixel);
            const auto destination = static_cast<std::size_t>(y) * output_row_stride + static_cast<std::size_t>(x) * 3U;
            std::copy(pixel.begin(), pixel.end(), result.preview.rgb24.begin() + static_cast<std::ptrdiff_t>(destination));
        }
    }

    if (options.illumination_correction_strength > 0.0 && output_width >= 16U && output_height >= 16U) {
        if (!correct_illumination(result.preview, options.illumination_correction_strength, cancellation)) {
            return fail(OperationErrorCode::cancelled, "Document rectification was cancelled.");
        }
    }
    if (options.background_whiten_threshold) cleanup_background(result.preview, *options.background_whiten_threshold);
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document rectification was cancelled.");

    result.metadata.source_width = image.width;
    result.metadata.source_height = image.height;
    result.metadata.preview_width = output_width;
    result.metadata.preview_height = output_height;
    result.metadata.selected_corners = quadrilateral;
    result.metadata.orientation = options.orientation;
    result.metadata.estimated_document_width_pixels = document_width;
    result.metadata.estimated_document_height_pixels = document_height;
    result.metadata.perspective_corrected = true;
    result.metadata.orientation_corrected = options.orientation != DocumentPhotoOrientation::upright;
    result.metadata.illumination_corrected = options.illumination_correction_strength > 0.0 &&
                                             output_width >= 16U && output_height >= 16U;
    result.metadata.background_cleanup_applied = options.background_whiten_threshold.has_value();
    result.metadata.curvature_corrected = options.top_edge_sag_fraction > 0.0 ||
                                         options.bottom_edge_sag_fraction > 0.0;
    result.metadata.top_edge_sag_fraction = options.top_edge_sag_fraction;
    result.metadata.bottom_edge_sag_fraction = options.bottom_edge_sag_fraction;
    result.metadata.review_recommended = true;
    return result;
}

OperationResult<DocumentPhotoCornerDetection>
detect_document_photo_quadrilateral(const DocumentPhotoRasterView& image,
                                    const DocumentPhotoCornerDetectionOptions& options,
                                    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
    if (!valid_detection_raster(image, options))
        return fail(OperationErrorCode::invalid_input, "RGB24 image layout or corner-detection limits are invalid.");

    const double scale = std::min(1.0, static_cast<double>(options.maximum_analysis_dimension) /
        static_cast<double>(std::max(image.width, image.height)));
    const auto width = std::max(16U, static_cast<std::uint32_t>(std::lround(image.width * scale)));
    const auto height = std::max(16U, static_cast<std::uint32_t>(std::lround(image.height * scale)));
    const auto pixels = static_cast<std::size_t>(width) * height;
    std::vector<std::uint8_t> gray(pixels);
    for (std::uint32_t y = 0U; y < height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        const auto sy = std::min(image.height - 1U, static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * image.height / height));
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto sx = std::min(image.width - 1U, static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * image.width / width));
            gray[static_cast<std::size_t>(y) * width + x] = luminance(image.rgb24.data() +
                static_cast<std::size_t>(sy) * image.row_stride + static_cast<std::size_t>(sx) * 3U);
        }
    }

    std::vector<std::uint16_t> magnitude(pixels);
    std::vector<std::int16_t> gx_values(pixels), gy_values(pixels);
    std::uint16_t max_magnitude{};
    for (std::uint32_t y = 1U; y + 1U < height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        for (std::uint32_t x = 1U; x + 1U < width; ++x) {
            const auto at = [&](std::uint32_t px, std::uint32_t py) { return static_cast<int>(gray[static_cast<std::size_t>(py) * width + px]); };
            const int gx = -at(x - 1U, y - 1U) + at(x + 1U, y - 1U) - 2 * at(x - 1U, y) + 2 * at(x + 1U, y) - at(x - 1U, y + 1U) + at(x + 1U, y + 1U);
            const int gy = -at(x - 1U, y - 1U) - 2 * at(x, y - 1U) - at(x + 1U, y - 1U) + at(x - 1U, y + 1U) + 2 * at(x, y + 1U) + at(x + 1U, y + 1U);
            const auto index = static_cast<std::size_t>(y) * width + x;
            magnitude[index] = static_cast<std::uint16_t>(std::min(1'442.0, std::hypot(gx, gy)));
            gx_values[index] = static_cast<std::int16_t>(gx); gy_values[index] = static_cast<std::int16_t>(gy);
            max_magnitude = std::max(max_magnitude, magnitude[index]);
        }
    }

    constexpr std::size_t theta_bins = 180U;
    constexpr double pi = std::numbers::pi_v<double>;
    const auto max_rho = static_cast<std::size_t>(std::ceil(std::hypot(width - 1U, height - 1U)));
    const auto rho_bins = max_rho * 2U + 1U;
    std::vector<std::uint32_t> accumulator(theta_bins * rho_bins);
    std::array<double, theta_bins> cosine{}, sine{};
    for (std::size_t theta = 0U; theta < theta_bins; ++theta) {
        const double angle = static_cast<double>(theta) * pi / theta_bins;
        cosine[theta] = std::cos(angle); sine[theta] = std::sin(angle);
    }
    const auto edge_threshold = static_cast<std::uint16_t>(std::max(72U, static_cast<unsigned>(max_magnitude) / 12U));
    for (std::uint32_t y = 1U; y + 1U < height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        for (std::uint32_t x = 1U; x + 1U < width; ++x) {
            const auto index = static_cast<std::size_t>(y) * width + x;
            if (magnitude[index] < edge_threshold) continue;
            double angle = std::atan2(static_cast<double>(gy_values[index]), static_cast<double>(gx_values[index]));
            if (angle < 0.0) angle += pi;
            if (angle >= pi) angle -= pi;
            const int center = static_cast<int>(std::lround(angle * theta_bins / pi)) % static_cast<int>(theta_bins);
            const auto weight = static_cast<std::uint32_t>(std::min<std::uint16_t>(magnitude[index], 510U));
            for (int delta = -2; delta <= 2; ++delta) {
                const auto theta = static_cast<std::size_t>((center + delta + static_cast<int>(theta_bins)) % static_cast<int>(theta_bins));
                const auto rho = static_cast<std::int64_t>(std::lround(x * cosine[theta] + y * sine[theta]));
                const auto bin = static_cast<std::size_t>(static_cast<std::int64_t>(max_rho) + rho);
                if (bin < rho_bins) accumulator[theta * rho_bins + bin] += weight;
            }
        }
    }

    struct MinPeakFirst { bool operator()(const HoughLine& a, const HoughLine& b) const noexcept { return a.votes > b.votes; } };
    std::priority_queue<HoughLine, std::vector<HoughLine>, MinPeakFirst> peaks;
    const auto minimum_votes = static_cast<std::uint32_t>(std::max<std::uint64_t>(1'800U,
        static_cast<std::uint64_t>(std::min(width, height)) * 35U));
    for (std::size_t theta = 0U; theta < theta_bins; ++theta) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        for (std::size_t rho = 4U; rho + 4U < rho_bins; ++rho) {
            const auto votes = accumulator[theta * rho_bins + rho];
            if (votes < minimum_votes) continue;
            bool peak = true;
            for (int dt = -2; dt <= 2 && peak; ++dt) {
                const auto nt = static_cast<std::int64_t>(theta) + dt;
                if (nt < 0 || nt >= static_cast<std::int64_t>(theta_bins)) continue;
                for (int dr = -7; dr <= 7; ++dr) {
                    const auto nr = static_cast<std::int64_t>(rho) + dr;
                    if (nr >= 0 && nr < static_cast<std::int64_t>(rho_bins) &&
                        accumulator[static_cast<std::size_t>(nt) * rho_bins + static_cast<std::size_t>(nr)] > votes) { peak = false; break; }
                }
            }
            if (peak) {
                peaks.push({static_cast<double>(theta) * pi / theta_bins,
                    static_cast<double>(static_cast<std::int64_t>(rho) - static_cast<std::int64_t>(max_rho)), votes});
                if (peaks.size() > 96U) peaks.pop();
            }
        }
    }
    std::vector<HoughLine> raw_lines;
    while (!peaks.empty()) { raw_lines.push_back(peaks.top()); peaks.pop(); }
    std::sort(raw_lines.begin(), raw_lines.end(), [](const auto& a, const auto& b) { return a.votes > b.votes; });
    std::vector<HoughLine> lines;
    for (const auto& candidate : raw_lines) {
        bool duplicate = false;
        for (const auto& existing : lines)
            if (angular_distance(candidate.theta, existing.theta) <= 5.0 * pi / 180.0 &&
                std::abs(aligned_rho(candidate, existing.theta) - existing.rho) <= 14.0) { duplicate = true; break; }
        if (!duplicate) lines.push_back(candidate);
        if (lines.size() == 28U) break;
    }

    std::vector<ParallelLinePair> pairs;
    for (std::size_t i = 0U; i < lines.size(); ++i) for (std::size_t j = i + 1U; j < lines.size(); ++j) {
        if (angular_distance(lines[i].theta, lines[j].theta) > 28.0 * pi / 180.0) continue;
        const double mean = mean_normal(lines[i].theta, lines[j].theta);
        auto low = line_aligned_to(lines[i], mean), high = line_aligned_to(lines[j], mean);
        if (low.rho > high.rho) std::swap(low, high);
        const double separation = high.rho - low.rho;
        if (separation >= std::min(width, height) * 0.12 && separation <= std::hypot(width, height) * 1.4)
            pairs.push_back({low, high, mean});
    }

    std::vector<std::uint8_t> nearby_edges(pixels);
    for (std::uint32_t y = 1U; y + 1U < height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        for (std::uint32_t x = 1U; x + 1U < width; ++x) {
            if (magnitude[static_cast<std::size_t>(y) * width + x] < edge_threshold) continue;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
                nearby_edges[static_cast<std::size_t>(static_cast<std::int64_t>(y) + dy) * width +
                             static_cast<std::size_t>(static_cast<std::int64_t>(x) + dx)] = 1U;
        }
    }
    double best_score{}, second_score{}, best_support{};
    std::array<DocumentPhotoPoint, 4U> best_points{};
    std::size_t combination{};
    for (std::size_t i = 0U; i < pairs.size(); ++i) for (std::size_t j = i + 1U; j < pairs.size(); ++j) {
        if ((combination++ & 127U) == 0U && cancellation.stop_requested())
            return fail(OperationErrorCode::cancelled, "Document corner detection was cancelled.");
        if (std::abs(angular_distance(pairs[i].mean_theta, pairs[j].mean_theta) - pi / 2.0) > 40.0 * pi / 180.0) continue;
        std::array<DocumentPhotoPoint, 4U> points{};
        if (!intersect_lines(pairs[i].low, pairs[j].low, points[0U]) ||
            !intersect_lines(pairs[i].high, pairs[j].low, points[1U]) ||
            !intersect_lines(pairs[i].high, pairs[j].high, points[2U]) ||
            !intersect_lines(pairs[i].low, pairs[j].high, points[3U]) ||
            !order_detection_corners(points, width, height)) continue;
        double minimum_support{};
        const double support = measure_edge_support(points, nearby_edges, width, height, minimum_support);
        if (minimum_support < 0.10) continue;
        const double fraction = polygon_area(points) / (static_cast<double>(width) * height);
        const double votes = static_cast<double>(pairs[i].low.votes + pairs[i].high.votes + pairs[j].low.votes + pairs[j].high.votes);
        const double perimeter = distance(points[0U], points[1U]) + distance(points[1U], points[2U]) +
                                 distance(points[2U], points[3U]) + distance(points[3U], points[0U]);
        const double vote_quality = std::clamp(votes / std::max(1.0, perimeter * 90.0), 0.0, 1.0);
        const double score = support * (0.55 + 0.45 * vote_quality) * (0.70 + 0.30 * std::sqrt(fraction));
        if (score > best_score) { second_score = best_score; best_score = score; best_points = points; best_support = support; }
        else if (score > second_score) second_score = score;
    }
    if (best_score <= 0.0) return fail(OperationErrorCode::unsupported,
        "No clear four-sided document boundary was detected. Select or refine the corners manually.");
    const double scale_x = static_cast<double>(image.width - 1U) / (width - 1U);
    const double scale_y = static_cast<double>(image.height - 1U) / (height - 1U);
    DocumentPhotoCornerDetection result;
    for (std::size_t i = 0U; i < 4U; ++i) result.quadrilateral.corners[i] = {
        std::clamp(best_points[i].x * scale_x, 0.0, static_cast<double>(image.width - 1U)),
        std::clamp(best_points[i].y * scale_y, 0.0, static_cast<double>(image.height - 1U))};
    const double margin = second_score <= 0.0 ? 0.5 : std::clamp((best_score - second_score) / best_score, 0.0, 1.0);
    result.edge_support = std::clamp(best_support, 0.0, 1.0);
    result.confidence = std::clamp(best_support * (0.65 + 0.35 * margin), 0.0, 1.0);
    result.review_required = true;
    return result;
}

OperationResult<std::vector<std::uint8_t>>
encode_document_photo_preview_ppm(const RectifiedDocumentPreview& preview,
                                  std::size_t maximum_output_bytes,
                                  std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "PPM preview encoding was cancelled.");
    if (preview.width == 0U || preview.height == 0U || preview.width > kDocumentPhotoRectifierMaximumDimension ||
        preview.height > kDocumentPhotoRectifierMaximumDimension || maximum_output_bytes == 0U ||
        maximum_output_bytes > kDocumentPhotoRectifierMaximumPreviewBytes ||
        static_cast<std::size_t>(preview.width) > kDocumentPhotoRectifierMaximumPixels / preview.height ||
        static_cast<std::size_t>(preview.width) > std::numeric_limits<std::size_t>::max() / 3U)
        return fail(OperationErrorCode::invalid_input, "PPM preview dimensions or output limit are invalid.");
    const auto packed_row = static_cast<std::size_t>(preview.width) * 3U;
    if (preview.row_stride < packed_row || preview.height > std::numeric_limits<std::size_t>::max() / preview.row_stride ||
        preview.rgb24.size() < preview.row_stride * preview.height)
        return fail(OperationErrorCode::invalid_input, "PPM preview RGB24 layout is invalid.");
    const std::string header = "P6\n" + std::to_string(preview.width) + " " +
                               std::to_string(preview.height) + "\n255\n";
    const auto pixel_bytes = packed_row * static_cast<std::size_t>(preview.height);
    if (header.size() > maximum_output_bytes || pixel_bytes > maximum_output_bytes - header.size())
        return fail(OperationErrorCode::invalid_input, "PPM preview exceeds the configured output-byte limit.");
    std::vector<std::uint8_t> encoded;
    encoded.reserve(header.size() + pixel_bytes);
    encoded.insert(encoded.end(), header.begin(), header.end());
    for (std::uint32_t y = 0U; y < preview.height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "PPM preview encoding was cancelled.");
        const auto begin = static_cast<std::size_t>(y) * preview.row_stride;
        encoded.insert(encoded.end(), preview.rgb24.begin() + static_cast<std::ptrdiff_t>(begin),
                       preview.rgb24.begin() + static_cast<std::ptrdiff_t>(begin + packed_row));
    }
    return encoded;
}

} // namespace nudglet::diagnostics
