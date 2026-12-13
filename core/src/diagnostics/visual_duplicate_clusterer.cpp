// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/visual_duplicate_clusterer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kBytesPerPixel = 3U;
constexpr std::size_t kHashWidth = 9U;
constexpr std::size_t kHashHeight = 8U;
constexpr std::size_t kHashSampleCount = kHashWidth * kHashHeight;
constexpr std::int64_t kFixedOne = 65'536;
constexpr std::int64_t kFixedHalf = 32'768;
constexpr std::array<std::uint32_t, 3U> kCropScalesQ16{65'536U, 58'982U, 52'429U};

struct Rotation {
    std::int8_t degrees;
    std::int32_t cosine_q16;
    std::int32_t sine_q16;
};

// Fixed-point constants keep rotation sampling deterministic across platforms.
constexpr std::array<Rotation, 5U> kRotations{{
    {0, 65'536, 0},
    {-2, 65'496, -2'287},
    {2, 65'496, 2'287},
    {-4, 65'376, -4'572},
    {4, 65'376, 4'572},
}};

[[nodiscard]] OperationError make_error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index]);
        if (lead <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t count = 0U;
        std::uint32_t code_point = 0U;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            count = 2U;
            code_point = static_cast<std::uint32_t>(lead & 0x1fU);
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            count = 3U;
            code_point = static_cast<std::uint32_t>(lead & 0x0fU);
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            count = 4U;
            code_point = static_cast<std::uint32_t>(lead & 0x07U);
        } else {
            return false;
        }
        if (count > value.size() - index) return false;
        for (std::size_t offset = 1U; offset < count; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(continuation & 0x3fU);
        }
        if ((count == 3U && code_point < 0x800U) || (count == 4U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU) {
            return false;
        }
        index += count;
    }
    return true;
}

[[nodiscard]] bool valid_options(const VisualDuplicateOptions& options) noexcept {
    return options.maximum_images > 0U && options.maximum_images <= kVisualDuplicateHardMaximumImages &&
           options.maximum_pixels_per_image > 0U &&
           options.maximum_pixels_per_image <= kVisualDuplicateHardMaximumPixelsPerImage &&
           options.maximum_total_pixels > 0U &&
           options.maximum_total_pixels <= kVisualDuplicateHardMaximumTotalPixels &&
           options.maximum_source_reference_bytes > 0U &&
           options.maximum_source_reference_bytes <= kVisualDuplicateHardMaximumReferenceBytes &&
           options.likely_hamming_distance <= 64U && options.uncertainty_margin <= 64U &&
           static_cast<unsigned>(options.likely_hamming_distance) +
                   static_cast<unsigned>(options.uncertainty_margin) <= 64U &&
           options.maximum_pair_comparisons > 0U &&
           options.maximum_pair_comparisons <= kVisualDuplicateHardMaximumPairComparisons &&
           options.maximum_candidate_pairs > 0U &&
           options.maximum_candidate_pairs <= kVisualDuplicateHardMaximumCandidatePairs;
}

struct RasterLayout {
    std::size_t row_stride{};
    std::size_t pixel_count{};
};

[[nodiscard]] std::optional<OperationError> validate_raster(const VisualDuplicateRaster& image,
                                                             const VisualDuplicateOptions& options,
                                                             RasterLayout& layout) {
    if (image.source_reference.empty() ||
        image.source_reference.size() > options.maximum_source_reference_bytes ||
        !valid_utf8(image.source_reference)) {
        return make_error(OperationErrorCode::invalid_input,
                          "A source reference is empty, invalid UTF-8, or exceeds its byte limit.");
    }
    if (image.width == 0U || image.height == 0U ||
        image.width > kVisualDuplicateHardMaximumDimension ||
        image.height > kVisualDuplicateHardMaximumDimension ||
        static_cast<std::size_t>(image.width) >
            kVisualDuplicateHardMaximumPixelsPerImage / image.height ||
        static_cast<std::size_t>(image.width) > options.maximum_pixels_per_image / image.height) {
        return make_error(OperationErrorCode::invalid_input,
                          "An RGB24 raster is empty or exceeds the configured dimensions or pixel limit.");
    }
    layout.pixel_count = static_cast<std::size_t>(image.width) * image.height;
    const auto minimum_stride = static_cast<std::size_t>(image.width) * kBytesPerPixel;
    layout.row_stride = image.row_stride == 0U ? minimum_stride : image.row_stride;
    if (layout.row_stride < minimum_stride ||
        layout.row_stride > kVisualDuplicateHardMaximumImageBytes ||
        minimum_stride > kVisualDuplicateHardMaximumImageBytes ||
        static_cast<std::size_t>(image.height - 1U) >
            (kVisualDuplicateHardMaximumImageBytes - minimum_stride) / layout.row_stride) {
        return make_error(OperationErrorCode::invalid_input,
                          "An RGB24 raster stride is inconsistent or exceeds the image byte limit.");
    }
    const auto required_bytes =
        static_cast<std::size_t>(image.height - 1U) * layout.row_stride + minimum_stride;
    if (required_bytes > kVisualDuplicateHardMaximumImageBytes ||
        image.rgb24.size() < required_bytes ||
        image.rgb24.size() > kVisualDuplicateHardMaximumImageBytes) {
        return make_error(OperationErrorCode::invalid_input,
                          "An RGB24 buffer does not cover its raster or exceeds the image byte limit.");
    }
    return std::nullopt;
}

[[nodiscard]] std::uint8_t pixel_luminance(const VisualDuplicateRaster& image,
                                           std::size_t row_stride,
                                           std::uint32_t x, std::uint32_t y) noexcept {
    const auto offset = static_cast<std::size_t>(y) * row_stride +
                        static_cast<std::size_t>(x) * kBytesPerPixel;
    const auto* pixel = image.rgb24.data() + offset;
    return static_cast<std::uint8_t>((77U * pixel[0] + 150U * pixel[1] +
                                      29U * pixel[2] + 128U) >> 8U);
}

[[nodiscard]] std::uint8_t bilinear_luminance(const VisualDuplicateRaster& image,
                                              std::size_t row_stride,
                                              std::uint64_t x_q16,
                                              std::uint64_t y_q16) noexcept {
    const auto x0 = static_cast<std::uint32_t>(x_q16 >> 16U);
    const auto y0 = static_cast<std::uint32_t>(y_q16 >> 16U);
    const auto x1 = std::min(image.width - 1U, x0 + 1U);
    const auto y1 = std::min(image.height - 1U, y0 + 1U);
    const auto x_fraction = x_q16 & 0xffffU;
    const auto y_fraction = y_q16 & 0xffffU;
    const std::uint64_t top =
        static_cast<std::uint64_t>(pixel_luminance(image, row_stride, x0, y0)) * (65'536U - x_fraction) +
        static_cast<std::uint64_t>(pixel_luminance(image, row_stride, x1, y0)) * x_fraction;
    const std::uint64_t bottom =
        static_cast<std::uint64_t>(pixel_luminance(image, row_stride, x0, y1)) * (65'536U - x_fraction) +
        static_cast<std::uint64_t>(pixel_luminance(image, row_stride, x1, y1)) * x_fraction;
    const auto value = top * (65'536U - y_fraction) + bottom * y_fraction;
    return static_cast<std::uint8_t>((value + (std::uint64_t{1U} << 31U)) >> 32U);
}

[[nodiscard]] std::uint64_t normalized_to_source_q16(std::int64_t coordinate_q16,
                                                      std::uint32_t extent,
                                                      std::uint32_t crop_scale_q16) noexcept {
    coordinate_q16 = std::clamp(coordinate_q16, std::int64_t{0}, kFixedOne);
    const auto crop_offset_q16 = (65'536U - crop_scale_q16) / 2U;
    const auto crop_coordinate_q16 = static_cast<std::uint64_t>(crop_offset_q16) +
        ((static_cast<std::uint64_t>(coordinate_q16) * crop_scale_q16 + 32'768U) >> 16U);
    return (crop_coordinate_q16 * (extent - 1U) + 32'768U) >> 16U;
}

[[nodiscard]] std::array<std::uint8_t, kHashSampleCount>
sample_hash_grid(const VisualDuplicateRaster& image, std::size_t row_stride,
                 std::size_t crop_index, const Rotation& rotation) noexcept {
    std::array<std::uint8_t, kHashSampleCount> samples{};
    const auto crop_scale_q16 = kCropScalesQ16[crop_index];
    for (std::size_t row = 0U; row < kHashHeight; ++row) {
        for (std::size_t column = 0U; column < kHashWidth; ++column) {
            const auto x_centered =
                static_cast<std::int64_t>(((2U * column + 1U) * 65'536U) / (2U * kHashWidth)) -
                kFixedHalf;
            const auto y_centered =
                static_cast<std::int64_t>(((2U * row + 1U) * 65'536U) / (2U * kHashHeight)) -
                kFixedHalf;
            const auto rotated_x =
                (x_centered * rotation.cosine_q16 - y_centered * rotation.sine_q16) / kFixedOne;
            const auto rotated_y =
                (x_centered * rotation.sine_q16 + y_centered * rotation.cosine_q16) / kFixedOne;
            const auto normalized_x_q16 = kFixedHalf + rotated_x;
            const auto normalized_y_q16 = kFixedHalf + rotated_y;
            const auto source_x_q16 =
                normalized_to_source_q16(normalized_x_q16, image.width, crop_scale_q16);
            const auto source_y_q16 =
                normalized_to_source_q16(normalized_y_q16, image.height, crop_scale_q16);
            samples[row * kHashWidth + column] =
                bilinear_luminance(image, row_stride, source_x_q16, source_y_q16);
        }
    }
    return samples;
}

[[nodiscard]] std::uint64_t difference_hash(
    const std::array<std::uint8_t, kHashSampleCount>& samples) noexcept {
    std::uint64_t hash = 0U;
    for (std::size_t row = 0U; row < kHashHeight; ++row) {
        for (std::size_t column = 0U; column + 1U < kHashWidth; ++column) {
            const auto bit = row * (kHashWidth - 1U) + column;
            if (samples[row * kHashWidth + column] > samples[row * kHashWidth + column + 1U])
                hash |= std::uint64_t{1U} << bit;
        }
    }
    return hash;
}

[[nodiscard]] double standard_deviation(
    const std::array<std::uint8_t, kHashSampleCount>& samples) noexcept {
    std::uint64_t sum = 0U;
    std::uint64_t sum_squares = 0U;
    for (const auto sample : samples) {
        sum += sample;
        sum_squares += static_cast<std::uint64_t>(sample) * sample;
    }
    constexpr std::uint64_t count = kHashSampleCount;
    const auto variance_numerator = sum_squares * count - sum * sum;
    const double denominator = static_cast<double>(count);
    return std::sqrt(static_cast<double>(variance_numerator)) / denominator;
}

[[nodiscard]] bool is_low_detail(const std::array<std::uint8_t, kHashSampleCount>& samples,
                                 std::uint8_t threshold) noexcept {
    std::uint64_t sum = 0U;
    std::uint64_t sum_squares = 0U;
    for (const auto sample : samples) {
        sum += sample;
        sum_squares += static_cast<std::uint64_t>(sample) * sample;
    }
    constexpr std::uint64_t count = kHashSampleCount;
    const auto variance_numerator = sum_squares * count - sum * sum;
    const auto threshold_scaled = static_cast<std::uint64_t>(threshold) * count;
    return variance_numerator < threshold_scaled * threshold_scaled;
}

[[nodiscard]] bool create_record(const VisualDuplicateRaster& source, const RasterLayout& layout,
                                 const VisualDuplicateOptions& options,
                                 std::stop_token cancellation,
                                 VisualDuplicateImageRecord& record) {
    record.source_reference = std::string(source.source_reference);
    record.width = source.width;
    record.height = source.height;
    for (std::size_t crop = 0U; crop < kCropScalesQ16.size(); ++crop) {
        for (std::size_t rotation_index = 0U; rotation_index < kRotations.size(); ++rotation_index) {
            if (cancellation.stop_requested()) return false;
            const auto samples = sample_hash_grid(source, layout.row_stride, crop,
                                                  kRotations[rotation_index]);
            const auto variant_index = crop * kRotations.size() + rotation_index;
            const auto crop_mode = static_cast<VisualDuplicateCropWindow>(crop);
            record.fingerprints[variant_index] =
                VisualDuplicateFingerprint{difference_hash(samples), crop_mode,
                                           kRotations[rotation_index].degrees};
            if (variant_index == 0U) {
                record.luminance_standard_deviation = standard_deviation(samples);
                record.low_detail = is_low_detail(samples, options.low_detail_standard_deviation);
            }
        }
    }
    return true;
}

struct BestDistance {
    std::uint8_t distance{65U};
    VisualDuplicateFingerprint left;
    VisualDuplicateFingerprint right;
};

[[nodiscard]] BestDistance compare_fingerprints(const VisualDuplicateImageRecord& left,
                                                 const VisualDuplicateImageRecord& right) noexcept {
    BestDistance best;
    for (const auto& left_fingerprint : left.fingerprints) {
        for (const auto& right_fingerprint : right.fingerprints) {
            const auto distance = static_cast<std::uint8_t>(
                std::popcount(left_fingerprint.bits ^ right_fingerprint.bits));
            if (distance < best.distance) {
                best = BestDistance{distance, left_fingerprint, right_fingerprint};
            }
        }
    }
    return best;
}

std::size_t find_root(std::vector<std::size_t>& parents, std::size_t node) noexcept {
    while (parents[node] != node) {
        parents[node] = parents[parents[node]];
        node = parents[node];
    }
    return node;
}

void join_roots(std::vector<std::size_t>& parents, std::size_t left, std::size_t right) noexcept {
    left = find_root(parents, left);
    right = find_root(parents, right);
    if (left == right) return;
    const auto lower = std::min(left, right);
    const auto higher = std::max(left, right);
    parents[higher] = lower;
}

void build_clusters(VisualDuplicateReport& report) {
    std::vector<std::size_t> parents(report.images.size());
    std::vector<bool> linked_by_likely_pair(report.images.size(), false);
    std::iota(parents.begin(), parents.end(), 0U);
    for (const auto& pair : report.candidate_pairs) {
        if (pair.classification == VisualDuplicateClassification::likely_match) {
            linked_by_likely_pair[pair.left_image_index] = true;
            linked_by_likely_pair[pair.right_image_index] = true;
            join_roots(parents, pair.left_image_index, pair.right_image_index);
        }
    }

    std::vector<std::size_t> group_for_root(report.images.size(), report.images.size());
    for (std::size_t image = 0U; image < report.images.size(); ++image) {
        if (!linked_by_likely_pair[image]) continue;
        const auto root = find_root(parents, image);
        auto& group_index = group_for_root[root];
        if (group_index == report.images.size()) {
            group_index = report.clusters.size();
            report.clusters.emplace_back();
        }
        auto& group = report.clusters[group_index];
        group.image_indexes.push_back(image);
        group.contains_low_detail_image = group.contains_low_detail_image || report.images[image].low_detail;
    }
    for (std::size_t pair_index = 0U; pair_index < report.candidate_pairs.size(); ++pair_index) {
        const auto& pair = report.candidate_pairs[pair_index];
        if (pair.classification != VisualDuplicateClassification::likely_match) continue;
        const auto root = find_root(parents, pair.left_image_index);
        const auto group_index = group_for_root[root];
        if (group_index < report.clusters.size())
            report.clusters[group_index].likely_pair_indexes.push_back(pair_index);
    }
}

} // namespace

OperationResult<VisualDuplicateReport>
cluster_visual_duplicates(std::span<const VisualDuplicateRaster> images,
                          const VisualDuplicateOptions& options,
                          std::stop_token cancellation) {
    if (!valid_options(options))
        return make_error(OperationErrorCode::invalid_input,
                          "Visual duplicate options exceed supported limits.");
    if (images.size() > options.maximum_images)
        return make_error(OperationErrorCode::invalid_input,
                          "The number of RGB24 images exceeds the configured image limit.");
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");

    VisualDuplicateReport report;
    report.likely_hamming_distance = options.likely_hamming_distance;
    report.uncertainty_margin = options.uncertainty_margin;
    report.low_detail_standard_deviation = options.low_detail_standard_deviation;
    report.images.reserve(images.size());

    std::vector<RasterLayout> layouts;
    layouts.reserve(images.size());
    std::vector<std::string_view> references;
    references.reserve(images.size());
    std::size_t total_pixels = 0U;
    for (std::size_t index = 0U; index < images.size(); ++index) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");
        RasterLayout layout;
        if (auto invalid = validate_raster(images[index], options, layout); invalid.has_value()) return *invalid;
        if (layout.pixel_count > options.maximum_total_pixels - total_pixels)
            return make_error(OperationErrorCode::invalid_input,
                              "The total RGB24 pixel count exceeds the configured analysis limit.");
        total_pixels += layout.pixel_count;
        references.push_back(images[index].source_reference);
        layouts.push_back(layout);
    }
    std::sort(references.begin(), references.end());
    if (std::adjacent_find(references.begin(), references.end()) != references.end())
        return make_error(OperationErrorCode::invalid_input,
                          "Source references must be unique within one analysis request.");

    for (std::size_t index = 0U; index < images.size(); ++index) {
        if (cancellation.stop_requested())
            return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");
        VisualDuplicateImageRecord record;
        if (!create_record(images[index], layouts[index], options, cancellation, record))
            return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");
        report.images.push_back(std::move(record));
    }

    const auto upper_distance = static_cast<unsigned>(options.likely_hamming_distance) +
                                static_cast<unsigned>(options.uncertainty_margin);
    bool stop_pair_scan = false;
    for (std::size_t left = 0U; left < report.images.size() && !stop_pair_scan; ++left) {
        for (std::size_t right = left + 1U; right < report.images.size(); ++right) {
            if (cancellation.stop_requested())
                return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");
            if (report.pair_comparisons >= options.maximum_pair_comparisons) {
                report.pair_comparisons_truncated = true;
                stop_pair_scan = true;
                break;
            }
            ++report.pair_comparisons;
            const auto best = compare_fingerprints(report.images[left], report.images[right]);
            if (best.distance > upper_distance) continue;
            if (report.candidate_pairs.size() >= options.maximum_candidate_pairs) {
                report.candidate_pairs_truncated = true;
                stop_pair_scan = true;
                break;
            }
            const bool likely = best.distance <= options.likely_hamming_distance &&
                                !report.images[left].low_detail && !report.images[right].low_detail;
            const auto classification = likely ? VisualDuplicateClassification::likely_match
                                               : VisualDuplicateClassification::uncertain_match;
            const double similarity =
                1.0 - static_cast<double>(best.distance) / 64.0;
            report.candidate_pairs.push_back(VisualDuplicatePair{
                left, right, best.distance, similarity, classification,
                best.left.crop_window, best.right.crop_window,
                best.left.rotation_degrees, best.right.rotation_degrees});
            if (likely) ++report.likely_pair_count;
            else ++report.uncertain_pair_count;
        }
    }
    report.clusters_may_be_incomplete =
        report.pair_comparisons_truncated || report.candidate_pairs_truncated;
    build_clusters(report);
    if (cancellation.stop_requested())
        return make_error(OperationErrorCode::cancelled, "Visual duplicate analysis was cancelled.");
    return report;
}

std::string_view to_string(VisualDuplicateCropWindow window) noexcept {
    switch (window) {
    case VisualDuplicateCropWindow::full_frame: return "full_frame";
    case VisualDuplicateCropWindow::centered_90_percent: return "centered_90_percent";
    case VisualDuplicateCropWindow::centered_80_percent: return "centered_80_percent";
    }
    return "unknown";
}

std::string_view to_string(VisualDuplicateClassification classification) noexcept {
    switch (classification) {
    case VisualDuplicateClassification::likely_match: return "likely_match";
    case VisualDuplicateClassification::uncertain_match: return "uncertain_match";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
