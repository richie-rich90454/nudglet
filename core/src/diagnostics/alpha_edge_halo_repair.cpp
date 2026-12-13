// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/alpha_edge_halo_repair.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint32_t kPreviewCellSize = 16U;
constexpr std::size_t kPreviewMaximumBytes = 512U * 512U * 3U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Alpha-edge inspection was cancelled."};
}

[[nodiscard]] bool multiply(std::size_t left, std::size_t right, std::size_t& result) noexcept {
    if (left != 0U && right > std::numeric_limits<std::size_t>::max() / left) return false;
    result = left * right;
    return true;
}

[[nodiscard]] std::uint8_t clamp_byte(double value) noexcept {
    if (!std::isfinite(value) || value <= 0.0) return 0U;
    if (value >= 255.0) return 255U;
    return static_cast<std::uint8_t>(std::lround(value));
}

[[nodiscard]] std::size_t rgb_offset(std::uint32_t x, std::uint32_t y,
                                     std::size_t row_stride) noexcept {
    return static_cast<std::size_t>(y) * row_stride + static_cast<std::size_t>(x) * 3U;
}

[[nodiscard]] std::size_t pixel_offset(std::uint32_t x, std::uint32_t y,
                                       std::uint32_t width) noexcept {
    return static_cast<std::size_t>(y) * width + x;
}

[[nodiscard]] double color_distance(const std::array<double, 3U>& left,
                                    const std::array<double, 3U>& right) noexcept {
    const double red = left[0U] - right[0U];
    const double green = left[1U] - right[1U];
    const double blue = left[2U] - right[2U];
    return std::sqrt(red * red + green * green + blue * blue);
}

[[nodiscard]] std::array<double, 3U> read_rgb(const std::vector<std::uint8_t>& pixels,
                                               std::size_t offset) noexcept {
    return {static_cast<double>(pixels[offset]), static_cast<double>(pixels[offset + 1U]),
            static_cast<double>(pixels[offset + 2U])};
}

[[nodiscard]] bool alpha_boundary(const std::vector<std::uint8_t>& alpha, std::uint32_t width,
                                  std::uint32_t height, std::uint32_t x, std::uint32_t y) noexcept {
    const auto index = pixel_offset(x, y, width);
    const bool visible = alpha[index] >= 128U;
    const auto begin_x = x == 0U ? 0U : x - 1U;
    const auto end_x = std::min(width - 1U, x + 1U);
    const auto begin_y = y == 0U ? 0U : y - 1U;
    const auto end_y = std::min(height - 1U, y + 1U);
    for (std::uint32_t neighbor_y = begin_y; neighbor_y <= end_y; ++neighbor_y) {
        for (std::uint32_t neighbor_x = begin_x; neighbor_x <= end_x; ++neighbor_x) {
            if (neighbor_x == x && neighbor_y == y) continue;
            if ((alpha[pixel_offset(neighbor_x, neighbor_y, width)] >= 128U) != visible) return true;
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::array<double, 3U>> nearby_opaque_color(
    const std::vector<std::uint8_t>& rgb, const std::vector<std::uint8_t>& alpha,
    std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y,
    std::size_t row_stride) {
    std::array<double, 3U> sum{};
    std::size_t count{};
    const auto begin_x = x > 2U ? x - 2U : 0U;
    const auto end_x = std::min(width - 1U, x + 2U);
    const auto begin_y = y > 2U ? y - 2U : 0U;
    const auto end_y = std::min(height - 1U, y + 2U);
    for (std::uint32_t neighbor_y = begin_y; neighbor_y <= end_y; ++neighbor_y) {
        for (std::uint32_t neighbor_x = begin_x; neighbor_x <= end_x; ++neighbor_x) {
            if (neighbor_x == x && neighbor_y == y) continue;
            if (alpha[pixel_offset(neighbor_x, neighbor_y, width)] < 240U) continue;
            const auto color = read_rgb(rgb, rgb_offset(neighbor_x, neighbor_y, row_stride));
            for (std::size_t channel = 0U; channel < 3U; ++channel) sum[channel] += color[channel];
            ++count;
        }
    }
    if (count == 0U) return std::nullopt;
    for (auto& channel : sum) channel /= static_cast<double>(count);
    return sum;
}

[[nodiscard]] std::array<double, 3U> remove_matte(const std::array<double, 3U>& input,
                                                  std::uint8_t alpha,
                                                  const AlphaEdgeMatteColor& matte) noexcept {
    const double opacity = static_cast<double>(alpha) / 255.0;
    if (opacity <= 0.0) return input;
    const std::array<double, 3U> matte_color{static_cast<double>(matte.red),
                                           static_cast<double>(matte.green),
                                           static_cast<double>(matte.blue)};
    std::array<double, 3U> output{};
    for (std::size_t channel = 0U; channel < 3U; ++channel) {
        output[channel] = std::clamp((input[channel] - matte_color[channel] * (1.0 - opacity)) / opacity,
                                     0.0, 255.0);
    }
    return output;
}

[[nodiscard]] std::size_t count_alpha_blocks(const std::vector<std::uint8_t>& alpha,
                                              std::uint32_t width, std::uint32_t height,
                                              std::size_t& diagonal_count) noexcept {
    diagonal_count = 0U;
    std::size_t boundary_count{};
    if (width < 2U || height < 2U) return 0U;
    for (std::uint32_t y = 0U; y + 1U < height; ++y) {
        for (std::uint32_t x = 0U; x + 1U < width; ++x) {
            const bool a = alpha[pixel_offset(x, y, width)] >= 128U;
            const bool b = alpha[pixel_offset(x + 1U, y, width)] >= 128U;
            const bool c = alpha[pixel_offset(x, y + 1U, width)] >= 128U;
            const bool d = alpha[pixel_offset(x + 1U, y + 1U, width)] >= 128U;
            const unsigned occupied = static_cast<unsigned>(a) + static_cast<unsigned>(b) +
                                      static_cast<unsigned>(c) + static_cast<unsigned>(d);
            if (occupied == 0U || occupied == 4U) continue;
            ++boundary_count;
            if ((a && d && !b && !c) || (!a && !d && b && c)) ++diagonal_count;
        }
    }
    return boundary_count;
}

void create_preview(AlphaEdgePreview& preview, AlphaEdgeBackground background,
                    const std::vector<std::uint8_t>& rgb, const std::vector<std::uint8_t>& alpha,
                    std::uint32_t width, std::uint32_t height, std::size_t row_stride,
                    std::stop_token cancellation) {
    preview.background = background;
    const double scale = std::min(1.0, static_cast<double>(kAlphaEdgeRepairPreviewMaximumDimension) /
                                         static_cast<double>(std::max(width, height)));
    preview.width = std::max(1U, static_cast<std::uint32_t>(std::lround(width * scale)));
    preview.height = std::max(1U, static_cast<std::uint32_t>(std::lround(height * scale)));
    const auto preview_pixels = static_cast<std::size_t>(preview.width) * preview.height;
    if (preview_pixels > kPreviewMaximumBytes / 3U) return;
    preview.rgb24.resize(preview_pixels * 3U);
    for (std::uint32_t y = 0U; y < preview.height; ++y) {
        if (cancellation.stop_requested()) return;
        const auto source_y = std::min(height - 1U, static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(y) * height / preview.height));
        for (std::uint32_t x = 0U; x < preview.width; ++x) {
            const auto source_x = std::min(width - 1U, static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(x) * width / preview.width));
            const auto source_index = pixel_offset(source_x, source_y, width);
            const auto source_rgb = rgb_offset(source_x, source_y, row_stride);
            const double opacity = static_cast<double>(alpha[source_index]) / 255.0;
            std::array<double, 3U> matte{};
            if (background == AlphaEdgeBackground::light) {
                matte = {246.0, 246.0, 246.0};
            } else if (background == AlphaEdgeBackground::dark) {
                matte = {24.0, 24.0, 24.0};
            } else {
                const bool light_cell = ((x / kPreviewCellSize) + (y / kPreviewCellSize)) % 2U == 0U;
                const double shade = light_cell ? 205.0 : 112.0;
                matte = {shade, shade, shade};
            }
            const auto output_offset = (static_cast<std::size_t>(y) * preview.width + x) * 3U;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                preview.rgb24[output_offset + channel] = clamp_byte(
                    static_cast<double>(rgb[source_rgb + channel]) * opacity + matte[channel] * (1.0 - opacity));
            }
        }
    }
}

} // namespace

OperationResult<AlphaEdgeRepairResult>
inspect_and_repair_alpha_edges(const AlphaEdgeRasterView& source, const AlphaEdgeRepairOptions& options,
                               std::stop_token cancellation) {
    if (source.width == 0U || source.height == 0U || source.width > kAlphaEdgeRepairMaximumDimension ||
        source.height > kAlphaEdgeRepairMaximumDimension || options.maximum_dimension == 0U ||
        options.maximum_dimension > kAlphaEdgeRepairMaximumDimension || source.width > options.maximum_dimension ||
        source.height > options.maximum_dimension || options.maximum_pixels == 0U ||
        options.maximum_pixels > kAlphaEdgeRepairMaximumPixels || options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kAlphaEdgeRepairMaximumOutputBytes ||
        !std::isfinite(options.matte_removal_strength) || options.matte_removal_strength < 0.0 ||
        options.matte_removal_strength > 1.0 || !std::isfinite(options.alpha_smoothing_strength) ||
        options.alpha_smoothing_strength < 0.0 || options.alpha_smoothing_strength > 0.5 ||
        options.transparent_color_bleed_radius > kAlphaEdgeRepairMaximumColorBleedRadius) {
        return invalid("Alpha-edge dimensions and repair options must be within the supported limits.");
    }
    const auto pixels = static_cast<std::size_t>(source.width) * source.height;
    std::size_t row_bytes{};
    std::size_t preceding_rgb_bytes{};
    std::size_t required_rgb_bytes{};
    std::size_t output_rgb_bytes{};
    if (pixels > options.maximum_pixels || !multiply(source.width, 3U, row_bytes) ||
        source.rgb24_row_stride < row_bytes ||
        !multiply(source.rgb24_row_stride, source.height - 1U, preceding_rgb_bytes) ||
        preceding_rgb_bytes > std::numeric_limits<std::size_t>::max() - row_bytes ||
        source.alpha8.size() != pixels || !multiply(pixels, 3U, output_rgb_bytes) ||
        output_rgb_bytes > options.maximum_output_bytes ||
        pixels > options.maximum_output_bytes - output_rgb_bytes) {
        return invalid("Alpha-edge image planes, strides, or decoded sizes are invalid or exceed the configured bounds.");
    }
    required_rgb_bytes = preceding_rgb_bytes + row_bytes;
    if (source.rgb24.size() < required_rgb_bytes) {
        return invalid("Alpha-edge image planes, strides, or decoded sizes are invalid or exceed the configured bounds.");
    }
    if (cancellation.stop_requested()) return cancelled();

    AlphaEdgeRepairResult result;
    auto& report = result.report;
    report.width = source.width;
    report.height = source.height;
    report.pixel_count = pixels;
    report.source_pixels_decoded = true;
    report.input_alpha_storage = options.input_alpha_storage;
    report.known_matte = options.known_matte;
    report.metadata_profiles_preserved = false;
    report.limitations.emplace_back("The raster API receives decoded pixels only; embedded ICC and other metadata are not available or preserved.");
    report.limitations.emplace_back("Halo and jagged-edge findings are local heuristics and require visual review against the supplied previews.");
    report.limitations.emplace_back("Matte removal is an estimate in the decoded RGB sample space and may shift colors when the assumed matte is wrong.");
    report.limitations.emplace_back("Premultiplied-alpha evidence can resemble black-matte contamination; decoded pixels alone cannot always distinguish them.");

    result.rgb24.resize(output_rgb_bytes);
    result.alpha8.assign(source.alpha8.begin(), source.alpha8.end());
    for (std::uint32_t y = 0U; y < source.height; ++y) {
        if (cancellation.stop_requested()) return cancelled();
        const auto source_row = static_cast<std::size_t>(y) * source.rgb24_row_stride;
        const auto output_row = static_cast<std::size_t>(y) * source.width * 3U;
        std::copy_n(source.rgb24.begin() + static_cast<std::ptrdiff_t>(source_row), row_bytes,
                    result.rgb24.begin() + static_cast<std::ptrdiff_t>(output_row));
    }

    std::vector<std::uint8_t> source_rgb = result.rgb24;
    std::size_t edge_with_reference{};
    std::size_t premultiplied_candidate_pixels{};
    std::size_t boundary_blocks{};
    std::size_t diagonal_blocks{};
    for (std::uint32_t y = 0U; y < source.height; ++y) {
        if (cancellation.stop_requested()) return cancelled();
        for (std::uint32_t x = 0U; x < source.width; ++x) {
            const auto index = pixel_offset(x, y, source.width);
            const auto alpha = source.alpha8[index];
            if (alpha > 0U && alpha < 255U) ++report.partial_alpha_pixels;
            if (!alpha_boundary(result.alpha8, source.width, source.height, x, y)) continue;
            ++report.edge_pixels;
            if (alpha == 0U || alpha >= 255U) continue;
            const auto current = read_rgb(source_rgb, pixel_offset(x, y, source.width) * 3U);
            const auto inner = nearby_opaque_color(source_rgb, source.alpha8, source.width, source.height,
                                                  x, y, static_cast<std::size_t>(source.width) * 3U);
            if (!inner.has_value()) continue;
            ++edge_with_reference;
            const auto edge_offset = index * 3U;
            bool premultiplied_candidate = true;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                premultiplied_candidate = premultiplied_candidate &&
                    static_cast<unsigned>(source_rgb[edge_offset + channel]) <= alpha;
            }
            if (premultiplied_candidate) ++premultiplied_candidate_pixels;
            const auto black_recovered = remove_matte(current, alpha, AlphaEdgeMatteColor{0U, 0U, 0U});
            const auto white_recovered = remove_matte(current, alpha, AlphaEdgeMatteColor{255U, 255U, 255U});
            const double current_error = color_distance(current, *inner);
            const double black_error = color_distance(black_recovered, *inner);
            const double white_error = color_distance(white_recovered, *inner);
            if (current_error > 18.0 && black_error + 10.0 < current_error) ++report.suspected_black_matte_pixels;
            if (current_error > 18.0 && white_error + 10.0 < current_error) ++report.suspected_white_matte_pixels;
            if (current_error > 34.0 && std::min(black_error, white_error) + 16.0 < current_error) {
                ++report.suspected_color_fringe_pixels;
            }
        }
    }
    report.boundary_alpha_blocks = count_alpha_blocks(source.alpha8, source.width, source.height, diagonal_blocks);
    report.diagonal_alpha_blocks = diagonal_blocks;
    if (report.boundary_alpha_blocks > 0U) {
        report.jagged_edge_indicator = static_cast<double>(diagonal_blocks) /
                                       static_cast<double>(report.boundary_alpha_blocks);
    }
    if (edge_with_reference > 0U) {
        report.suspected_premultiplied_pixels = premultiplied_candidate_pixels;
    }
    if (report.suspected_white_matte_pixels > 0U) {
        report.findings.push_back({"possible_white_matte", "Some partially transparent edge colors are closer to nearby opaque colors after white-matte removal.",
                                   report.suspected_white_matte_pixels,
                                   static_cast<double>(report.suspected_white_matte_pixels) /
                                       static_cast<double>(edge_with_reference)});
    }
    if (report.suspected_black_matte_pixels > 0U) {
        report.findings.push_back({"possible_black_matte", "Some partially transparent edge colors are closer to nearby opaque colors after black-matte removal.",
                                   report.suspected_black_matte_pixels,
                                   static_cast<double>(report.suspected_black_matte_pixels) /
                                       static_cast<double>(edge_with_reference)});
    }
    if (report.suspected_premultiplied_pixels > 0U) {
        const double confidence = static_cast<double>(report.suspected_premultiplied_pixels) /
                                  static_cast<double>(std::max<std::size_t>(1U, edge_with_reference));
        if (confidence >= 0.5) {
            report.findings.push_back({"possible_premultiplied_alpha", "Many partial-alpha edge pixels have RGB channels no greater than alpha; this is only a heuristic and does not prove premultiplied storage.",
                                       report.suspected_premultiplied_pixels, confidence});
        }
    }
    if (report.suspected_color_fringe_pixels > 0U) {
        report.findings.push_back({"possible_color_fringe", "Some partial-alpha edge colors differ from nearby opaque colors after either black- or white-matte removal.",
                                   report.suspected_color_fringe_pixels,
                                   static_cast<double>(report.suspected_color_fringe_pixels) /
                                       static_cast<double>(edge_with_reference)});
    }
    if (report.jagged_edge_indicator >= 0.15) {
        report.findings.push_back({"irregular_alpha_boundary", "Diagonal occupancy in small alpha-boundary blocks is elevated; inspect the edge at native size.",
                                   report.diagonal_alpha_blocks, report.jagged_edge_indicator});
    }

    if (options.input_alpha_storage == AlphaEdgeStorage::premultiplied) {
        for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
            if ((pixel & 4095U) == 0U && cancellation.stop_requested()) return cancelled();
            const auto alpha = result.alpha8[pixel];
            const auto offset = pixel * 3U;
            if (alpha == 0U) continue;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                result.rgb24[offset + channel] = clamp_byte(
                    static_cast<double>(result.rgb24[offset + channel]) * 255.0 / alpha);
            }
        }
    }
    if (options.known_matte.has_value() && options.matte_removal_strength > 0.0) {
        const auto matte = *options.known_matte;
        for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
            if ((pixel & 4095U) == 0U && cancellation.stop_requested()) return cancelled();
            const auto alpha = result.alpha8[pixel];
            if (alpha == 0U || alpha >= 255U) continue;
            const auto offset = pixel * 3U;
            const auto original = read_rgb(result.rgb24, offset);
            const auto unmatte = remove_matte(original, alpha, matte);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                result.rgb24[offset + channel] = clamp_byte(
                    original[channel] * (1.0 - options.matte_removal_strength) +
                    unmatte[channel] * options.matte_removal_strength);
            }
        }
    }
    if (options.alpha_smoothing_strength > 0.0) {
        auto smoothed_alpha = result.alpha8;
        for (std::uint32_t y = 0U; y < source.height; ++y) {
            if (cancellation.stop_requested()) return cancelled();
            for (std::uint32_t x = 0U; x < source.width; ++x) {
                const auto index = pixel_offset(x, y, source.width);
                if (result.alpha8[index] == 0U || result.alpha8[index] == 255U ||
                    !alpha_boundary(result.alpha8, source.width, source.height, x, y)) continue;
                unsigned sum{};
                unsigned count{};
                const auto begin_x = x == 0U ? 0U : x - 1U;
                const auto end_x = std::min(source.width - 1U, x + 1U);
                const auto begin_y = y == 0U ? 0U : y - 1U;
                const auto end_y = std::min(source.height - 1U, y + 1U);
                for (std::uint32_t neighbor_y = begin_y; neighbor_y <= end_y; ++neighbor_y) {
                    for (std::uint32_t neighbor_x = begin_x; neighbor_x <= end_x; ++neighbor_x) {
                        sum += result.alpha8[pixel_offset(neighbor_x, neighbor_y, source.width)];
                        ++count;
                    }
                }
                const double average = static_cast<double>(sum) / count;
                smoothed_alpha[index] = clamp_byte(result.alpha8[index] * (1.0 - options.alpha_smoothing_strength) +
                                                   average * options.alpha_smoothing_strength);
            }
        }
        result.alpha8 = std::move(smoothed_alpha);
    }
    if (options.transparent_color_bleed_radius > 0U) {
        const auto original_rgb = result.rgb24;
        for (std::uint32_t y = 0U; y < source.height; ++y) {
            if (cancellation.stop_requested()) return cancelled();
            for (std::uint32_t x = 0U; x < source.width; ++x) {
                if (result.alpha8[pixel_offset(x, y, source.width)] != 0U) continue;
                bool found{};
                std::size_t best_distance = std::numeric_limits<std::size_t>::max();
                std::size_t best_offset{};
                const auto radius = options.transparent_color_bleed_radius;
                const auto maximum_distance = static_cast<std::size_t>(radius) * radius;
                const auto begin_x = x > radius ? x - radius : 0U;
                const auto end_x = std::min(source.width - 1U, x + radius);
                const auto begin_y = y > radius ? y - radius : 0U;
                const auto end_y = std::min(source.height - 1U, y + radius);
                for (std::uint32_t neighbor_y = begin_y; neighbor_y <= end_y; ++neighbor_y) {
                    for (std::uint32_t neighbor_x = begin_x; neighbor_x <= end_x; ++neighbor_x) {
                        const auto neighbor_index = pixel_offset(neighbor_x, neighbor_y, source.width);
                        if (result.alpha8[neighbor_index] == 0U) continue;
                        const auto dx = static_cast<std::int64_t>(neighbor_x) - x;
                        const auto dy = static_cast<std::int64_t>(neighbor_y) - y;
                        const auto distance = static_cast<std::size_t>(dx * dx + dy * dy);
                        if (distance > maximum_distance) continue;
                        if (distance < best_distance) {
                            best_distance = distance;
                            best_offset = neighbor_index * 3U;
                            found = true;
                        }
                    }
                }
                if (found) {
                    const auto target = pixel_offset(x, y, source.width) * 3U;
                    std::copy_n(original_rgb.begin() + static_cast<std::ptrdiff_t>(best_offset), 3U,
                                result.rgb24.begin() + static_cast<std::ptrdiff_t>(target));
                }
            }
        }
    }

    report.repair_applied = result.rgb24 != source_rgb ||
        !std::equal(result.alpha8.begin(), result.alpha8.end(), source.alpha8.begin());
    const std::array<AlphaEdgeBackground, 3U> backgrounds{
        AlphaEdgeBackground::light, AlphaEdgeBackground::dark, AlphaEdgeBackground::checkerboard};
    for (std::size_t index = 0U; index < backgrounds.size(); ++index) {
        create_preview(result.previews[index], backgrounds[index], result.rgb24, result.alpha8,
                       source.width, source.height, static_cast<std::size_t>(source.width) * 3U,
                       cancellation);
        if (cancellation.stop_requested()) return cancelled();
    }
    return result;
}

std::string_view to_string(AlphaEdgeStorage storage) noexcept {
    switch (storage) {
    case AlphaEdgeStorage::straight: return "straight";
    case AlphaEdgeStorage::premultiplied: return "premultiplied";
    }
    return "straight";
}

std::string_view to_string(AlphaEdgeBackground background) noexcept {
    switch (background) {
    case AlphaEdgeBackground::light: return "light";
    case AlphaEdgeBackground::dark: return "dark";
    case AlphaEdgeBackground::checkerboard: return "checkerboard";
    }
    return "light";
}

} // namespace nudglet::diagnostics
