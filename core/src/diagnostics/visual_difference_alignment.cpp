// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/visual_difference_alignment.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kAlignmentThumbnailMaximumAxis = 128U;
constexpr std::size_t kAlignmentMinimumSamples = 64U;
constexpr std::size_t kStructuralGridAxis = 16U;
constexpr std::size_t kStructuralProjectionBins = 64U;
constexpr std::size_t kPerceptualWindowAxis = 8U;

[[nodiscard]] OperationError fail(OperationErrorCode code, const char* message) {
    return OperationError{code, message};
}

[[nodiscard]] bool checked_raster_bytes(const VisualDifferenceRasterView& image,
                                        std::size_t maximum_pixels,
                                        std::uint32_t maximum_dimension,
                                        std::size_t& byte_count) noexcept {
    if (image.width == 0U || image.height == 0U || image.width > maximum_dimension ||
        image.height > maximum_dimension ||
        static_cast<std::size_t>(image.width) > maximum_pixels / static_cast<std::size_t>(image.height) ||
        static_cast<std::size_t>(image.width) > std::numeric_limits<std::size_t>::max() / 3U) return false;
    const auto minimum_stride = static_cast<std::size_t>(image.width) * 3U;
    if (image.row_stride < minimum_stride ||
        static_cast<std::size_t>(image.height) > std::numeric_limits<std::size_t>::max() / image.row_stride) return false;
    byte_count = image.row_stride * static_cast<std::size_t>(image.height);
    return image.pixels.size() >= byte_count;
}

[[nodiscard]] bool valid_affine(const VisualDifferenceAffineTransform& transform) noexcept {
    const std::array<double, 6U> values{{transform.xx, transform.xy, transform.x_offset,
                                         transform.yx, transform.yy, transform.y_offset}};
    if (!std::all_of(values.begin(), values.end(), [](double value) { return std::isfinite(value); }) ||
        std::abs(transform.xx) > 2.0 || std::abs(transform.xy) > 2.0 ||
        std::abs(transform.yx) > 2.0 || std::abs(transform.yy) > 2.0 ||
        std::abs(transform.x_offset) > 32'768.0 || std::abs(transform.y_offset) > 32'768.0) return false;
    const double determinant = transform.xx * transform.yy - transform.xy * transform.yx;
    return std::isfinite(determinant) && std::abs(determinant) >= 0.05 && std::abs(determinant) <= 4.0;
}

[[nodiscard]] std::uint8_t pixel_luminance(const std::uint8_t* pixel) noexcept {
    const auto value = (77U * static_cast<unsigned>(pixel[0U]) +
                        150U * static_cast<unsigned>(pixel[1U]) +
                        29U * static_cast<unsigned>(pixel[2U]) + 128U) >> 8U;
    return static_cast<std::uint8_t>(value);
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto first = static_cast<std::uint8_t>(value[index]);
        if (first <= 0x7FU) {
            if (first == 0U) return false;
            ++index;
            continue;
        }
        std::size_t continuation_count{};
        std::uint32_t codepoint{};
        if ((first & 0xE0U) == 0xC0U) { continuation_count = 1U; codepoint = first & 0x1FU; }
        else if ((first & 0xF0U) == 0xE0U) { continuation_count = 2U; codepoint = first & 0x0FU; }
        else if ((first & 0xF8U) == 0xF0U) { continuation_count = 3U; codepoint = first & 0x07U; }
        else return false;
        if (continuation_count > value.size() - index - 1U) return false;
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto next = static_cast<std::uint8_t>(value[index + offset]);
            if ((next & 0xC0U) != 0x80U) return false;
            codepoint = (codepoint << 6U) | (next & 0x3FU);
        }
        if ((continuation_count == 1U && codepoint < 0x80U) ||
            (continuation_count == 2U && codepoint < 0x800U) ||
            (continuation_count == 3U && codepoint < 0x10000U) ||
            codepoint > 0x10FFFFU || (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) return false;
        index += continuation_count + 1U;
    }
    return true;
}

[[nodiscard]] bool valid_text_evidence(const VisualDifferenceTextEvidenceView& evidence) noexcept {
    if ((!evidence.reference_available && !evidence.reference_lines.empty()) ||
        (!evidence.comparison_available && !evidence.comparison_lines.empty()) ||
        evidence.reference_lines.size() > kVisualDifferenceMaximumTextLines ||
        evidence.comparison_lines.size() > kVisualDifferenceMaximumTextLines) return false;
    std::size_t bytes = 0U;
    const auto check = [&bytes](std::span<const std::string_view> lines) {
        for (const auto line : lines) {
            if (line.size() > kVisualDifferenceMaximumTextBytes - bytes || !valid_utf8(line)) return false;
            bytes += line.size();
        }
        return true;
    };
    return check(evidence.reference_lines) && check(evidence.comparison_lines);
}

[[nodiscard]] std::string normalize_text_line(std::string_view line) {
    std::string normalized;
    normalized.reserve(line.size());
    bool pending_space = false;
    for (const char character : line) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == ' ' || byte == '\t' || byte == '\v' || byte == '\f') {
            if (!normalized.empty()) pending_space = true;
            continue;
        }
        if (pending_space) normalized.push_back(' ');
        pending_space = false;
        normalized.push_back(character);
    }
    return normalized;
}

[[nodiscard]] std::uint8_t otsu_threshold(const std::array<std::size_t, 256U>& histogram,
                                           std::size_t total) noexcept {
    if (total == 0U) return 127U;
    double weighted_total = 0.0;
    for (std::size_t index = 0U; index < histogram.size(); ++index)
        weighted_total += static_cast<double>(index) * static_cast<double>(histogram[index]);
    std::size_t background_count = 0U;
    double background_weight = 0.0;
    double best_variance = -1.0;
    std::size_t threshold = 127U;
    for (std::size_t index = 0U; index < histogram.size(); ++index) {
        background_count += histogram[index];
        if (background_count == 0U) continue;
        const auto foreground_count = total - background_count;
        if (foreground_count == 0U) break;
        background_weight += static_cast<double>(index) * static_cast<double>(histogram[index]);
        const double background_mean = background_weight / static_cast<double>(background_count);
        const double foreground_mean = (weighted_total - background_weight) / static_cast<double>(foreground_count);
        const double delta = background_mean - foreground_mean;
        const double variance = static_cast<double>(background_count) * static_cast<double>(foreground_count) * delta * delta;
        if (variance > best_variance) { best_variance = variance; threshold = index; }
    }
    if (threshold == 0U) threshold = 127U;
    return static_cast<std::uint8_t>(threshold);
}

[[nodiscard]] double mean_absolute_profile_difference(
    const std::array<double, kStructuralProjectionBins>& first,
    const std::array<double, kStructuralProjectionBins>& second,
    const std::array<std::size_t, kStructuralProjectionBins>& samples) noexcept {
    double sum = 0.0;
    std::size_t populated = 0U;
    for (std::size_t index = 0U; index < samples.size(); ++index) {
        if (samples[index] == 0U) continue;
        sum += std::abs(first[index] - second[index]);
        ++populated;
    }
    return populated == 0U ? 0.0 : std::clamp(1.0 - sum / static_cast<double>(populated), 0.0, 1.0);
}

struct TranslationScore {
    std::int32_t x{};
    std::int32_t y{};
    double correlation{-1.0};
    std::size_t samples{};
    bool valid{};
};

[[nodiscard]] TranslationScore score_translation(const VisualDifferenceRasterView& reference,
                                                  const VisualDifferenceRasterView& comparison,
                                                  std::int32_t shift_x, std::int32_t shift_y,
                                                  std::size_t sample_step,
                                                  std::stop_token cancellation) noexcept {
    TranslationScore score;
    score.x = shift_x;
    score.y = shift_y;
    double sum_reference = 0.0;
    double sum_comparison = 0.0;
    double square_reference = 0.0;
    double square_comparison = 0.0;
    double product_sum = 0.0;
    for (std::uint32_t y = 0U; y < reference.height; y += static_cast<std::uint32_t>(sample_step)) {
        if (cancellation.stop_requested()) return score;
        const auto comparison_y_signed = static_cast<std::int64_t>(y) + shift_y;
        if (comparison_y_signed < 0 || comparison_y_signed >= comparison.height) continue;
        const auto comparison_y = static_cast<std::uint32_t>(comparison_y_signed);
        for (std::uint32_t x = 0U; x < reference.width; x += static_cast<std::uint32_t>(sample_step)) {
            const auto comparison_x_signed = static_cast<std::int64_t>(x) + shift_x;
            if (comparison_x_signed < 0 || comparison_x_signed >= comparison.width) continue;
            const auto comparison_x = static_cast<std::uint32_t>(comparison_x_signed);
            const auto reference_offset = static_cast<std::size_t>(y) * reference.row_stride +
                                          static_cast<std::size_t>(x) * 3U;
            const auto comparison_offset = static_cast<std::size_t>(comparison_y) * comparison.row_stride +
                                           static_cast<std::size_t>(comparison_x) * 3U;
            const double a = pixel_luminance(reference.pixels.data() + reference_offset);
            const double b = pixel_luminance(comparison.pixels.data() + comparison_offset);
            sum_reference += a;
            sum_comparison += b;
            square_reference += a * a;
            square_comparison += b * b;
            product_sum += a * b;
            ++score.samples;
        }
    }
    if (score.samples < kAlignmentMinimumSamples) return score;
    const double count = static_cast<double>(score.samples);
    const double covariance = product_sum - sum_reference * sum_comparison / count;
    const double variance_reference = square_reference - sum_reference * sum_reference / count;
    const double variance_comparison = square_comparison - sum_comparison * sum_comparison / count;
    if (variance_reference <= 1.0e-6 || variance_comparison <= 1.0e-6) return score;
    score.correlation = covariance / std::sqrt(variance_reference * variance_comparison);
    score.correlation = std::clamp(score.correlation, -1.0, 1.0);
    score.valid = std::isfinite(score.correlation);
    return score;
}

[[nodiscard]] bool deterministic_better(const TranslationScore& candidate,
                                        const TranslationScore& current) noexcept {
    if (!candidate.valid) return false;
    if (!current.valid || candidate.correlation > current.correlation + 1.0e-10) return true;
    if (candidate.correlation < current.correlation - 1.0e-10) return false;
    const auto candidate_distance = static_cast<std::int64_t>(candidate.x) * candidate.x +
                                    static_cast<std::int64_t>(candidate.y) * candidate.y;
    const auto current_distance = static_cast<std::int64_t>(current.x) * current.x +
                                 static_cast<std::int64_t>(current.y) * current.y;
    if (candidate_distance != current_distance) return candidate_distance < current_distance;
    if (candidate.y != current.y) return candidate.y < current.y;
    return candidate.x < current.x;
}

struct TranslationEstimate {
    TranslationScore best;
    double confidence{};
    bool ambiguous{};
    bool cancelled{};
};

[[nodiscard]] TranslationEstimate estimate_translation(const VisualDifferenceRasterView& reference,
                                                       const VisualDifferenceRasterView& comparison,
                                                       std::int32_t maximum_shift,
                                                       std::stop_token cancellation) {
    const auto maximum_dimension = std::max({reference.width, reference.height,
                                             comparison.width, comparison.height});
    const auto dimension_step = (static_cast<std::size_t>(maximum_dimension) +
                                 kAlignmentThumbnailMaximumAxis - 1U) / kAlignmentThumbnailMaximumAxis;
    const auto shift_step = (static_cast<std::size_t>(maximum_shift) + 23U) / 24U;
    const auto sample_step = std::max<std::size_t>({1U, dimension_step, shift_step});
    const auto coarse_radius = std::min<std::size_t>(24U,
        (static_cast<std::size_t>(maximum_shift) + sample_step - 1U) / sample_step);
    std::vector<TranslationScore> candidates;
    candidates.reserve((coarse_radius * 2U + 1U) * (coarse_radius * 2U + 1U) + 4'225U);
    TranslationScore coarse_best;
    for (std::int32_t coarse_y = -static_cast<std::int32_t>(coarse_radius);
         coarse_y <= static_cast<std::int32_t>(coarse_radius); ++coarse_y) {
        if (cancellation.stop_requested()) return {{}, 0.0, false, true};
        for (std::int32_t coarse_x = -static_cast<std::int32_t>(coarse_radius);
             coarse_x <= static_cast<std::int32_t>(coarse_radius); ++coarse_x) {
            const auto shift_x = coarse_x * static_cast<std::int32_t>(sample_step);
            const auto shift_y = coarse_y * static_cast<std::int32_t>(sample_step);
            if (std::abs(shift_x) > maximum_shift || std::abs(shift_y) > maximum_shift) continue;
            auto candidate = score_translation(reference, comparison, shift_x, shift_y, sample_step, cancellation);
            if (cancellation.stop_requested()) return {{}, 0.0, false, true};
            candidates.push_back(candidate);
            if (deterministic_better(candidate, coarse_best)) coarse_best = candidate;
        }
    }
    if (!coarse_best.valid) return {{}, 0.0, false, false};

    const auto refine_radius = static_cast<std::int32_t>(std::min<std::size_t>(sample_step, 32U));
    for (std::int32_t dy = -refine_radius; dy <= refine_radius; ++dy) {
        if (cancellation.stop_requested()) return {{}, 0.0, false, true};
        for (std::int32_t dx = -refine_radius; dx <= refine_radius; ++dx) {
            const auto shift_x = coarse_best.x + dx;
            const auto shift_y = coarse_best.y + dy;
            if (std::abs(shift_x) > maximum_shift || std::abs(shift_y) > maximum_shift) continue;
            auto candidate = score_translation(reference, comparison, shift_x, shift_y, sample_step, cancellation);
            if (cancellation.stop_requested()) return {{}, 0.0, false, true};
            candidates.push_back(candidate);
        }
    }

    TranslationScore best;
    for (const auto& candidate : candidates) {
        if (deterministic_better(candidate, best)) best = candidate;
    }
    if (!best.valid) return {{}, 0.0, false, false};
    double second_score = -1.0;
    const auto ambiguity_distance = static_cast<std::int32_t>(std::max<std::size_t>(2U, sample_step / 2U));
    for (const auto& candidate : candidates) {
        if (!candidate.valid || (candidate.x == best.x && candidate.y == best.y)) continue;
        const auto dx = std::abs(candidate.x - best.x);
        const auto dy = std::abs(candidate.y - best.y);
        if (dx <= ambiguity_distance && dy <= ambiguity_distance) continue;
        second_score = std::max(second_score, candidate.correlation);
    }
    const double confidence = std::clamp((best.correlation + 1.0) * 0.5, 0.0, 1.0);
    const bool ambiguous = second_score >= best.correlation - 0.02;
    return {best, confidence, ambiguous, false};
}

[[nodiscard]] bool valid_options(const VisualDifferenceOptions& options) noexcept {
    return options.maximum_input_bytes > 0U && options.maximum_input_bytes <= kVisualDifferenceMaximumInputBytes &&
           options.maximum_output_bytes > 0U && options.maximum_output_bytes <= kVisualDifferenceMaximumOutputBytes &&
           options.maximum_pixels_per_image > 0U &&
           options.maximum_pixels_per_image <= kVisualDifferenceMaximumPixelsPerImage &&
           options.maximum_dimension > 0U && options.maximum_dimension <= kVisualDifferenceMaximumDimension &&
           options.maximum_translation_pixels >= 0 &&
           options.maximum_translation_pixels <= kVisualDifferenceMaximumTranslation &&
           std::isfinite(options.minimum_alignment_confidence) &&
           options.minimum_alignment_confidence >= 0.0 && options.minimum_alignment_confidence <= 1.0 &&
           options.region_columns > 0U && options.region_columns <= kVisualDifferenceMaximumRegionAxis &&
           options.region_rows > 0U && options.region_rows <= kVisualDifferenceMaximumRegionAxis &&
           (options.preview_mode == VisualDifferencePreviewMode::difference_heatmap ||
            options.preview_mode == VisualDifferencePreviewMode::overlay) &&
           std::isfinite(options.overlay_comparison_opacity) &&
           options.overlay_comparison_opacity >= 0.0 && options.overlay_comparison_opacity <= 1.0 &&
           (options.alignment_mode == VisualDifferenceAlignmentMode::identity ||
            options.alignment_mode == VisualDifferenceAlignmentMode::estimate_translation ||
            options.alignment_mode == VisualDifferenceAlignmentMode::supplied_affine);
}

[[nodiscard]] bool map_point(const VisualDifferenceAffineTransform& transform, double x, double y,
                             double& mapped_x, double& mapped_y) noexcept {
    mapped_x = transform.xx * x + transform.xy * y + transform.x_offset;
    mapped_y = transform.yx * x + transform.yy * y + transform.y_offset;
    return std::isfinite(mapped_x) && std::isfinite(mapped_y);
}

void sample_bilinear(const VisualDifferenceRasterView& image, double x, double y,
                     std::array<std::uint8_t, 3U>& sample) noexcept {
    const auto x0 = static_cast<std::uint32_t>(std::floor(x));
    const auto y0 = static_cast<std::uint32_t>(std::floor(y));
    const auto x1 = std::min(x0 + 1U, image.width - 1U);
    const auto y1 = std::min(y0 + 1U, image.height - 1U);
    const double fx = x - static_cast<double>(x0);
    const double fy = y - static_cast<double>(y0);
    const std::array<std::size_t, 4U> offsets{{
        static_cast<std::size_t>(y0) * image.row_stride + static_cast<std::size_t>(x0) * 3U,
        static_cast<std::size_t>(y0) * image.row_stride + static_cast<std::size_t>(x1) * 3U,
        static_cast<std::size_t>(y1) * image.row_stride + static_cast<std::size_t>(x0) * 3U,
        static_cast<std::size_t>(y1) * image.row_stride + static_cast<std::size_t>(x1) * 3U,
    }};
    for (std::size_t channel = 0U; channel < 3U; ++channel) {
        const double top = static_cast<double>(image.pixels[offsets[0U] + channel]) * (1.0 - fx) +
                           static_cast<double>(image.pixels[offsets[1U] + channel]) * fx;
        const double bottom = static_cast<double>(image.pixels[offsets[2U] + channel]) * (1.0 - fx) +
                              static_cast<double>(image.pixels[offsets[3U] + channel]) * fx;
        sample[channel] = static_cast<std::uint8_t>(std::clamp(std::lround(top * (1.0 - fy) + bottom * fy),
                                                               0L, 255L));
    }
}

[[nodiscard]] std::uint8_t pixel_difference(const std::uint8_t* first,
                                            const std::array<std::uint8_t, 3U>& second) noexcept {
    const unsigned difference = static_cast<unsigned>(std::abs(static_cast<int>(first[0U]) - second[0U])) +
                               static_cast<unsigned>(std::abs(static_cast<int>(first[1U]) - second[1U])) +
                               static_cast<unsigned>(std::abs(static_cast<int>(first[2U]) - second[2U]));
    return static_cast<std::uint8_t>((difference + 1U) / 3U);
}

struct RegionAccumulator {
    std::size_t pixels{};
    std::size_t differing_pixels{};
    double difference_sum{};
    std::uint8_t maximum{};
};

struct PerceptualWindowAccumulator {
    std::size_t pixels{};
    double reference_sum{};
    double comparison_sum{};
    double reference_square_sum{};
    double comparison_square_sum{};
    double product_sum{};
};

[[nodiscard]] bool valid_preview(const VisualDifferencePreview& preview,
                                 std::size_t& output_bytes,
                                 std::string& header) {
    if (preview.width == 0U || preview.height == 0U ||
        preview.width > kVisualDifferenceMaximumDimension ||
        preview.height > kVisualDifferenceMaximumDimension ||
        static_cast<std::size_t>(preview.width) > std::numeric_limits<std::size_t>::max() / 3U) return false;
    const auto row_bytes = static_cast<std::size_t>(preview.width) * 3U;
    if (preview.row_stride < row_bytes ||
        static_cast<std::size_t>(preview.height) > std::numeric_limits<std::size_t>::max() / preview.row_stride ||
        preview.rgb24.size() < preview.row_stride * static_cast<std::size_t>(preview.height)) return false;
    const auto pixel_bytes = row_bytes * static_cast<std::size_t>(preview.height);
    header = "P6\n" + std::to_string(preview.width) + " " + std::to_string(preview.height) + "\n255\n";
    if (pixel_bytes > kVisualDifferenceMaximumPreviewExportBytes - header.size()) return false;
    output_bytes = pixel_bytes + header.size();
    return true;
}

#if defined(_WIN32)
[[nodiscard]] bool windows_local_destination(const std::filesystem::path& destination) {
    const auto native = destination.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return false;
    const auto root = destination.root_path().native();
    if (root.empty()) return false;
    const auto type = GetDriveTypeW(root.c_str());
    return type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_CDROM || type == DRIVE_RAMDISK;
}

[[nodiscard]] bool write_handle(HANDLE file, const char* bytes, std::size_t size,
                                std::stop_token cancellation) noexcept {
    std::size_t offset = 0U;
    while (offset < size) {
        if (cancellation.stop_requested()) return false;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(size - offset, MAXDWORD));
        DWORD written{};
        if (!WriteFile(file, bytes + offset, chunk, &written, nullptr) || written == 0U) return false;
        offset += written;
    }
    return true;
}

[[nodiscard]] bool read_handle(HANDLE file, char* bytes, std::size_t size,
                               std::stop_token cancellation) noexcept {
    std::size_t offset = 0U;
    while (offset < size) {
        if (cancellation.stop_requested()) return false;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(size - offset, MAXDWORD));
        DWORD read{};
        if (!ReadFile(file, bytes + offset, chunk, &read, nullptr) || read == 0U) return false;
        offset += read;
    }
    return true;
}
#else
[[nodiscard]] bool write_descriptor(int file, const char* bytes, std::size_t size,
                                    std::stop_token cancellation) noexcept {
    std::size_t offset = 0U;
    while (offset < size) {
        if (cancellation.stop_requested()) return false;
        const auto count = ::write(file, bytes + offset, size - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (count == 0) return false;
        offset += static_cast<std::size_t>(count);
    }
    return true;
}

[[nodiscard]] bool read_descriptor(int file, char* bytes, std::size_t size,
                                   std::stop_token cancellation) noexcept {
    std::size_t offset = 0U;
    while (offset < size) {
        if (cancellation.stop_requested()) return false;
        const auto count = ::read(file, bytes + offset, size - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (count == 0) return false;
        offset += static_cast<std::size_t>(count);
    }
    return true;
}
#endif

} // namespace

OperationResult<VisualDifferenceReport>
compare_visual_difference(const VisualDifferenceRasterView& reference,
                          const VisualDifferenceRasterView& comparison,
                          const VisualDifferenceOptions& options, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
    if (!valid_options(options)) {
        return fail(OperationErrorCode::invalid_input, "Visual comparison limits or options are outside supported bounds.");
    }
    if (!valid_text_evidence(options.text_evidence)) {
        return fail(OperationErrorCode::invalid_input,
                    "Explicit text evidence must be valid UTF-8 and remain within configured line and byte limits.");
    }
    if (reference.pixel_format != VisualDifferencePixelFormat::rgb24 ||
        comparison.pixel_format != VisualDifferencePixelFormat::rgb24) {
        return fail(OperationErrorCode::unsupported, "Visual comparison currently supports RGB24 rasters only.");
    }
    std::size_t reference_bytes{};
    std::size_t comparison_bytes{};
    if (!checked_raster_bytes(reference, options.maximum_pixels_per_image, options.maximum_dimension, reference_bytes) ||
        !checked_raster_bytes(comparison, options.maximum_pixels_per_image, options.maximum_dimension, comparison_bytes) ||
        reference_bytes > options.maximum_input_bytes ||
        comparison_bytes > options.maximum_input_bytes - std::min(options.maximum_input_bytes, reference_bytes)) {
        return fail(OperationErrorCode::invalid_input, "Raster layout or aggregate input size exceeds configured bounds.");
    }
    std::size_t output_row_stride{};
    std::size_t output_bytes{};
    if (static_cast<std::size_t>(reference.width) > std::numeric_limits<std::size_t>::max() / 3U) {
        return fail(OperationErrorCode::invalid_input, "Reference raster dimensions overflow output limits.");
    }
    output_row_stride = static_cast<std::size_t>(reference.width) * 3U;
    if (static_cast<std::size_t>(reference.height) > std::numeric_limits<std::size_t>::max() / output_row_stride) {
        return fail(OperationErrorCode::invalid_input, "Reference raster dimensions overflow output limits.");
    }
    output_bytes = output_row_stride * static_cast<std::size_t>(reference.height);
    if (output_bytes > options.maximum_output_bytes) {
        return fail(OperationErrorCode::invalid_input, "Difference preview exceeds configured output limits.");
    }
    if (options.alignment_mode == VisualDifferenceAlignmentMode::supplied_affine &&
        !valid_affine(options.supplied_alignment)) {
        return fail(OperationErrorCode::invalid_input, "Supplied affine alignment is invalid or outside supported bounds.");
    }

    VisualDifferenceReport report;
    report.metadata.reference_width = reference.width;
    report.metadata.reference_height = reference.height;
    report.metadata.comparison_width = comparison.width;
    report.metadata.comparison_height = comparison.height;
    report.metadata.alignment_mode = options.alignment_mode;
    report.metadata.total_reference_pixels = static_cast<std::size_t>(reference.width) * reference.height;
    VisualDifferenceAffineTransform applied_alignment;
    if (options.alignment_mode == VisualDifferenceAlignmentMode::supplied_affine) {
        applied_alignment = options.supplied_alignment;
        report.metadata.alignment_applied = true;
        report.metadata.alignment_review_required = true;
    } else if (options.alignment_mode == VisualDifferenceAlignmentMode::estimate_translation) {
        const auto estimate = estimate_translation(reference, comparison,
            options.maximum_translation_pixels, cancellation);
        if (estimate.cancelled || cancellation.stop_requested()) {
            return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
        }
        report.metadata.estimated_translation_x = estimate.best.x;
        report.metadata.estimated_translation_y = estimate.best.y;
        report.metadata.alignment_confidence = estimate.confidence;
        report.metadata.alignment_review_required = !estimate.best.valid || estimate.ambiguous ||
            estimate.confidence < options.minimum_alignment_confidence;
        if (estimate.best.valid && estimate.confidence >= options.minimum_alignment_confidence) {
            applied_alignment.x_offset = static_cast<double>(estimate.best.x);
            applied_alignment.y_offset = static_cast<double>(estimate.best.y);
            report.metadata.alignment_applied = true;
        }
    }
    report.metadata.applied_alignment = applied_alignment;

    std::array<std::size_t, 256U> reference_histogram{};
    std::array<std::size_t, 256U> comparison_histogram{};
    std::size_t structural_sample_count = 0U;
    for (std::uint32_t y = 0U; y < reference.height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
        for (std::uint32_t x = 0U; x < reference.width; ++x) {
            double comparison_x{};
            double comparison_y{};
            if (!map_point(applied_alignment, static_cast<double>(x), static_cast<double>(y),
                           comparison_x, comparison_y) || comparison_x < 0.0 || comparison_y < 0.0 ||
                comparison_x > static_cast<double>(comparison.width - 1U) ||
                comparison_y > static_cast<double>(comparison.height - 1U)) continue;
            std::array<std::uint8_t, 3U> sampled{};
            sample_bilinear(comparison, comparison_x, comparison_y, sampled);
            const auto reference_offset = static_cast<std::size_t>(y) * reference.row_stride +
                                          static_cast<std::size_t>(x) * 3U;
            ++reference_histogram[pixel_luminance(reference.pixels.data() + reference_offset)];
            ++comparison_histogram[pixel_luminance(sampled.data())];
            ++structural_sample_count;
        }
    }
    report.metadata.reference_foreground_threshold = otsu_threshold(reference_histogram, structural_sample_count);
    report.metadata.comparison_foreground_threshold = otsu_threshold(comparison_histogram, structural_sample_count);

    report.preview.width = reference.width;
    report.preview.height = reference.height;
    report.preview.row_stride = output_row_stride;
    report.preview.rgb24.resize(output_bytes);
    report.regions.resize(options.region_columns * options.region_rows);
    std::vector<RegionAccumulator> region_accumulators(report.regions.size());
    double difference_sum = 0.0;
    std::size_t differing_pixels = 0U;
    std::uint8_t maximum_difference = 0U;
    std::array<std::size_t, kStructuralGridAxis * kStructuralGridAxis> structure_counts{};
    std::array<std::size_t, kStructuralGridAxis * kStructuralGridAxis> reference_ink_counts{};
    std::array<std::size_t, kStructuralGridAxis * kStructuralGridAxis> comparison_ink_counts{};
    std::array<std::size_t, kStructuralProjectionBins> row_counts{};
    std::array<std::size_t, kStructuralProjectionBins> reference_row_ink{};
    std::array<std::size_t, kStructuralProjectionBins> comparison_row_ink{};
    std::array<std::size_t, kStructuralProjectionBins> column_counts{};
    std::array<std::size_t, kStructuralProjectionBins> reference_column_ink{};
    std::array<std::size_t, kStructuralProjectionBins> comparison_column_ink{};
    std::array<PerceptualWindowAccumulator, kPerceptualWindowAxis * kPerceptualWindowAxis> perceptual_windows{};
    std::size_t reference_ink_total = 0U;
    std::size_t comparison_ink_total = 0U;

    for (std::uint32_t y = 0U; y < reference.height; ++y) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
        for (std::uint32_t x = 0U; x < reference.width; ++x) {
            const auto preview_offset = static_cast<std::size_t>(y) * output_row_stride + static_cast<std::size_t>(x) * 3U;
            const auto reference_offset = static_cast<std::size_t>(y) * reference.row_stride + static_cast<std::size_t>(x) * 3U;
            double comparison_x{};
            double comparison_y{};
            if (!map_point(applied_alignment, static_cast<double>(x), static_cast<double>(y),
                           comparison_x, comparison_y) || comparison_x < 0.0 || comparison_y < 0.0 ||
                comparison_x > static_cast<double>(comparison.width - 1U) ||
                comparison_y > static_cast<double>(comparison.height - 1U)) {
                report.preview.rgb24[preview_offset] = 0U;
                report.preview.rgb24[preview_offset + 1U] = 40U;
                report.preview.rgb24[preview_offset + 2U] = 160U;
                continue;
            }
            std::array<std::uint8_t, 3U> sampled_comparison{};
            sample_bilinear(comparison, comparison_x, comparison_y, sampled_comparison);
            const double reference_luminance = pixel_luminance(reference.pixels.data() + reference_offset);
            const double comparison_luminance = pixel_luminance(sampled_comparison.data());
            const bool reference_ink = reference_luminance <
                                       report.metadata.reference_foreground_threshold;
            const bool comparison_ink = comparison_luminance <
                                        report.metadata.comparison_foreground_threshold;
            const auto structure_column = std::min(kStructuralGridAxis - 1U,
                static_cast<std::size_t>(x) * kStructuralGridAxis / reference.width);
            const auto structure_row = std::min(kStructuralGridAxis - 1U,
                static_cast<std::size_t>(y) * kStructuralGridAxis / reference.height);
            const auto structure_index = structure_row * kStructuralGridAxis + structure_column;
            ++structure_counts[structure_index];
            if (reference_ink) { ++reference_ink_counts[structure_index]; ++reference_ink_total; }
            if (comparison_ink) { ++comparison_ink_counts[structure_index]; ++comparison_ink_total; }
            const auto row_bin = std::min(kStructuralProjectionBins - 1U,
                static_cast<std::size_t>(y) * kStructuralProjectionBins / reference.height);
            ++row_counts[row_bin];
            if (reference_ink) ++reference_row_ink[row_bin];
            if (comparison_ink) ++comparison_row_ink[row_bin];
            const auto column_bin = std::min(kStructuralProjectionBins - 1U,
                static_cast<std::size_t>(x) * kStructuralProjectionBins / reference.width);
            ++column_counts[column_bin];
            if (reference_ink) ++reference_column_ink[column_bin];
            if (comparison_ink) ++comparison_column_ink[column_bin];
            const auto perceptual_column = std::min(kPerceptualWindowAxis - 1U,
                static_cast<std::size_t>(x) * kPerceptualWindowAxis / reference.width);
            const auto perceptual_row = std::min(kPerceptualWindowAxis - 1U,
                static_cast<std::size_t>(y) * kPerceptualWindowAxis / reference.height);
            auto& perceptual = perceptual_windows[perceptual_row * kPerceptualWindowAxis + perceptual_column];
            ++perceptual.pixels;
            perceptual.reference_sum += reference_luminance;
            perceptual.comparison_sum += comparison_luminance;
            perceptual.reference_square_sum += reference_luminance * reference_luminance;
            perceptual.comparison_square_sum += comparison_luminance * comparison_luminance;
            perceptual.product_sum += reference_luminance * comparison_luminance;
            const auto difference = pixel_difference(reference.pixels.data() + reference_offset,
                                                     sampled_comparison);
            const bool changed = difference > options.pixel_difference_threshold;
            difference_sum += difference;
            maximum_difference = std::max(maximum_difference, difference);
            if (changed) ++differing_pixels;
            ++report.metadata.compared_pixels;

            const auto region_column = std::min(options.region_columns - 1U,
                static_cast<std::size_t>(x) * options.region_columns / reference.width);
            const auto region_row = std::min(options.region_rows - 1U,
                static_cast<std::size_t>(y) * options.region_rows / reference.height);
            auto& region = region_accumulators[region_row * options.region_columns + region_column];
            ++region.pixels;
            region.difference_sum += difference;
            region.maximum = std::max(region.maximum, difference);
            if (changed) ++region.differing_pixels;

            if (options.preview_mode == VisualDifferencePreviewMode::overlay) {
                for (std::size_t channel = 0U; channel < 3U; ++channel) {
                    const double blended = static_cast<double>(reference.pixels[reference_offset + channel]) *
                                               (1.0 - options.overlay_comparison_opacity) +
                                           static_cast<double>(sampled_comparison[channel]) *
                                               options.overlay_comparison_opacity;
                    report.preview.rgb24[preview_offset + channel] = static_cast<std::uint8_t>(
                        std::clamp(std::lround(blended), 0L, 255L));
                }
            } else if (changed) {
                report.preview.rgb24[preview_offset] = static_cast<std::uint8_t>(128U + difference / 2U);
                report.preview.rgb24[preview_offset + 1U] = static_cast<std::uint8_t>(difference / 8U);
                report.preview.rgb24[preview_offset + 2U] = 0U;
            } else {
                report.preview.rgb24[preview_offset] = difference;
                report.preview.rgb24[preview_offset + 1U] = difference;
                report.preview.rgb24[preview_offset + 2U] = difference;
            }
        }
    }

    report.metadata.uncovered_pixels = report.metadata.total_reference_pixels - report.metadata.compared_pixels;
    if (report.metadata.total_reference_pixels > 0U) {
        report.metadata.comparison_coverage_fraction = static_cast<double>(report.metadata.compared_pixels) /
                                                       static_cast<double>(report.metadata.total_reference_pixels);
    }
    if (report.metadata.compared_pixels > 0U) {
        const double divisor = static_cast<double>(report.metadata.compared_pixels);
        report.metadata.mean_absolute_difference = difference_sum / divisor;
        report.metadata.differing_pixel_fraction = static_cast<double>(differing_pixels) / divisor;
    }
    report.metadata.maximum_absolute_difference = maximum_difference;
    report.metadata.structural_compared_pixels = report.metadata.compared_pixels;
    report.metadata.structural_comparison_performed = report.metadata.compared_pixels > 0U;
    if (report.metadata.compared_pixels > 0U) {
        const double structural_divisor = static_cast<double>(report.metadata.compared_pixels);
        report.metadata.reference_foreground_fraction = static_cast<double>(reference_ink_total) / structural_divisor;
        report.metadata.comparison_foreground_fraction = static_cast<double>(comparison_ink_total) / structural_divisor;
        report.metadata.foreground_fraction_absolute_difference = std::abs(
            report.metadata.reference_foreground_fraction - report.metadata.comparison_foreground_fraction);
    }
    double grid_difference_sum = 0.0;
    std::size_t populated_grid_cells = 0U;
    for (std::size_t index = 0U; index < structure_counts.size(); ++index) {
        if (structure_counts[index] == 0U) continue;
        const double divisor = static_cast<double>(structure_counts[index]);
        grid_difference_sum += std::abs(static_cast<double>(reference_ink_counts[index]) / divisor -
                                        static_cast<double>(comparison_ink_counts[index]) / divisor);
        ++populated_grid_cells;
    }
    report.metadata.occupancy_grid_similarity = populated_grid_cells == 0U ? 0.0 :
        std::clamp(1.0 - grid_difference_sum / static_cast<double>(populated_grid_cells), 0.0, 1.0);
    constexpr double ssim_c1 = (0.01 * 255.0) * (0.01 * 255.0);
    constexpr double ssim_c2 = (0.03 * 255.0) * (0.03 * 255.0);
    double ssim_similarity_sum = 0.0;
    std::size_t ssim_windows = 0U;
    for (const auto& window : perceptual_windows) {
        if (window.pixels == 0U) continue;
        const double divisor = static_cast<double>(window.pixels);
        const double reference_mean = window.reference_sum / divisor;
        const double comparison_mean = window.comparison_sum / divisor;
        const double reference_variance = std::max(0.0, window.reference_square_sum / divisor -
                                                        reference_mean * reference_mean);
        const double comparison_variance = std::max(0.0, window.comparison_square_sum / divisor -
                                                         comparison_mean * comparison_mean);
        const double covariance = window.product_sum / divisor - reference_mean * comparison_mean;
        const double numerator = (2.0 * reference_mean * comparison_mean + ssim_c1) *
                                 (2.0 * covariance + ssim_c2);
        const double denominator = (reference_mean * reference_mean + comparison_mean * comparison_mean + ssim_c1) *
                                   (reference_variance + comparison_variance + ssim_c2);
        const double ssim = denominator > 0.0 ? std::clamp(numerator / denominator, -1.0, 1.0) : 0.0;
        ssim_similarity_sum += (ssim + 1.0) * 0.5;
        ++ssim_windows;
    }
    report.metadata.luminance_ssim_similarity = ssim_windows == 0U ? 0.0 :
        ssim_similarity_sum / static_cast<double>(ssim_windows);
    report.metadata.luminance_ssim_difference = 1.0 - report.metadata.luminance_ssim_similarity;
    std::array<double, kStructuralProjectionBins> reference_row_profile{};
    std::array<double, kStructuralProjectionBins> comparison_row_profile{};
    std::array<double, kStructuralProjectionBins> reference_column_profile{};
    std::array<double, kStructuralProjectionBins> comparison_column_profile{};
    for (std::size_t index = 0U; index < kStructuralProjectionBins; ++index) {
        if (row_counts[index] != 0U) {
            const double divisor = static_cast<double>(row_counts[index]);
            reference_row_profile[index] = static_cast<double>(reference_row_ink[index]) / divisor;
            comparison_row_profile[index] = static_cast<double>(comparison_row_ink[index]) / divisor;
        }
        if (column_counts[index] != 0U) {
            const double divisor = static_cast<double>(column_counts[index]);
            reference_column_profile[index] = static_cast<double>(reference_column_ink[index]) / divisor;
            comparison_column_profile[index] = static_cast<double>(comparison_column_ink[index]) / divisor;
        }
    }
    report.metadata.row_projection_similarity = mean_absolute_profile_difference(
        reference_row_profile, comparison_row_profile, row_counts);
    report.metadata.column_projection_similarity = mean_absolute_profile_difference(
        reference_column_profile, comparison_column_profile, column_counts);

    const auto& text_evidence = options.text_evidence;
    auto& text_metrics = report.metadata.text_metrics;
    text_metrics.reference_evidence_available = text_evidence.reference_available;
    text_metrics.comparison_evidence_available = text_evidence.comparison_available;
    text_metrics.evidence_available = text_evidence.reference_available && text_evidence.comparison_available;
    if (text_metrics.evidence_available) {
        std::vector<std::string> reference_lines;
        std::vector<std::string> comparison_lines;
        reference_lines.reserve(text_evidence.reference_lines.size());
        comparison_lines.reserve(text_evidence.comparison_lines.size());
        for (const auto line : text_evidence.reference_lines) reference_lines.push_back(normalize_text_line(line));
        for (const auto line : text_evidence.comparison_lines) comparison_lines.push_back(normalize_text_line(line));
        text_metrics.reference_line_count = reference_lines.size();
        text_metrics.comparison_line_count = comparison_lines.size();
        std::unordered_map<std::string, std::uint32_t> line_ids;
        line_ids.reserve(reference_lines.size() + comparison_lines.size());
        std::uint32_t next_line_id = 1U;
        const auto intern_lines = [&line_ids, &next_line_id, &cancellation](
            const std::vector<std::string>& lines, std::vector<std::uint32_t>& ids) {
            ids.reserve(lines.size());
            for (std::size_t index = 0U; index < lines.size(); ++index) {
                if ((index & 0x3FU) == 0U && cancellation.stop_requested()) return false;
                auto found = line_ids.find(lines[index]);
                if (found == line_ids.end()) {
                    found = line_ids.emplace(lines[index], next_line_id++).first;
                }
                ids.push_back(found->second);
            }
            return true;
        };
        std::vector<std::uint32_t> reference_line_ids;
        std::vector<std::uint32_t> comparison_line_ids;
        if (!intern_lines(reference_lines, reference_line_ids) ||
            !intern_lines(comparison_lines, comparison_line_ids))
            return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
        std::vector<std::uint16_t> lcs(comparison_lines.size() + 1U, 0U);
        for (std::size_t reference_index = 1U; reference_index <= reference_lines.size(); ++reference_index) {
            if (cancellation.stop_requested())
                return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
            std::uint16_t diagonal = 0U;
            for (std::size_t comparison_index = 1U; comparison_index <= comparison_lines.size(); ++comparison_index) {
                const auto previous_row_value = lcs[comparison_index];
                if (reference_line_ids[reference_index - 1U] == comparison_line_ids[comparison_index - 1U]) {
                    lcs[comparison_index] = static_cast<std::uint16_t>(diagonal + 1U);
                } else {
                    lcs[comparison_index] = std::max(lcs[comparison_index], lcs[comparison_index - 1U]);
                }
                diagonal = previous_row_value;
                if ((comparison_index & 0xFFU) == 0U && cancellation.stop_requested())
                    return fail(OperationErrorCode::cancelled, "Visual comparison was cancelled.");
            }
        }
        text_metrics.matched_line_count = lcs.back();
        text_metrics.removed_line_count = text_metrics.reference_line_count - text_metrics.matched_line_count;
        text_metrics.added_line_count = text_metrics.comparison_line_count - text_metrics.matched_line_count;
        const auto longest = std::max(text_metrics.reference_line_count, text_metrics.comparison_line_count);
        text_metrics.matching_line_fraction = longest == 0U ? 1.0 :
            static_cast<double>(text_metrics.matched_line_count) / static_cast<double>(longest);
        text_metrics.exact_text_match = text_metrics.reference_line_count == text_metrics.comparison_line_count &&
            text_metrics.matched_line_count == text_metrics.reference_line_count;
    }
    for (std::size_t row = 0U; row < options.region_rows; ++row) {
        for (std::size_t column = 0U; column < options.region_columns; ++column) {
            const auto index = row * options.region_columns + column;
            const auto& values = region_accumulators[index];
            auto& metric = report.regions[index];
            metric.column = column;
            metric.row = row;
            metric.compared_pixels = values.pixels;
            metric.maximum_absolute_difference = values.maximum;
            if (values.pixels > 0U) {
                metric.mean_absolute_difference = values.difference_sum / static_cast<double>(values.pixels);
                metric.differing_pixel_fraction = static_cast<double>(values.differing_pixels) /
                                                  static_cast<double>(values.pixels);
            }
        }
    }
    return report;
}

OperationResult<VisualDifferencePreviewExportResult>
write_visual_difference_preview_ppm(const std::filesystem::path& destination,
                                    const VisualDifferencePreview& preview,
                                    std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return fail(OperationErrorCode::cancelled, "Preview export was cancelled before it started.");
    std::size_t output_bytes{};
    std::string header;
    if (destination.empty() || destination.filename().empty() ||
        !valid_preview(preview, output_bytes, header)) {
        return fail(OperationErrorCode::invalid_input, "Preview geometry or output destination is outside supported bounds.");
    }
    const auto row_bytes = static_cast<std::size_t>(preview.width) * 3U;
    std::string header_verification(header.size(), '\0');
    std::vector<char> row_verification(row_bytes);
#if defined(_WIN32)
    if (!windows_local_destination(destination))
        return fail(OperationErrorCode::unsupported, "Network and non-local preview destinations are not accepted.");
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return fail(code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? OperationErrorCode::invalid_input : OperationErrorCode::io_error,
            code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                ? "The preview destination already exists; existing files are never replaced."
                : "The preview destination could not be created.");
    }
    bool success = write_handle(file, header.data(), header.size(), cancellation);
    for (std::uint32_t row = 0U; success && row < preview.height; ++row) {
        const auto offset = static_cast<std::size_t>(row) * preview.row_stride;
        success = write_handle(file, reinterpret_cast<const char*>(preview.rgb24.data() + offset),
                               row_bytes, cancellation);
    }
    LARGE_INTEGER written_size{};
    if (success && FlushFileBuffers(file) && GetFileSizeEx(file, &written_size) != 0 &&
        written_size.QuadPart >= 0 && static_cast<unsigned long long>(written_size.QuadPart) == output_bytes &&
        SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN)) {
        success = read_handle(file, header_verification.data(), header_verification.size(), cancellation) &&
                  header_verification == header;
        for (std::uint32_t row = 0U; success && row < preview.height; ++row) {
            const auto offset = static_cast<std::size_t>(row) * preview.row_stride;
            success = read_handle(file, row_verification.data(), row_verification.size(), cancellation) &&
                std::memcmp(row_verification.data(), preview.rgb24.data() + offset, row_bytes) == 0;
        }
    } else {
        success = false;
    }
    const bool cancelled = cancellation.stop_requested();
    CloseHandle(file);
    if (!success) {
        const bool removed = DeleteFileW(destination.c_str()) != 0;
        if (cancelled) return fail(OperationErrorCode::cancelled,
            removed ? "Preview export was cancelled and the incomplete file was removed."
                    : "Preview export was cancelled; cleanup of the incomplete file failed.");
        return fail(OperationErrorCode::io_error,
            removed ? "The preview could not be read back and verified; the incomplete file was removed."
                    : "The preview could not be verified and cleanup of the incomplete file failed.");
    }
#else
    std::error_code filesystem_error;
    const auto requested_parent = destination.parent_path().empty()
        ? std::filesystem::current_path(filesystem_error) : destination.parent_path();
    if (filesystem_error) return fail(OperationErrorCode::io_error, "The preview directory could not be resolved.");
    const auto parent = std::filesystem::canonical(requested_parent, filesystem_error);
    if (filesystem_error || parent.empty())
        return fail(OperationErrorCode::io_error, "The preview directory could not be resolved.");
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) return fail(OperationErrorCode::io_error, "The preview directory could not be opened safely.");
    const auto filename = destination.filename().string();
    if (filename.empty() || filename == "." || filename == "..") {
        ::close(directory);
        return fail(OperationErrorCode::invalid_input, "Choose a preview file name.");
    }
    const int file = ::openat(directory, filename.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) {
        const int open_error = errno;
        ::close(directory);
        return fail(open_error == EEXIST ? OperationErrorCode::invalid_input : OperationErrorCode::io_error,
            open_error == EEXIST ? "The preview destination already exists; existing files are never replaced."
                                 : "The preview destination could not be created safely.");
    }
    bool success = write_descriptor(file, header.data(), header.size(), cancellation);
    for (std::uint32_t row = 0U; success && row < preview.height; ++row) {
        const auto offset = static_cast<std::size_t>(row) * preview.row_stride;
        success = write_descriptor(file, reinterpret_cast<const char*>(preview.rgb24.data() + offset),
                                   row_bytes, cancellation);
    }
    struct stat written_status{};
    if (success && ::fsync(file) == 0 && ::fstat(file, &written_status) == 0 &&
        written_status.st_size >= 0 && static_cast<unsigned long long>(written_status.st_size) == output_bytes &&
        ::lseek(file, 0, SEEK_SET) >= 0) {
        success = read_descriptor(file, header_verification.data(), header_verification.size(), cancellation) &&
                  header_verification == header;
        for (std::uint32_t row = 0U; success && row < preview.height; ++row) {
            const auto offset = static_cast<std::size_t>(row) * preview.row_stride;
            success = read_descriptor(file, row_verification.data(), row_verification.size(), cancellation) &&
                std::memcmp(row_verification.data(), preview.rgb24.data() + offset, row_bytes) == 0;
        }
    } else {
        success = false;
    }
    const bool cancelled = cancellation.stop_requested();
    if (success && ::fsync(directory) != 0) success = false;
    ::close(file);
    if (!success) {
        const bool removed = ::unlinkat(directory, filename.c_str(), 0) == 0;
        ::close(directory);
        if (cancelled) return fail(OperationErrorCode::cancelled,
            removed ? "Preview export was cancelled and the incomplete file was removed."
                    : "Preview export was cancelled; cleanup of the incomplete file failed.");
        return fail(OperationErrorCode::io_error,
            removed ? "The preview could not be read back and verified; the incomplete file was removed."
                    : "The preview could not be verified and cleanup of the incomplete file failed.");
    }
    ::close(directory);
#endif
    return VisualDifferencePreviewExportResult{output_bytes, true};
}

std::string_view to_string(VisualDifferenceAlignmentMode mode) noexcept {
    switch (mode) {
    case VisualDifferenceAlignmentMode::identity: return "identity";
    case VisualDifferenceAlignmentMode::estimate_translation: return "estimate_translation";
    case VisualDifferenceAlignmentMode::supplied_affine: return "supplied_affine";
    }
    return "unknown";
}

std::string_view to_string(VisualDifferencePreviewMode mode) noexcept {
    switch (mode) {
    case VisualDifferencePreviewMode::difference_heatmap: return "difference_heatmap";
    case VisualDifferencePreviewMode::overlay: return "overlay";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
