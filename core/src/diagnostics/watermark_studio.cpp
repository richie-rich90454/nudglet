// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/watermark_studio.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kPixelStrideRgba = 4U;
constexpr std::uint32_t kMaximumPreviewDimension = 512U;
constexpr std::size_t kMaximumTextLines = 16U;
constexpr std::size_t kMaximumTextColumns = 96U;
constexpr std::size_t kMaximumTextGlyphs = 512U;
constexpr double kPi = 3.141592653589793238462643383279502884;

struct RgbaImage {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> pixels;
};

struct Glyph {
    std::array<std::uint8_t, 7U> rows{};
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message) {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError cancelled() {
    return error(OperationErrorCode::cancelled, "Watermark rendering was cancelled.");
}

[[nodiscard]] bool valid_placement(WatermarkPlacement placement) noexcept {
    switch (placement) {
    case WatermarkPlacement::top_left:
    case WatermarkPlacement::top_center:
    case WatermarkPlacement::top_right:
    case WatermarkPlacement::middle_left:
    case WatermarkPlacement::center:
    case WatermarkPlacement::middle_right:
    case WatermarkPlacement::bottom_left:
    case WatermarkPlacement::bottom_center:
    case WatermarkPlacement::bottom_right:
    case WatermarkPlacement::custom:
    case WatermarkPlacement::tiled:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_format(WatermarkExportFormat format) noexcept {
    return format == WatermarkExportFormat::png || format == WatermarkExportFormat::pdf;
}

[[nodiscard]] bool valid_options(const WatermarkRenderOptions& options) noexcept {
    return options.maximum_dimension > 0U &&
           options.maximum_dimension <= kWatermarkStudioMaximumDimension &&
           options.maximum_pixels > 0U && options.maximum_pixels <= kWatermarkStudioMaximumPixels &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kWatermarkStudioMaximumOutputBytes &&
           options.preview_maximum_dimension > 0U &&
           options.preview_maximum_dimension <= kMaximumPreviewDimension &&
           options.maximum_tile_count > 0U && options.maximum_tile_count <= 100'000U;
}

[[nodiscard]] bool valid_raster(const WatermarkRasterView& raster,
                                const WatermarkRenderOptions& options) noexcept {
    if (raster.width == 0U || raster.height == 0U ||
        raster.width > options.maximum_dimension || raster.height > options.maximum_dimension ||
        raster.width > std::numeric_limits<std::size_t>::max() / raster.height) {
        return false;
    }
    const auto pixels = static_cast<std::size_t>(raster.width) * raster.height;
    if (pixels == 0U || pixels > options.maximum_pixels ||
        raster.width > std::numeric_limits<std::size_t>::max() / 3U) {
        return false;
    }
    const auto row_bytes = static_cast<std::size_t>(raster.width) * 3U;
    if (raster.rgb24_row_stride < row_bytes ||
        raster.height - 1U > (std::numeric_limits<std::size_t>::max() - row_bytes) /
                                 raster.rgb24_row_stride) {
        return false;
    }
    const auto required_rgb_bytes = static_cast<std::size_t>(raster.height - 1U) *
                                    raster.rgb24_row_stride + row_bytes;
    if (required_rgb_bytes > kWatermarkStudioMaximumInputBytes ||
        raster.rgb24.size() < required_rgb_bytes) {
        return false;
    }
    if (!raster.alpha8.empty() &&
        (raster.alpha8.size() != pixels || raster.alpha8.size() > kWatermarkStudioMaximumInputBytes)) {
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<Glyph> glyph_for(std::uint8_t input) noexcept {
    switch (input) {
    case ' ': return Glyph{{0U, 0U, 0U, 0U, 0U, 0U, 0U}};
    case '!': return Glyph{{4U, 4U, 4U, 4U, 4U, 0U, 4U}};
    case '"': return Glyph{{10U, 10U, 10U, 0U, 0U, 0U, 0U}};
    case '#': return Glyph{{10U, 10U, 31U, 10U, 31U, 10U, 10U}};
    case '$': return Glyph{{4U, 15U, 20U, 14U, 5U, 30U, 4U}};
    case '%': return Glyph{{24U, 25U, 2U, 4U, 8U, 19U, 3U}};
    case '&': return Glyph{{12U, 18U, 20U, 8U, 21U, 18U, 13U}};
    case '\'': return Glyph{{4U, 4U, 8U, 0U, 0U, 0U, 0U}};
    case '(': return Glyph{{2U, 4U, 8U, 8U, 8U, 4U, 2U}};
    case ')': return Glyph{{8U, 4U, 2U, 2U, 2U, 4U, 8U}};
    case '*': return Glyph{{0U, 0U, 21U, 14U, 21U, 0U, 0U}};
    case '+': return Glyph{{0U, 4U, 4U, 31U, 4U, 4U, 0U}};
    case ',': return Glyph{{0U, 0U, 0U, 0U, 4U, 4U, 8U}};
    case '-': return Glyph{{0U, 0U, 0U, 31U, 0U, 0U, 0U}};
    case '.': return Glyph{{0U, 0U, 0U, 0U, 0U, 4U, 4U}};
    case '/': return Glyph{{1U, 2U, 2U, 4U, 8U, 8U, 16U}};
    case '0': return Glyph{{14U, 17U, 19U, 21U, 25U, 17U, 14U}};
    case '1': return Glyph{{4U, 12U, 4U, 4U, 4U, 4U, 14U}};
    case '2': return Glyph{{14U, 17U, 1U, 2U, 4U, 8U, 31U}};
    case '3': return Glyph{{30U, 1U, 1U, 14U, 1U, 1U, 30U}};
    case '4': return Glyph{{2U, 6U, 10U, 18U, 31U, 2U, 2U}};
    case '5': return Glyph{{31U, 16U, 16U, 30U, 1U, 1U, 30U}};
    case '6': return Glyph{{6U, 8U, 16U, 30U, 17U, 17U, 14U}};
    case '7': return Glyph{{31U, 1U, 2U, 4U, 8U, 8U, 8U}};
    case '8': return Glyph{{14U, 17U, 17U, 14U, 17U, 17U, 14U}};
    case '9': return Glyph{{14U, 17U, 17U, 15U, 1U, 2U, 12U}};
    case ':': return Glyph{{0U, 4U, 4U, 0U, 4U, 4U, 0U}};
    case ';': return Glyph{{0U, 4U, 4U, 0U, 4U, 4U, 8U}};
    case '<': return Glyph{{2U, 4U, 8U, 16U, 8U, 4U, 2U}};
    case '=': return Glyph{{0U, 0U, 31U, 0U, 31U, 0U, 0U}};
    case '>': return Glyph{{8U, 4U, 2U, 1U, 2U, 4U, 8U}};
    case '?': return Glyph{{14U, 17U, 1U, 2U, 4U, 0U, 4U}};
    case '@': return Glyph{{14U, 17U, 23U, 21U, 23U, 16U, 14U}};
    case 'A': return Glyph{{14U, 17U, 17U, 31U, 17U, 17U, 17U}};
    case 'B': return Glyph{{30U, 17U, 17U, 30U, 17U, 17U, 30U}};
    case 'C': return Glyph{{14U, 17U, 16U, 16U, 16U, 17U, 14U}};
    case 'D': return Glyph{{30U, 17U, 17U, 17U, 17U, 17U, 30U}};
    case 'E': return Glyph{{31U, 16U, 16U, 30U, 16U, 16U, 31U}};
    case 'F': return Glyph{{31U, 16U, 16U, 30U, 16U, 16U, 16U}};
    case 'G': return Glyph{{14U, 17U, 16U, 23U, 17U, 17U, 15U}};
    case 'H': return Glyph{{17U, 17U, 17U, 31U, 17U, 17U, 17U}};
    case 'I': return Glyph{{14U, 4U, 4U, 4U, 4U, 4U, 14U}};
    case 'J': return Glyph{{7U, 2U, 2U, 2U, 2U, 18U, 12U}};
    case 'K': return Glyph{{17U, 18U, 20U, 24U, 20U, 18U, 17U}};
    case 'L': return Glyph{{16U, 16U, 16U, 16U, 16U, 16U, 31U}};
    case 'M': return Glyph{{17U, 27U, 21U, 21U, 17U, 17U, 17U}};
    case 'N': return Glyph{{17U, 25U, 25U, 21U, 19U, 19U, 17U}};
    case 'O': return Glyph{{14U, 17U, 17U, 17U, 17U, 17U, 14U}};
    case 'P': return Glyph{{30U, 17U, 17U, 30U, 16U, 16U, 16U}};
    case 'Q': return Glyph{{14U, 17U, 17U, 17U, 21U, 18U, 13U}};
    case 'R': return Glyph{{30U, 17U, 17U, 30U, 20U, 18U, 17U}};
    case 'S': return Glyph{{15U, 16U, 16U, 14U, 1U, 1U, 30U}};
    case 'T': return Glyph{{31U, 4U, 4U, 4U, 4U, 4U, 4U}};
    case 'U': return Glyph{{17U, 17U, 17U, 17U, 17U, 17U, 14U}};
    case 'V': return Glyph{{17U, 17U, 17U, 17U, 17U, 10U, 4U}};
    case 'W': return Glyph{{17U, 17U, 17U, 21U, 21U, 21U, 10U}};
    case 'X': return Glyph{{17U, 17U, 10U, 4U, 10U, 17U, 17U}};
    case 'Y': return Glyph{{17U, 17U, 10U, 4U, 4U, 4U, 4U}};
    case 'Z': return Glyph{{31U, 1U, 2U, 4U, 8U, 16U, 31U}};
    case 'a': return Glyph{{0U, 0U, 14U, 1U, 15U, 17U, 15U}};
    case 'b': return Glyph{{16U, 16U, 30U, 17U, 17U, 17U, 30U}};
    case 'c': return Glyph{{0U, 0U, 14U, 16U, 16U, 17U, 14U}};
    case 'd': return Glyph{{1U, 1U, 15U, 17U, 17U, 17U, 15U}};
    case 'e': return Glyph{{0U, 0U, 14U, 17U, 31U, 16U, 14U}};
    case 'f': return Glyph{{6U, 8U, 8U, 30U, 8U, 8U, 8U}};
    case 'g': return Glyph{{0U, 15U, 17U, 17U, 15U, 1U, 14U}};
    case 'h': return Glyph{{16U, 16U, 30U, 17U, 17U, 17U, 17U}};
    case 'i': return Glyph{{4U, 0U, 12U, 4U, 4U, 4U, 14U}};
    case 'j': return Glyph{{2U, 0U, 6U, 2U, 2U, 18U, 12U}};
    case 'k': return Glyph{{16U, 16U, 18U, 20U, 24U, 20U, 18U}};
    case 'l': return Glyph{{12U, 4U, 4U, 4U, 4U, 4U, 14U}};
    case 'm': return Glyph{{0U, 0U, 26U, 21U, 21U, 21U, 21U}};
    case 'n': return Glyph{{0U, 0U, 30U, 17U, 17U, 17U, 17U}};
    case 'o': return Glyph{{0U, 0U, 14U, 17U, 17U, 17U, 14U}};
    case 'p': return Glyph{{0U, 30U, 17U, 17U, 30U, 16U, 16U}};
    case 'q': return Glyph{{0U, 15U, 17U, 17U, 15U, 1U, 1U}};
    case 'r': return Glyph{{0U, 0U, 22U, 25U, 16U, 16U, 16U}};
    case 's': return Glyph{{0U, 0U, 15U, 16U, 14U, 1U, 30U}};
    case 't': return Glyph{{8U, 8U, 30U, 8U, 8U, 9U, 6U}};
    case 'u': return Glyph{{0U, 0U, 17U, 17U, 17U, 19U, 13U}};
    case 'v': return Glyph{{0U, 0U, 17U, 17U, 17U, 10U, 4U}};
    case 'w': return Glyph{{0U, 0U, 17U, 17U, 21U, 21U, 10U}};
    case 'x': return Glyph{{0U, 0U, 17U, 10U, 4U, 10U, 17U}};
    case 'y': return Glyph{{0U, 17U, 17U, 17U, 15U, 1U, 14U}};
    case 'z': return Glyph{{0U, 0U, 31U, 2U, 4U, 8U, 31U}};
    case '[': return Glyph{{14U, 8U, 8U, 8U, 8U, 8U, 14U}};
    case '\\': return Glyph{{16U, 8U, 8U, 4U, 2U, 2U, 1U}};
    case ']': return Glyph{{14U, 2U, 2U, 2U, 2U, 2U, 14U}};
    case '^': return Glyph{{4U, 10U, 17U, 0U, 0U, 0U, 0U}};
    case '_': return Glyph{{0U, 0U, 0U, 0U, 0U, 0U, 31U}};
    case '`': return Glyph{{8U, 4U, 2U, 0U, 0U, 0U, 0U}};
    case '{': return Glyph{{3U, 4U, 4U, 24U, 4U, 4U, 3U}};
    case '|': return Glyph{{4U, 4U, 4U, 4U, 4U, 4U, 4U}};
    case '}': return Glyph{{24U, 4U, 4U, 3U, 4U, 4U, 24U}};
    case '~': return Glyph{{0U, 0U, 9U, 22U, 0U, 0U, 0U}};
    default: return std::nullopt;
    }
}

[[nodiscard]] bool valid_text_layer(const WatermarkTextLayer& layer) noexcept {
    if (layer.text.empty() || layer.text.size() > kWatermarkStudioMaximumTextBytes) return false;
    std::size_t lines = 1U;
    std::size_t current_columns = 0U;
    std::size_t glyphs = 0U;
    for (const unsigned char byte : layer.text) {
        if (byte == '\n') {
            if (current_columns == 0U || current_columns > kMaximumTextColumns || ++lines > kMaximumTextLines) {
                return false;
            }
            current_columns = 0U;
            continue;
        }
        if (byte < 0x20U || byte > 0x7eU || !glyph_for(byte)) return false;
        if (++current_columns > kMaximumTextColumns || ++glyphs > kMaximumTextGlyphs) return false;
    }
    return current_columns != 0U;
}

[[nodiscard]] OperationResult<bool> validate_spec(const WatermarkSpec& spec,
                                                  const WatermarkRenderOptions& options) {
    if (!valid_options(options) || !valid_placement(spec.placement) ||
        !std::isfinite(spec.size_fraction) || spec.size_fraction < 0.001 || spec.size_fraction > 1.0 ||
        !std::isfinite(spec.opacity) || spec.opacity < 0.0 || spec.opacity > 1.0 ||
        !std::isfinite(spec.rotation_degrees) || spec.rotation_degrees < -180.0 ||
        spec.rotation_degrees > 180.0 || !std::isfinite(spec.edge_inset_fraction) ||
        spec.edge_inset_fraction < 0.0 || spec.edge_inset_fraction > 0.25 ||
        !std::isfinite(spec.custom_x_fraction) || spec.custom_x_fraction < 0.0 ||
        spec.custom_x_fraction > 1.0 || !std::isfinite(spec.custom_y_fraction) ||
        spec.custom_y_fraction < 0.0 || spec.custom_y_fraction > 1.0 ||
        !std::isfinite(spec.tile_gap_fraction) || spec.tile_gap_fraction < 0.0 ||
        spec.tile_gap_fraction > 2.0) {
        return invalid("Watermark settings or rendering limits are outside supported bounds.");
    }
    if (std::holds_alternative<WatermarkTextLayer>(spec.layer)) {
        const auto& text = std::get<WatermarkTextLayer>(spec.layer);
        if (text.text.empty() || text.text.size() > kWatermarkStudioMaximumTextBytes) {
            return invalid("Text watermark content is empty or exceeds its byte limit.");
        }
        for (const unsigned char byte : text.text) {
            if (byte == '\n') continue;
            if (byte < 0x20U || byte > 0x7eU) {
                return error(OperationErrorCode::unsupported,
                             "The built-in watermark font supports printable ASCII and line breaks only.");
            }
            if (!glyph_for(byte)) {
                return error(OperationErrorCode::unsupported,
                             "The built-in watermark font does not contain one or more requested characters.");
            }
        }
        if (!valid_text_layer(text)) {
            return invalid("Text watermark has an empty line or exceeds the bounded glyph layout.");
        }
    } else {
        const auto& image = std::get<WatermarkImageLayer>(spec.layer).image;
        if (!valid_raster(image, options)) {
            return invalid("Watermark image dimensions, strides, alpha plane, or byte size are invalid.");
        }
    }
    return true;
}

[[nodiscard]] std::uint8_t alpha_at(const WatermarkRasterView& raster, std::size_t pixel_index) noexcept {
    return raster.alpha8.empty() ? 255U : raster.alpha8[pixel_index];
}

[[nodiscard]] std::array<double, 4U> sample_premultiplied(const RgbaImage& image, double x,
                                                          double y) noexcept {
    if (x < 0.0 || y < 0.0 || x > static_cast<double>(image.width - 1U) ||
        y > static_cast<double>(image.height - 1U)) {
        return {0.0, 0.0, 0.0, 0.0};
    }
    const auto x0 = static_cast<std::uint32_t>(std::floor(x));
    const auto y0 = static_cast<std::uint32_t>(std::floor(y));
    const auto x1 = std::min(image.width - 1U, x0 + 1U);
    const auto y1 = std::min(image.height - 1U, y0 + 1U);
    const double fx = x - x0;
    const double fy = y - y0;
    const auto sample = [&image](std::uint32_t sx, std::uint32_t sy) {
        const auto offset = (static_cast<std::size_t>(sy) * image.width + sx) * kPixelStrideRgba;
        const double alpha = static_cast<double>(image.pixels[offset + 3U]) / 255.0;
        return std::array<double, 4U>{image.pixels[offset] * alpha, image.pixels[offset + 1U] * alpha,
                                      image.pixels[offset + 2U] * alpha, image.pixels[offset + 3U]};
    };
    const auto top_left = sample(x0, y0);
    const auto top_right = sample(x1, y0);
    const auto bottom_left = sample(x0, y1);
    const auto bottom_right = sample(x1, y1);
    std::array<double, 4U> result{};
    for (std::size_t channel = 0U; channel < result.size(); ++channel) {
        const double top = top_left[channel] + (top_right[channel] - top_left[channel]) * fx;
        const double bottom = bottom_left[channel] + (bottom_right[channel] - bottom_left[channel]) * fx;
        result[channel] = top + (bottom - top) * fy;
    }
    return result;
}

[[nodiscard]] std::uint8_t clamp_byte(double value) noexcept {
    return static_cast<std::uint8_t>(std::clamp(std::lround(value), 0L, 255L));
}

[[nodiscard]] RgbaImage resize_rgba(const RgbaImage& source, std::uint32_t width,
                                    std::uint32_t height, std::stop_token cancellation) {
    RgbaImage result{width, height, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4U)};
    for (std::uint32_t y = 0U; y < height; ++y) {
        if ((y & 0x3fU) == 0U && cancellation.stop_requested()) return {};
        for (std::uint32_t x = 0U; x < width; ++x) {
            const double source_x = (static_cast<double>(x) + 0.5) * source.width / width - 0.5;
            const double source_y = (static_cast<double>(y) + 0.5) * source.height / height - 0.5;
            const auto pixel = sample_premultiplied(source, std::clamp(source_x, 0.0,
                                                static_cast<double>(source.width - 1U)),
                                                    std::clamp(source_y, 0.0,
                                                static_cast<double>(source.height - 1U)));
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 4U;
            const double alpha = pixel[3U] / 255.0;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                result.pixels[offset + channel] = alpha > 0.0 ? clamp_byte(pixel[channel] / alpha)
                                                             : 0U;
            }
            result.pixels[offset + 3U] = clamp_byte(pixel[3U]);
        }
    }
    return result;
}

[[nodiscard]] OperationResult<RgbaImage> make_text_overlay(const WatermarkTextLayer& text,
                                                           std::uint32_t base_height,
                                                           const WatermarkRenderOptions& options,
                                                           const WatermarkSpec& spec,
                                                           std::stop_token cancellation) {
    std::vector<std::string_view> lines;
    std::size_t begin = 0U;
    for (std::size_t index = 0U; index <= text.text.size(); ++index) {
        if (index == text.text.size() || text.text[index] == '\n') {
            lines.emplace_back(text.text.data() + begin, index - begin);
            begin = index + 1U;
        }
    }
    std::size_t columns = 0U;
    for (const auto line : lines) columns = std::max(columns, line.size());
    const auto mask_width = static_cast<std::uint32_t>(columns * 6U - 1U);
    const auto mask_height = static_cast<std::uint32_t>(lines.size() * 8U - 1U);
    if (mask_width == 0U || mask_height == 0U) return invalid("Text watermark has no visible glyphs.");
    if (mask_width > options.maximum_dimension || mask_height > options.maximum_dimension ||
        static_cast<std::size_t>(mask_width) > options.maximum_pixels / mask_height) {
        return invalid("Text watermark layout exceeds the image rendering bounds.");
    }
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(mask_width) * mask_height, 0U);
    std::size_t glyphs = 0U;
    for (std::size_t line_number = 0U; line_number < lines.size(); ++line_number) {
        if (cancellation.stop_requested()) return cancelled();
        const auto line = lines[line_number];
        for (std::size_t column = 0U; column < line.size(); ++column) {
            const auto glyph = glyph_for(static_cast<std::uint8_t>(line[column]));
            if (!glyph) return error(OperationErrorCode::unsupported, "The built-in font cannot draw the requested text.");
            ++glyphs;
            for (std::size_t y = 0U; y < 7U; ++y) {
                for (std::size_t x = 0U; x < 5U; ++x) {
                    if ((glyph->rows[y] & (1U << (4U - x))) == 0U) continue;
                    const auto destination_x = column * 6U + x;
                    const auto destination_y = line_number * 8U + y;
                    mask[destination_y * mask_width + destination_x] = 255U;
                }
            }
        }
    }
    if (glyphs == 0U || std::none_of(mask.begin(), mask.end(), [](std::uint8_t value) { return value != 0U; })) {
        return invalid("Text watermark has no visible glyphs.");
    }
    if (cancellation.stop_requested()) return cancelled();

    const double target_glyph_height = std::max(1.0, std::round(base_height * spec.size_fraction));
    const double scale = target_glyph_height / 7.0;
    const auto target_width = static_cast<std::uint64_t>(std::ceil(mask_width * scale));
    const auto target_height = static_cast<std::uint64_t>(std::ceil(mask_height * scale));
    if (target_width == 0U || target_height == 0U || target_width > options.maximum_dimension ||
        target_height > options.maximum_dimension || target_width > options.maximum_pixels / target_height) {
        return invalid("Rendered text watermark exceeds the configured image-size bounds; reduce its text or size.");
    }
    RgbaImage mask_rgba{mask_width, mask_height,
                        std::vector<std::uint8_t>(static_cast<std::size_t>(mask_width) * mask_height * 4U, 0U)};
    for (std::size_t index = 0U; index < mask.size(); ++index) {
        mask_rgba.pixels[index * 4U] = text.color.red;
        mask_rgba.pixels[index * 4U + 1U] = text.color.green;
        mask_rgba.pixels[index * 4U + 2U] = text.color.blue;
        mask_rgba.pixels[index * 4U + 3U] = mask[index];
    }
    auto scaled = resize_rgba(mask_rgba, static_cast<std::uint32_t>(target_width),
                              static_cast<std::uint32_t>(target_height), cancellation);
    if (cancellation.stop_requested()) return cancelled();
    return scaled;
}

[[nodiscard]] OperationResult<RgbaImage> make_image_overlay(const WatermarkRasterView& raster,
                                                            std::uint32_t base_width,
                                                            const WatermarkRenderOptions& options,
                                                            const WatermarkSpec& spec,
                                                            std::stop_token cancellation) {
    const auto target_width_rounded = std::round(static_cast<double>(base_width) * spec.size_fraction);
    if (!std::isfinite(target_width_rounded) || target_width_rounded < 1.0 ||
        target_width_rounded > options.maximum_dimension) {
        return invalid("Image watermark width exceeds the configured rendering bounds.");
    }
    const auto target_width = static_cast<std::uint32_t>(target_width_rounded);
    const double aspect = static_cast<double>(raster.height) / raster.width;
    const double target_height_rounded = std::round(target_width * aspect);
    if (!std::isfinite(target_height_rounded) || target_height_rounded < 1.0 ||
        target_height_rounded > options.maximum_dimension ||
        static_cast<std::size_t>(target_width) > options.maximum_pixels /
                                                    static_cast<std::size_t>(target_height_rounded)) {
        return invalid("Image watermark aspect ratio exceeds the configured rendering bounds.");
    }
    const auto target_height = static_cast<std::uint32_t>(target_height_rounded);
    RgbaImage original{raster.width, raster.height,
                       std::vector<std::uint8_t>(static_cast<std::size_t>(raster.width) * raster.height * 4U)};
    for (std::uint32_t y = 0U; y < raster.height; ++y) {
        if ((y & 0x3fU) == 0U && cancellation.stop_requested()) return cancelled();
        const auto row_offset = static_cast<std::size_t>(y) * raster.rgb24_row_stride;
        for (std::uint32_t x = 0U; x < raster.width; ++x) {
            const auto source_offset = row_offset + static_cast<std::size_t>(x) * 3U;
            const auto pixel_index = static_cast<std::size_t>(y) * raster.width + x;
            const auto destination_offset = pixel_index * 4U;
            original.pixels[destination_offset] = raster.rgb24[source_offset];
            original.pixels[destination_offset + 1U] = raster.rgb24[source_offset + 1U];
            original.pixels[destination_offset + 2U] = raster.rgb24[source_offset + 2U];
            original.pixels[destination_offset + 3U] = alpha_at(raster, pixel_index);
        }
    }
    auto scaled = resize_rgba(original, target_width, target_height, cancellation);
    if (cancellation.stop_requested()) return cancelled();
    return scaled;
}

[[nodiscard]] OperationResult<RgbaImage> make_rotated_overlay(RgbaImage source,
                                                              double degrees,
                                                              const WatermarkRenderOptions& options,
                                                              std::stop_token cancellation) {
    if (std::abs(degrees) < 1.0e-12) return source;
    const double radians = degrees * kPi / 180.0;
    const double cosine = std::cos(radians);
    const double sine = std::sin(radians);
    const auto width = static_cast<std::uint64_t>(std::ceil(std::abs(source.width * cosine) +
                                                            std::abs(source.height * sine)));
    const auto height = static_cast<std::uint64_t>(std::ceil(std::abs(source.width * sine) +
                                                             std::abs(source.height * cosine)));
    if (width == 0U || height == 0U || width > options.maximum_dimension ||
        height > options.maximum_dimension || width > options.maximum_pixels / height) {
        return invalid("Rotated watermark exceeds the configured rendering bounds.");
    }
    RgbaImage rotated{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                      std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 4U, 0U)};
    for (std::uint32_t y = 0U; y < rotated.height; ++y) {
        if ((y & 0x3fU) == 0U && cancellation.stop_requested()) return cancelled();
        for (std::uint32_t x = 0U; x < rotated.width; ++x) {
            const double destination_x = static_cast<double>(x) + 0.5 - rotated.width / 2.0;
            const double destination_y = static_cast<double>(y) + 0.5 - rotated.height / 2.0;
            const double source_x = cosine * destination_x + sine * destination_y + source.width / 2.0 - 0.5;
            const double source_y = -sine * destination_x + cosine * destination_y + source.height / 2.0 - 0.5;
            const auto sampled = sample_premultiplied(source, source_x, source_y);
            const double alpha = sampled[3U] / 255.0;
            const auto destination_offset = (static_cast<std::size_t>(y) * rotated.width + x) * 4U;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                rotated.pixels[destination_offset + channel] = alpha > 0.0
                    ? clamp_byte(sampled[channel] / alpha) : 0U;
            }
            rotated.pixels[destination_offset + 3U] = clamp_byte(sampled[3U]);
        }
    }
    return rotated;
}

[[nodiscard]] std::uint64_t round_nonnegative(double value) noexcept {
    if (!std::isfinite(value) || value <= 0.0) return 0U;
    return static_cast<std::uint64_t>(std::round(value));
}

[[nodiscard]] std::pair<double, double> anchor_position(WatermarkPlacement placement,
                                                        const RgbaImage& mark,
                                                        std::uint32_t base_width,
                                                        std::uint32_t base_height,
                                                        const WatermarkSpec& spec) noexcept {
    const double travel_x = std::max(0.0, static_cast<double>(base_width) - mark.width);
    const double travel_y = std::max(0.0, static_cast<double>(base_height) - mark.height);
    const double inset = std::min(base_width, base_height) * spec.edge_inset_fraction;
    switch (placement) {
    case WatermarkPlacement::top_left: return {inset, inset};
    case WatermarkPlacement::top_center: return {travel_x / 2.0, inset};
    case WatermarkPlacement::top_right: return {std::max(0.0, travel_x - inset), inset};
    case WatermarkPlacement::middle_left: return {inset, travel_y / 2.0};
    case WatermarkPlacement::center: return {travel_x / 2.0, travel_y / 2.0};
    case WatermarkPlacement::middle_right: return {std::max(0.0, travel_x - inset), travel_y / 2.0};
    case WatermarkPlacement::bottom_left: return {inset, std::max(0.0, travel_y - inset)};
    case WatermarkPlacement::bottom_center: return {travel_x / 2.0, std::max(0.0, travel_y - inset)};
    case WatermarkPlacement::bottom_right: return {std::max(0.0, travel_x - inset),
                                                    std::max(0.0, travel_y - inset)};
    case WatermarkPlacement::custom:
        return {travel_x * spec.custom_x_fraction, travel_y * spec.custom_y_fraction};
    case WatermarkPlacement::tiled: break;
    }
    return {0.0, 0.0};
}

void composite_mark(RgbaImage& canvas, const RgbaImage& mark, std::int64_t left, std::int64_t top,
                    double opacity, std::stop_token cancellation) {
    for (std::uint32_t mark_y = 0U; mark_y < mark.height; ++mark_y) {
        if ((mark_y & 0x3fU) == 0U && cancellation.stop_requested()) return;
        const auto canvas_y = top + mark_y;
        if (canvas_y < 0 || canvas_y >= canvas.height) continue;
        for (std::uint32_t mark_x = 0U; mark_x < mark.width; ++mark_x) {
            const auto canvas_x = left + mark_x;
            if (canvas_x < 0 || canvas_x >= canvas.width) continue;
            const auto source_offset = (static_cast<std::size_t>(mark_y) * mark.width + mark_x) * 4U;
            const auto destination_offset = (static_cast<std::size_t>(canvas_y) * canvas.width +
                                             static_cast<std::size_t>(canvas_x)) * 4U;
            const double source_alpha = static_cast<double>(mark.pixels[source_offset + 3U]) / 255.0 * opacity;
            if (source_alpha <= 0.0) continue;
            const double destination_alpha = static_cast<double>(canvas.pixels[destination_offset + 3U]) / 255.0;
            const double output_alpha = source_alpha + destination_alpha * (1.0 - source_alpha);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const double premultiplied = mark.pixels[source_offset + channel] * source_alpha +
                    canvas.pixels[destination_offset + channel] * destination_alpha * (1.0 - source_alpha);
                canvas.pixels[destination_offset + channel] = output_alpha > 0.0
                    ? clamp_byte(premultiplied / output_alpha) : 0U;
            }
            canvas.pixels[destination_offset + 3U] = clamp_byte(output_alpha * 255.0);
        }
    }
}

[[nodiscard]] OperationResult<std::size_t> place_marks(RgbaImage& canvas, const RgbaImage& mark,
                                                       const WatermarkSpec& spec,
                                                       const WatermarkRenderOptions& options,
                                                       std::stop_token cancellation) {
    if (spec.placement != WatermarkPlacement::tiled) {
        const auto [left, top] = anchor_position(spec.placement, mark, canvas.width, canvas.height, spec);
        composite_mark(canvas, mark, static_cast<std::int64_t>(std::llround(left)),
                       static_cast<std::int64_t>(std::llround(top)), spec.opacity, cancellation);
        if (cancellation.stop_requested()) return cancelled();
        return 1U;
    }
    const double gap_x = mark.width * spec.tile_gap_fraction;
    const double gap_y = mark.height * spec.tile_gap_fraction;
    const auto step_x = std::max<std::uint64_t>(1U, round_nonnegative(mark.width + gap_x));
    const auto step_y = std::max<std::uint64_t>(1U, round_nonnegative(mark.height + gap_y));
    const auto columns = static_cast<std::uint64_t>(canvas.width / step_x) + 3U;
    const auto rows = static_cast<std::uint64_t>(canvas.height / step_y) + 3U;
    if (columns > options.maximum_tile_count / rows) {
        return invalid("Tiled watermark exceeds the configured repetition limit; increase its size or gap.");
    }
    const auto count = static_cast<std::size_t>(columns * rows);
    const auto mark_pixels = static_cast<std::size_t>(mark.width) * mark.height;
    constexpr std::size_t kMaximumCompositePixelVisits = 128U << 20U;
    if (mark_pixels != 0U && count > kMaximumCompositePixelVisits / mark_pixels) {
        return invalid("Tiled watermark exceeds the configured rendering-work limit; increase its size or gap.");
    }
    const auto start_x = -static_cast<std::int64_t>(mark.width);
    const auto start_y = -static_cast<std::int64_t>(mark.height);
    std::size_t visible_placements = 0U;
    for (std::uint64_t row = 0U; row < rows; ++row) {
        if (cancellation.stop_requested()) return cancelled();
        for (std::uint64_t column = 0U; column < columns; ++column) {
            const auto left = start_x + static_cast<std::int64_t>(column * step_x);
            const auto top = start_y + static_cast<std::int64_t>(row * step_y);
            if (left >= canvas.width || top >= canvas.height ||
                left + mark.width <= 0 || top + mark.height <= 0) {
                continue;
            }
            composite_mark(canvas, mark, left, top, spec.opacity, cancellation);
            ++visible_placements;
        }
    }
    if (cancellation.stop_requested()) return cancelled();
    return visible_placements;
}

struct CodecDeleter {
    void operator()(AVCodecContext* context) const noexcept { avcodec_free_context(&context); }
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct PacketDeleter {
    void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_png(const RgbaImage& image,
                                                                   std::size_t maximum_bytes,
                                                                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (encoder == nullptr) {
        return error(OperationErrorCode::unsupported, "The linked FFmpeg build has no PNG encoder.");
    }
    // The PNG encoder is required to advertise RGBA; avoid a silent alpha-dropping conversion.
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_formats = nullptr;
    int supported_format_count = 0;
    if (avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_PIX_FORMAT, 0U, &supported_formats,
                                    &supported_format_count) == 0 &&
        supported_formats != nullptr) {
        const auto* formats = static_cast<const AVPixelFormat*>(supported_formats);
        bool rgba_supported = false;
        for (int index = 0; index < supported_format_count; ++index) {
            rgba_supported = rgba_supported || formats[index] == AV_PIX_FMT_RGBA;
        }
        if (!rgba_supported) {
            return error(OperationErrorCode::unsupported, "The PNG encoder does not support RGBA output.");
        }
    }
#else
    if (encoder->pix_fmts != nullptr) {
        bool rgba_supported = false;
        for (const auto* format = encoder->pix_fmts; *format != AV_PIX_FMT_NONE; ++format) {
            rgba_supported = rgba_supported || *format == AV_PIX_FMT_RGBA;
        }
        if (!rgba_supported) {
            return error(OperationErrorCode::unsupported, "The PNG encoder does not support RGBA output.");
        }
    }
#endif
    std::unique_ptr<AVCodecContext, CodecDeleter> context(avcodec_alloc_context3(encoder));
    if (context == nullptr) return error(OperationErrorCode::internal_error, "Could not allocate the PNG encoder.");
    context->width = static_cast<int>(image.width);
    context->height = static_cast<int>(image.height);
    context->pix_fmt = AV_PIX_FMT_RGBA;
    context->time_base = AVRational{1, 1};
    context->thread_count = 1;
    context->compression_level = 6;
    int status = avcodec_open2(context.get(), encoder, nullptr);
    if (status < 0) return error(OperationErrorCode::unsupported, "The PNG encoder could not open RGBA mode.");
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (frame == nullptr || packet == nullptr) {
        return error(OperationErrorCode::internal_error, "Could not allocate PNG frame buffers.");
    }
    frame->format = AV_PIX_FMT_RGBA;
    frame->width = context->width;
    frame->height = context->height;
    status = av_frame_get_buffer(frame.get(), 32);
    if (status < 0) return error(OperationErrorCode::internal_error, "Could not allocate the PNG pixel buffer.");
    status = av_frame_make_writable(frame.get());
    if (status < 0) return error(OperationErrorCode::internal_error, "The PNG pixel buffer is not writable.");
    const auto row_bytes = static_cast<std::size_t>(image.width) * 4U;
    for (std::uint32_t y = 0U; y < image.height; ++y) {
        if ((y & 0x3fU) == 0U && cancellation.stop_requested()) return cancelled();
        std::copy_n(image.pixels.data() + static_cast<std::size_t>(y) * row_bytes, row_bytes,
                    frame->data[0] + static_cast<std::size_t>(y) * frame->linesize[0]);
    }
    std::vector<std::uint8_t> bytes;
    const auto drain = [&](bool flushing) -> OperationResult<bool> {
        for (;;) {
            if (cancellation.stop_requested()) return cancelled();
            status = avcodec_receive_packet(context.get(), packet.get());
            if (status == AVERROR_EOF) return true;
            if (status == AVERROR(EAGAIN)) return !flushing;
            if (status < 0) return error(OperationErrorCode::io_error, "PNG image encoding failed.");
            if (packet->size < 0 || static_cast<std::size_t>(packet->size) > maximum_bytes - bytes.size()) {
                return error(OperationErrorCode::io_error, "PNG output exceeds the configured byte limit.");
            }
            bytes.insert(bytes.end(), packet->data, packet->data + packet->size);
            av_packet_unref(packet.get());
        }
    };
    status = avcodec_send_frame(context.get(), frame.get());
    if (status < 0) return error(OperationErrorCode::io_error, "The PNG encoder rejected the image pixels.");
    auto drained = drain(false);
    if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
    status = avcodec_send_frame(context.get(), nullptr);
    if (status == AVERROR(EAGAIN)) {
        drained = drain(false);
        if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
        status = avcodec_send_frame(context.get(), nullptr);
    }
    if (status < 0 && status != AVERROR_EOF) {
        return error(OperationErrorCode::io_error, "The PNG encoder could not finish the image.");
    }
    if (status != AVERROR_EOF) {
        drained = drain(true);
        if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
        if (!std::get<bool>(drained)) {
            return error(OperationErrorCode::io_error, "The PNG encoder returned an incomplete image.");
        }
    }
    if (cancellation.stop_requested()) return cancelled();
    if (bytes.empty()) return error(OperationErrorCode::io_error, "The PNG encoder produced no image bytes.");
    return bytes;
}

[[nodiscard]] bool append_text(std::vector<std::uint8_t>& output, std::string_view text,
                               std::size_t maximum_bytes) {
    if (text.size() > maximum_bytes - output.size()) return false;
    output.insert(output.end(), text.begin(), text.end());
    return true;
}

[[nodiscard]] bool append_data(std::vector<std::uint8_t>& output, std::span<const std::uint8_t> data,
                               std::size_t maximum_bytes) {
    if (data.size() > maximum_bytes - output.size()) return false;
    output.insert(output.end(), data.begin(), data.end());
    return true;
}

[[nodiscard]] std::string padded_offset(std::size_t value) {
    std::string digits = std::to_string(value);
    if (digits.size() > 10U) return {};
    return std::string(10U - digits.size(), '0') + digits;
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_pdf(const RgbaImage& image,
                                                                    std::size_t maximum_bytes,
                                                                    std::stop_token cancellation) {
    const auto pixels = static_cast<std::size_t>(image.width) * image.height;
    if (pixels > maximum_bytes / 4U) {
        return error(OperationErrorCode::io_error, "PDF image data exceeds the configured output byte limit.");
    }
    std::vector<std::uint8_t> rgb;
    std::vector<std::uint8_t> alpha;
    rgb.reserve(pixels * 3U);
    alpha.reserve(pixels);
    bool has_transparency = false;
    for (std::size_t index = 0U; index < pixels; ++index) {
        if ((index & 0x3ffffU) == 0U && cancellation.stop_requested()) return cancelled();
        const auto offset = index * 4U;
        rgb.push_back(image.pixels[offset]);
        rgb.push_back(image.pixels[offset + 1U]);
        rgb.push_back(image.pixels[offset + 2U]);
        const auto value = image.pixels[offset + 3U];
        alpha.push_back(value);
        has_transparency = has_transparency || value != 255U;
    }
    const std::size_t content_object = has_transparency ? 6U : 5U;
    const std::size_t object_count = content_object;
    std::vector<std::size_t> offsets(object_count + 1U, 0U);
    std::vector<std::uint8_t> output;
    output.reserve(std::min(maximum_bytes, pixels * 4U + 2'048U));
    constexpr std::array<std::uint8_t, 15U> header{
        '%', 'P', 'D', 'F', '-', '1', '.', '7', '\n', '%', 0xe2U, 0xe3U, 0xcfU, 0xd3U, '\n'};
    if (!append_data(output, header, maximum_bytes)) {
        return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    const auto begin_object = [&output, &offsets, maximum_bytes](std::size_t number) {
        offsets[number] = output.size();
        return append_text(output, std::to_string(number) + " 0 obj\n", maximum_bytes);
    };
    if (!begin_object(1U) || !append_text(output, "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n", maximum_bytes) ||
        !begin_object(2U) || !append_text(output, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n", maximum_bytes) ||
        !begin_object(3U)) {
        return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    std::string page = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + std::to_string(image.width) + " " +
        std::to_string(image.height) + "] /Resources << /XObject << /Im0 4 0 R >> >> /Contents " +
        std::to_string(content_object) + " 0 R >>\nendobj\n";
    if (!append_text(output, page, maximum_bytes) || !begin_object(4U)) {
        return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    std::string image_dictionary = "<< /Type /XObject /Subtype /Image /Width " + std::to_string(image.width) +
        " /Height " + std::to_string(image.height) + " /ColorSpace /DeviceRGB /BitsPerComponent 8";
    if (has_transparency) image_dictionary += " /SMask 5 0 R";
    image_dictionary += " /Length " + std::to_string(rgb.size()) + " >>\nstream\n";
    if (!append_text(output, image_dictionary, maximum_bytes) || !append_data(output, rgb, maximum_bytes) ||
        !append_text(output, "\nendstream\nendobj\n", maximum_bytes)) {
        return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    if (has_transparency) {
        if (!begin_object(5U)) return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        std::string mask_dictionary = "<< /Type /XObject /Subtype /Image /Width " + std::to_string(image.width) +
            " /Height " + std::to_string(image.height) + " /ColorSpace /DeviceGray /BitsPerComponent 8 /Length " +
            std::to_string(alpha.size()) + " >>\nstream\n";
        if (!append_text(output, mask_dictionary, maximum_bytes) || !append_data(output, alpha, maximum_bytes) ||
            !append_text(output, "\nendstream\nendobj\n", maximum_bytes)) {
            return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }
    }
    if (!begin_object(content_object)) return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    const auto content = "q\n" + std::to_string(image.width) + " 0 0 " + std::to_string(image.height) +
                         " 0 0 cm\n/Im0 Do\nQ\n";
    std::string content_dictionary = "<< /Length " + std::to_string(content.size()) + " >>\nstream\n";
    if (!append_text(output, content_dictionary, maximum_bytes) || !append_text(output, content, maximum_bytes) ||
        !append_text(output, "endstream\nendobj\n", maximum_bytes)) {
        return error(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    if (cancellation.stop_requested()) return cancelled();
    const auto xref_offset = output.size();
    if (!append_text(output, "xref\n0 " + std::to_string(object_count + 1U) +
                             "\n0000000000 65535 f \n", maximum_bytes)) {
        return error(OperationErrorCode::io_error, "PDF cross-reference exceeds the configured byte limit.");
    }
    for (std::size_t object = 1U; object <= object_count; ++object) {
        const auto offset = padded_offset(offsets[object]);
        if (offset.empty() || !append_text(output, offset + " 00000 n \n", maximum_bytes)) {
            return error(OperationErrorCode::io_error, "PDF cross-reference exceeds the configured byte limit.");
        }
    }
    const auto trailer = "trailer\n<< /Size " + std::to_string(object_count + 1U) +
        " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref_offset) + "\n%%EOF\n";
    if (!append_text(output, trailer, maximum_bytes)) {
        return error(OperationErrorCode::io_error, "PDF trailer exceeds the configured byte limit.");
    }
    return output;
}

[[nodiscard]] OperationResult<RgbaImage> make_preview(const RgbaImage& image,
                                                      std::uint32_t maximum_dimension,
                                                      std::stop_token cancellation) {
    if (image.width <= maximum_dimension && image.height <= maximum_dimension) return image;
    const double scale = std::min(static_cast<double>(maximum_dimension) / image.width,
                                  static_cast<double>(maximum_dimension) / image.height);
    const auto width = std::max(1U, static_cast<std::uint32_t>(std::floor(image.width * scale)));
    const auto height = std::max(1U, static_cast<std::uint32_t>(std::floor(image.height * scale)));
    auto preview = resize_rgba(image, width, height, cancellation);
    if (cancellation.stop_requested()) return cancelled();
    return preview;
}

[[nodiscard]] bool valid_batch_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 128U) return false;
    for (const unsigned char byte : id) {
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '-' || byte == '_' || byte == '.')) return false;
    }
    return true;
}

[[nodiscard]] OperationResult<WatermarkArtifact> render_after_validation(
    const WatermarkRasterView& source, const WatermarkSpec& spec, WatermarkExportFormat format,
    const WatermarkRenderOptions& options, std::stop_token cancellation) {
    if (!valid_raster(source, options)) return invalid("Source image dimensions, stride, alpha plane, or bytes are invalid.");
    if (cancellation.stop_requested()) return cancelled();
    auto base_overlay = std::visit([&](const auto& layer) -> OperationResult<RgbaImage> {
        using Layer = std::decay_t<decltype(layer)>;
        if constexpr (std::is_same_v<Layer, WatermarkTextLayer>) {
            return make_text_overlay(layer, source.height, options, spec, cancellation);
        } else {
            return make_image_overlay(layer.image, source.width, options, spec, cancellation);
        }
    }, spec.layer);
    if (std::holds_alternative<OperationError>(base_overlay)) return std::get<OperationError>(std::move(base_overlay));
    auto rotated_result = make_rotated_overlay(std::get<RgbaImage>(std::move(base_overlay)), spec.rotation_degrees,
                                               options, cancellation);
    if (std::holds_alternative<OperationError>(rotated_result)) return std::get<OperationError>(std::move(rotated_result));
    auto mark = std::get<RgbaImage>(std::move(rotated_result));

    RgbaImage canvas{source.width, source.height,
                     std::vector<std::uint8_t>(static_cast<std::size_t>(source.width) * source.height * 4U)};
    for (std::uint32_t y = 0U; y < source.height; ++y) {
        if ((y & 0x3fU) == 0U && cancellation.stop_requested()) return cancelled();
        const auto source_row = static_cast<std::size_t>(y) * source.rgb24_row_stride;
        for (std::uint32_t x = 0U; x < source.width; ++x) {
            const auto source_offset = source_row + static_cast<std::size_t>(x) * 3U;
            const auto pixel_index = static_cast<std::size_t>(y) * source.width + x;
            const auto destination_offset = pixel_index * 4U;
            canvas.pixels[destination_offset] = source.rgb24[source_offset];
            canvas.pixels[destination_offset + 1U] = source.rgb24[source_offset + 1U];
            canvas.pixels[destination_offset + 2U] = source.rgb24[source_offset + 2U];
            canvas.pixels[destination_offset + 3U] = alpha_at(source, pixel_index);
        }
    }
    auto placements = place_marks(canvas, mark, spec, options, cancellation);
    if (std::holds_alternative<OperationError>(placements)) return std::get<OperationError>(std::move(placements));
    if (cancellation.stop_requested()) return cancelled();

    auto preview_result = make_preview(canvas, options.preview_maximum_dimension, cancellation);
    if (std::holds_alternative<OperationError>(preview_result)) return std::get<OperationError>(std::move(preview_result));
    auto preview = std::get<RgbaImage>(std::move(preview_result));
    auto preview_png_result = encode_png(preview, options.maximum_output_bytes, cancellation);
    if (std::holds_alternative<OperationError>(preview_png_result)) return std::get<OperationError>(std::move(preview_png_result));

    OperationResult<std::vector<std::uint8_t>> encoded = format == WatermarkExportFormat::png
        ? encode_png(canvas, options.maximum_output_bytes, cancellation)
        : encode_pdf(canvas, options.maximum_output_bytes, cancellation);
    if (std::holds_alternative<OperationError>(encoded)) return std::get<OperationError>(std::move(encoded));
    if (cancellation.stop_requested()) return cancelled();
    WatermarkArtifact artifact;
    artifact.width = canvas.width;
    artifact.height = canvas.height;
    artifact.format = format;
    artifact.mime_type = format == WatermarkExportFormat::png ? "image/png" : "application/pdf";
    artifact.bytes = std::get<std::vector<std::uint8_t>>(std::move(encoded));
    artifact.preview_width = preview.width;
    artifact.preview_height = preview.height;
    artifact.preview_rgba8 = std::move(preview.pixels);
    artifact.preview_png = std::get<std::vector<std::uint8_t>>(std::move(preview_png_result));
    artifact.watermark_placements = std::get<std::size_t>(placements);
    return artifact;
}

} // namespace

OperationResult<WatermarkArtifact>
render_visible_watermark(const WatermarkRasterView& source, const WatermarkSpec& spec,
                         WatermarkExportFormat format, const WatermarkRenderOptions& options,
                         std::stop_token cancellation) {
    if (!valid_format(format)) return invalid("Watermark export format is unknown.");
    auto spec_status = validate_spec(spec, options);
    if (std::holds_alternative<OperationError>(spec_status)) return std::get<OperationError>(std::move(spec_status));
    if (!valid_raster(source, options)) return invalid("Source image dimensions, stride, alpha plane, or bytes are invalid.");
    return render_after_validation(source, spec, format, options, cancellation);
}

OperationResult<WatermarkArtifact>
render_visible_watermark_file(const std::filesystem::path& source_path, const WatermarkSpec& spec,
                              WatermarkExportFormat format, const WatermarkRenderOptions& options,
                              std::stop_token cancellation) {
    auto spec_status = validate_spec(spec, options);
    if (std::holds_alternative<OperationError>(spec_status)) return std::get<OperationError>(std::move(spec_status));
    if (!valid_format(format)) return invalid("Watermark export format is unknown.");
    if (cancellation.stop_requested()) return cancelled();
    RasterImageDecodeOptions decode_options;
    decode_options.maximum_pixels = options.maximum_pixels;
    decode_options.maximum_dimension = options.maximum_dimension;
    decode_options.maximum_output_bytes = options.maximum_output_bytes;
    decode_options.preserve_alpha = true;
    auto decoded_result = decode_raster_image_file(source_path, decode_options, cancellation);
    if (std::holds_alternative<OperationError>(decoded_result)) return std::get<OperationError>(std::move(decoded_result));
    auto decoded = std::get<DecodedRasterImage>(std::move(decoded_result));
    const WatermarkRasterView source{decoded.width, decoded.height, decoded.row_stride,
                                     decoded.rgb24, decoded.alpha8};
    return render_after_validation(source, spec, format, options, cancellation);
}

OperationResult<WatermarkBatchReport>
render_visible_watermark_batch(std::span<const WatermarkBatchInput> inputs, const WatermarkSpec& spec,
                               WatermarkExportFormat format, const WatermarkRenderOptions& options,
                               std::size_t maximum_total_output_bytes, std::stop_token cancellation) {
    if (!valid_format(format) || !valid_options(options) || inputs.empty() ||
        inputs.size() > kWatermarkStudioMaximumBatchItems || maximum_total_output_bytes == 0U ||
        maximum_total_output_bytes > kWatermarkStudioMaximumBatchOutputBytes) {
        return invalid("Batch size, format, output budget, or rendering limits are outside supported bounds.");
    }
    auto spec_status = validate_spec(spec, options);
    if (std::holds_alternative<OperationError>(spec_status)) return std::get<OperationError>(std::move(spec_status));
    std::set<std::string_view> ids;
    for (const auto& input : inputs) {
        if (!valid_batch_id(input.id) || !ids.insert(input.id).second) {
            return invalid("Batch item identifiers must be unique bounded ASCII labels.");
        }
    }
    WatermarkBatchReport report;
    report.items.reserve(inputs.size());
    std::size_t retained_bytes = 0U;
    for (const auto& input : inputs) {
        if (cancellation.stop_requested()) return cancelled();
        auto rendered = render_after_validation(input.image, spec, format, options, cancellation);
        if (std::holds_alternative<OperationError>(rendered)) {
            const auto item_error = std::get<OperationError>(std::move(rendered));
            if (item_error.code == OperationErrorCode::cancelled) return item_error;
            report.items.push_back({input.id, item_error});
            ++report.failed;
            continue;
        }
        auto artifact = std::get<WatermarkArtifact>(std::move(rendered));
        const auto this_retained = artifact.bytes.size() + artifact.preview_png.size() + artifact.preview_rgba8.size();
        if (this_retained > maximum_total_output_bytes - retained_bytes) {
            const OperationError item_error{OperationErrorCode::io_error,
                "The rendered artifact exceeds the remaining batch output budget."};
            report.items.push_back({input.id, item_error});
            ++report.failed;
            continue;
        }
        retained_bytes += this_retained;
        report.output_bytes += artifact.bytes.size();
        report.items.push_back({input.id, std::move(artifact)});
        ++report.succeeded;
    }
    report.retained_bytes = retained_bytes;
    return report;
}

OperationResult<WatermarkBatchReport>
render_visible_watermark_file_batch(std::span<const WatermarkFileBatchInput> inputs,
                                    const WatermarkSpec& spec, WatermarkExportFormat format,
                                    const WatermarkRenderOptions& options,
                                    std::size_t maximum_total_output_bytes,
                                    std::stop_token cancellation) {
    if (!valid_format(format) || !valid_options(options) || inputs.empty() ||
        inputs.size() > kWatermarkStudioMaximumBatchItems || maximum_total_output_bytes == 0U ||
        maximum_total_output_bytes > kWatermarkStudioMaximumBatchOutputBytes) {
        return invalid("Batch size, format, output budget, or rendering limits are outside supported bounds.");
    }
    auto spec_status = validate_spec(spec, options);
    if (std::holds_alternative<OperationError>(spec_status)) return std::get<OperationError>(std::move(spec_status));
    std::set<std::string_view> ids;
    for (const auto& input : inputs) {
        if (!valid_batch_id(input.id) || input.path.empty() || !ids.insert(input.id).second) {
            return invalid("Batch item identifiers and source paths must be nonempty and identifiers unique bounded ASCII labels.");
        }
    }
    RasterImageDecodeOptions decode_options;
    decode_options.maximum_pixels = options.maximum_pixels;
    decode_options.maximum_dimension = options.maximum_dimension;
    decode_options.maximum_output_bytes = options.maximum_output_bytes;
    decode_options.preserve_alpha = true;
    WatermarkBatchReport report;
    report.items.reserve(inputs.size());
    std::size_t retained_bytes = 0U;
    for (const auto& input : inputs) {
        if (cancellation.stop_requested()) return cancelled();
        auto decoded_result = decode_raster_image_file(input.path, decode_options, cancellation);
        if (std::holds_alternative<OperationError>(decoded_result)) {
            auto item_error = std::get<OperationError>(std::move(decoded_result));
            if (item_error.code == OperationErrorCode::cancelled) return item_error;
            report.items.push_back({input.id, std::move(item_error)});
            ++report.failed;
            continue;
        }
        auto decoded = std::get<DecodedRasterImage>(std::move(decoded_result));
        const WatermarkRasterView source{decoded.width, decoded.height, decoded.row_stride,
                                         decoded.rgb24, decoded.alpha8};
        auto rendered = render_after_validation(source, spec, format, options, cancellation);
        if (std::holds_alternative<OperationError>(rendered)) {
            auto item_error = std::get<OperationError>(std::move(rendered));
            if (item_error.code == OperationErrorCode::cancelled) return item_error;
            report.items.push_back({input.id, std::move(item_error)});
            ++report.failed;
            continue;
        }
        auto artifact = std::get<WatermarkArtifact>(std::move(rendered));
        const auto this_retained = artifact.bytes.size() + artifact.preview_png.size() + artifact.preview_rgba8.size();
        if (this_retained > maximum_total_output_bytes - retained_bytes) {
            const OperationError item_error{OperationErrorCode::io_error,
                "The rendered artifact exceeds the remaining batch output budget."};
            report.items.push_back({input.id, item_error});
            ++report.failed;
            continue;
        }
        retained_bytes += this_retained;
        report.output_bytes += artifact.bytes.size();
        report.items.push_back({input.id, std::move(artifact)});
        ++report.succeeded;
    }
    report.retained_bytes = retained_bytes;
    return report;
}

const char* to_string(WatermarkPlacement placement) noexcept {
    switch (placement) {
    case WatermarkPlacement::top_left: return "top_left";
    case WatermarkPlacement::top_center: return "top_center";
    case WatermarkPlacement::top_right: return "top_right";
    case WatermarkPlacement::middle_left: return "middle_left";
    case WatermarkPlacement::center: return "center";
    case WatermarkPlacement::middle_right: return "middle_right";
    case WatermarkPlacement::bottom_left: return "bottom_left";
    case WatermarkPlacement::bottom_center: return "bottom_center";
    case WatermarkPlacement::bottom_right: return "bottom_right";
    case WatermarkPlacement::custom: return "custom";
    case WatermarkPlacement::tiled: return "tiled";
    }
    return "unknown";
}

const char* to_string(WatermarkExportFormat format) noexcept {
    switch (format) {
    case WatermarkExportFormat::png: return "png";
    case WatermarkExportFormat::pdf: return "pdf";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
