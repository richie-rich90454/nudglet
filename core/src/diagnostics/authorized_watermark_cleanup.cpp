// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/authorized_watermark_cleanup.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <new>
#include <string>
#include <utility>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kChannels = 3U;
constexpr std::size_t kPreviewChannels = 4U;
constexpr std::size_t kCancellationStride = 64U << 10U;
constexpr std::size_t kTextureCandidateLimit = 16U;
constexpr std::uint32_t kPreviewMargin = 8U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Visible watermark cleanup was cancelled."};
}

[[nodiscard]] bool valid_method(AuthorizedWatermarkCleanupMethod method) noexcept {
    switch (method) {
    case AuthorizedWatermarkCleanupMethod::frontier_inpaint:
    case AuthorizedWatermarkCleanupMethod::texture_exemplar:
    case AuthorizedWatermarkCleanupMethod::harmonic_diffusion:
        return true;
    }
    return false;
}

[[nodiscard]] bool checked_multiply(std::uint64_t left, std::uint64_t right,
                                    std::uint64_t& result) noexcept {
    if (left != 0U && right > std::numeric_limits<std::uint64_t>::max() / left) return false;
    result = left * right;
    return true;
}

[[nodiscard]] bool add_work(std::uint64_t& total, std::uint64_t value,
                            std::uint64_t maximum) noexcept {
    if (value > maximum || total > maximum - value) return false;
    total += value;
    return true;
}

[[nodiscard]] std::size_t rgb_offset(std::size_t pixel) noexcept {
    return pixel * kChannels;
}

[[nodiscard]] bool has_source_neighbor(std::uint32_t x, std::uint32_t y, std::uint32_t width,
                                       std::uint32_t height, const std::vector<std::uint8_t>& state) noexcept {
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const auto nx = static_cast<std::int64_t>(x) + dx;
            const auto ny = static_cast<std::int64_t>(y) + dy;
            if (nx < 0 || ny < 0 || nx >= width || ny >= height) continue;
            const auto neighbor = static_cast<std::size_t>(ny) * width + static_cast<std::size_t>(nx);
            if (state[neighbor] == 0U) return true;
        }
    }
    return false;
}

[[nodiscard]] bool average_filled_neighbors(std::uint32_t x, std::uint32_t y, std::uint32_t width,
                                            std::uint32_t height, const std::vector<std::uint8_t>& state,
                                            const std::vector<std::uint8_t>& pixels,
                                            std::array<std::uint8_t, kChannels>& result) noexcept {
    std::array<std::uint32_t, kChannels> sum{};
    std::uint32_t total_weight = 0U;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const auto nx = static_cast<std::int64_t>(x) + dx;
            const auto ny = static_cast<std::int64_t>(y) + dy;
            if (nx < 0 || ny < 0 || nx >= width || ny >= height) continue;
            const auto neighbor = static_cast<std::size_t>(ny) * width + static_cast<std::size_t>(nx);
            if (state[neighbor] != 0U && state[neighbor] != 3U) continue;
            const std::uint32_t weight = dx == 0 || dy == 0 ? 2U : 1U;
            const auto offset = rgb_offset(neighbor);
            for (std::size_t channel = 0U; channel < kChannels; ++channel)
                sum[channel] += static_cast<std::uint32_t>(pixels[offset + channel]) * weight;
            total_weight += weight;
        }
    }
    if (total_weight == 0U) return false;
    for (std::size_t channel = 0U; channel < kChannels; ++channel)
        result[channel] = static_cast<std::uint8_t>((sum[channel] + total_weight / 2U) / total_weight);
    return true;
}

struct TextureCandidate {
    std::uint32_t x{};
    std::uint32_t y{};
    std::uint32_t distance_squared{};
};

[[nodiscard]] bool exemplar_color(std::uint32_t x, std::uint32_t y, std::uint32_t width,
                                  std::uint32_t height, std::uint32_t patch_radius,
                                  std::uint32_t search_radius,
                                  const std::vector<std::uint8_t>& state,
                                  const std::vector<std::uint8_t>& pixels,
                                  std::array<std::uint8_t, kChannels>& result,
                                  std::uint64_t& work, std::uint64_t maximum_work,
                                  std::stop_token cancellation) {
    std::array<TextureCandidate, kTextureCandidateLimit> candidates{};
    std::size_t candidate_count = 0U;
    const auto min_x = x > search_radius ? x - search_radius : 0U;
    const auto min_y = y > search_radius ? y - search_radius : 0U;
    const auto max_x = std::min<std::uint32_t>(width - 1U, x + search_radius);
    const auto max_y = std::min<std::uint32_t>(height - 1U, y + search_radius);
    for (std::uint32_t cy = min_y; cy <= max_y; ++cy) {
        for (std::uint32_t cx = min_x; cx <= max_x; ++cx) {
            if (!add_work(work, 1U, maximum_work)) return false;
            const auto index = static_cast<std::size_t>(cy) * width + cx;
            if (state[index] != 0U) continue;
            const auto dx = static_cast<std::int64_t>(cx) - x;
            const auto dy = static_cast<std::int64_t>(cy) - y;
            const auto distance_squared = static_cast<std::uint32_t>(dx * dx + dy * dy);
            TextureCandidate candidate{cx, cy, distance_squared};
            auto position = candidate_count;
            if (candidate_count < candidates.size()) ++candidate_count;
            else if (distance_squared >= candidates.back().distance_squared) continue;
            else position = candidates.size() - 1U;
            while (position > 0U && candidates[position - 1U].distance_squared > distance_squared) {
                candidates[position] = candidates[position - 1U];
                --position;
            }
            candidates[position] = candidate;
        }
        if ((static_cast<std::size_t>(cy - min_y) & 31U) == 0U && cancellation.stop_requested()) return false;
    }
    if (cancellation.stop_requested()) return false;

    bool found = false;
    long double best_score = std::numeric_limits<long double>::infinity();
    std::uint32_t best_distance = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t candidate_index = 0U; candidate_index < candidate_count; ++candidate_index) {
        const auto& candidate = candidates[candidate_index];
        std::uint64_t squared_error = 0U;
        std::uint32_t sample_count = 0U;
        for (int oy = -static_cast<int>(patch_radius); oy <= static_cast<int>(patch_radius); ++oy) {
            for (int ox = -static_cast<int>(patch_radius); ox <= static_cast<int>(patch_radius); ++ox) {
                if (!add_work(work, 1U, maximum_work)) return false;
                const auto target_x = static_cast<std::int64_t>(x) + ox;
                const auto target_y = static_cast<std::int64_t>(y) + oy;
                const auto source_x = static_cast<std::int64_t>(candidate.x) + ox;
                const auto source_y = static_cast<std::int64_t>(candidate.y) + oy;
                if (target_x < 0 || target_y < 0 || target_x >= width || target_y >= height ||
                    source_x < 0 || source_y < 0 || source_x >= width || source_y >= height)
                    continue;
                const auto target_index = static_cast<std::size_t>(target_y) * width +
                                          static_cast<std::size_t>(target_x);
                const auto source_index = static_cast<std::size_t>(source_y) * width +
                                          static_cast<std::size_t>(source_x);
                if ((state[target_index] != 0U && state[target_index] != 3U) || state[source_index] != 0U)
                    continue;
                const auto target_offset = rgb_offset(target_index);
                const auto source_offset = rgb_offset(source_index);
                for (std::size_t channel = 0U; channel < kChannels; ++channel) {
                    const auto difference = static_cast<int>(pixels[target_offset + channel]) -
                                            static_cast<int>(pixels[source_offset + channel]);
                    squared_error += static_cast<std::uint64_t>(difference * difference);
                }
                ++sample_count;
            }
        }
        if (sample_count == 0U) continue;
        const long double score = static_cast<long double>(squared_error) /
                                  static_cast<long double>(sample_count * kChannels);
        if (!found || score < best_score ||
            (score == best_score && candidate.distance_squared < best_distance)) {
            const auto source_offset = rgb_offset(static_cast<std::size_t>(candidate.y) * width + candidate.x);
            for (std::size_t channel = 0U; channel < kChannels; ++channel)
                result[channel] = pixels[source_offset + channel];
            best_score = score;
            best_distance = candidate.distance_squared;
            found = true;
        }
        if ((candidate_index & 7U) == 0U && cancellation.stop_requested()) return false;
    }
    return found;
}

[[nodiscard]] OperationResult<bool> dilate_mask(std::vector<std::uint8_t>& mask, std::uint32_t width,
                                                std::uint32_t height, std::uint32_t radius,
                                                std::stop_token cancellation) {
    if (radius == 0U) return true;
    std::vector<std::uint8_t> intermediate(mask.size());
    const auto process_axis = [radius, cancellation](const std::vector<std::uint8_t>& input,
                                                    std::vector<std::uint8_t>& output,
                                                    std::uint32_t major, std::uint32_t minor,
                                                    bool horizontal) -> bool {
        for (std::uint32_t line = 0U; line < major; ++line) {
            std::deque<std::uint32_t> candidates;
            std::uint32_t next = 0U;
            for (std::uint32_t position = 0U; position < minor; ++position) {
                const auto right = std::min<std::uint32_t>(minor - 1U, position + radius);
                while (next <= right) {
                    const auto index = horizontal ? static_cast<std::size_t>(line) * minor + next
                                                  : static_cast<std::size_t>(next) * major + line;
                    while (!candidates.empty()) {
                        const auto back = candidates.back();
                        const auto back_index = horizontal ? static_cast<std::size_t>(line) * minor + back
                                                           : static_cast<std::size_t>(back) * major + line;
                        if (input[back_index] > input[index]) break;
                        candidates.pop_back();
                    }
                    candidates.push_back(next++);
                }
                const auto left = position > radius ? position - radius : 0U;
                while (!candidates.empty() && candidates.front() < left) candidates.pop_front();
                const auto output_index = horizontal ? static_cast<std::size_t>(line) * minor + position
                                                     : static_cast<std::size_t>(position) * major + line;
                const auto source_index = horizontal ? static_cast<std::size_t>(line) * minor + candidates.front()
                                                    : static_cast<std::size_t>(candidates.front()) * major + line;
                output[output_index] = input[source_index];
                if ((position & 0xffffU) == 0U && cancellation.stop_requested()) return false;
            }
            if ((line & 15U) == 0U && cancellation.stop_requested()) return false;
        }
        return !cancellation.stop_requested();
    };
    if (!process_axis(mask, intermediate, height, width, true)) return cancelled();
    if (!process_axis(intermediate, mask, width, height, false)) return cancelled();
    return true;
}

[[nodiscard]] OperationResult<AuthorizedWatermarkCleanupPreview> make_preview(
    const AuthorizedWatermarkRasterView& source, const std::vector<std::uint8_t>& output,
    const std::vector<std::uint8_t>& mask, std::uint32_t maximum_dimension,
    std::stop_token cancellation) {
    std::uint32_t min_x = source.width;
    std::uint32_t min_y = source.height;
    std::uint32_t max_x = 0U;
    std::uint32_t max_y = 0U;
    bool found = false;
    const auto pixels = static_cast<std::size_t>(source.width) * source.height;
    for (std::size_t index = 0U; index < pixels; ++index) {
        if (mask[index] == 0U) continue;
        const auto x = static_cast<std::uint32_t>(index % source.width);
        const auto y = static_cast<std::uint32_t>(index / source.width);
        min_x = std::min(min_x, x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, x);
        max_y = std::max(max_y, y);
        found = true;
        if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) return cancelled();
    }
    if (!found) return invalid("Manual mask is empty after dilation.");
    const auto left = min_x > kPreviewMargin ? min_x - kPreviewMargin : 0U;
    const auto top = min_y > kPreviewMargin ? min_y - kPreviewMargin : 0U;
    const auto right = std::min<std::uint32_t>(source.width - 1U, max_x + kPreviewMargin);
    const auto bottom = std::min<std::uint32_t>(source.height - 1U, max_y + kPreviewMargin);
    const auto crop_width = right - left + 1U;
    const auto crop_height = bottom - top + 1U;

    std::uint32_t preview_width = crop_width;
    std::uint32_t preview_height = crop_height;
    if (preview_width > maximum_dimension || preview_height > maximum_dimension) {
        if (crop_width >= crop_height) {
            preview_width = maximum_dimension;
            preview_height = std::max<std::uint32_t>(1U,
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(crop_height) * maximum_dimension) /
                                           crop_width));
        } else {
            preview_height = maximum_dimension;
            preview_width = std::max<std::uint32_t>(1U,
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(crop_width) * maximum_dimension) /
                                           crop_height));
        }
    }
    const auto preview_pixels = static_cast<std::size_t>(preview_width) * preview_height;
    if (preview_pixels > static_cast<std::size_t>(maximum_dimension) * maximum_dimension ||
        preview_pixels > std::numeric_limits<std::size_t>::max() / kPreviewChannels)
        return invalid("Before/after preview exceeds the configured size limit.");

    AuthorizedWatermarkCleanupPreview preview;
    preview.source_left = left;
    preview.source_top = top;
    preview.source_width = crop_width;
    preview.source_height = crop_height;
    preview.width = preview_width;
    preview.height = preview_height;
    const auto bytes = preview_pixels * kPreviewChannels;
    preview.before_rgba8.resize(bytes);
    preview.after_rgba8.resize(bytes);
    for (std::uint32_t y = 0U; y < preview_height; ++y) {
        const auto source_y = top + std::min<std::uint32_t>(crop_height - 1U,
            static_cast<std::uint32_t>((static_cast<std::uint64_t>(2U * y + 1U) * crop_height) /
                                       (2ULL * preview_height)));
        for (std::uint32_t x = 0U; x < preview_width; ++x) {
            const auto source_x = left + std::min<std::uint32_t>(crop_width - 1U,
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(2U * x + 1U) * crop_width) /
                                           (2ULL * preview_width)));
            const auto source_index = static_cast<std::size_t>(source_y) * source.width + source_x;
            const auto source_rgb = static_cast<std::size_t>(source_y) * source.rgb24_row_stride +
                                    static_cast<std::size_t>(source_x) * kChannels;
            const auto output_rgb = rgb_offset(source_index);
            const auto preview_offset = (static_cast<std::size_t>(y) * preview_width + x) * kPreviewChannels;
            for (std::size_t channel = 0U; channel < kChannels; ++channel) {
                preview.before_rgba8[preview_offset + channel] = source.rgb24[source_rgb + channel];
                preview.after_rgba8[preview_offset + channel] = output[output_rgb + channel];
            }
            const auto alpha = source.alpha8.empty() ? 255U : source.alpha8[source_index];
            preview.before_rgba8[preview_offset + 3U] = alpha;
            preview.after_rgba8[preview_offset + 3U] = alpha;
        }
        if ((y & 31U) == 0U && cancellation.stop_requested()) return cancelled();
    }
    return preview;
}

} // namespace

OperationResult<AuthorizedWatermarkCleanupResult> cleanup_authorized_visible_watermark(
    const AuthorizedWatermarkRasterView& source, std::span<const std::uint8_t> manual_mask,
    const AuthorizedWatermarkCleanupOptions& options, std::stop_token cancellation) {
    if (!options.user_confirms_ownership_or_edit_permission)
        return OperationError{OperationErrorCode::permission_denied,
                              "Confirm ownership or permission to edit this image before cleanup."};
    if (!valid_method(options.method)) return invalid("Visible watermark cleanup method is unknown.");
    if (source.width == 0U || source.height == 0U ||
        source.width > kAuthorizedWatermarkCleanupMaximumDimension ||
        source.height > kAuthorizedWatermarkCleanupMaximumDimension)
        return invalid("Image dimensions are empty or exceed the supported limit.");
    const auto pixel_count_64 = static_cast<std::uint64_t>(source.width) * source.height;
    if (pixel_count_64 > kAuthorizedWatermarkCleanupMaximumPixels ||
        pixel_count_64 > std::numeric_limits<std::uint32_t>::max())
        return invalid("Image pixel count exceeds the supported limit.");
    const auto pixel_count = static_cast<std::size_t>(pixel_count_64);
    if (source.width > std::numeric_limits<std::size_t>::max() / kChannels)
        return invalid("Image row size overflows the supported address space.");
    const auto minimum_stride = static_cast<std::size_t>(source.width) * kChannels;
    if (source.rgb24_row_stride < minimum_stride ||
        source.rgb24_row_stride > kAuthorizedWatermarkCleanupMaximumInputBytes ||
        source.rgb24_row_stride > std::numeric_limits<std::size_t>::max() / source.height)
        return invalid("RGB input row stride is invalid.");
    const auto required_rgb_size = (static_cast<std::size_t>(source.height) - 1U) *
                                       source.rgb24_row_stride + minimum_stride;
    if (required_rgb_size > source.rgb24.size() ||
        source.rgb24.size() > kAuthorizedWatermarkCleanupMaximumInputBytes)
        return invalid("RGB input buffer is truncated or exceeds the input byte limit.");
    if (!source.alpha8.empty() && source.alpha8.size() != pixel_count)
        return invalid("Optional alpha input must contain exactly one byte per pixel.");
    if (manual_mask.size() != pixel_count)
        return invalid("Manual mask must contain exactly one byte per source pixel.");
    if (options.mask_dilation_radius > kAuthorizedWatermarkCleanupMaximumDilationRadius ||
        options.texture_patch_radius == 0U ||
        options.texture_patch_radius > kAuthorizedWatermarkCleanupMaximumPatchRadius ||
        options.texture_search_radius < options.texture_patch_radius ||
        options.texture_search_radius > kAuthorizedWatermarkCleanupMaximumSearchRadius ||
        options.harmonic_iterations == 0U ||
        options.harmonic_iterations > kAuthorizedWatermarkCleanupMaximumIterations ||
        options.preview_maximum_dimension == 0U ||
        options.preview_maximum_dimension > kAuthorizedWatermarkCleanupMaximumPreviewDimension ||
        options.maximum_work_units == 0U ||
        options.maximum_work_units > kAuthorizedWatermarkCleanupMaximumWorkUnits ||
        options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kAuthorizedWatermarkCleanupMaximumOutputBytes)
        return invalid("Cleanup settings or resource limits are outside supported bounds.");
    const auto output_size_64 = pixel_count_64 * kChannels;
    if (output_size_64 > options.maximum_output_bytes ||
        output_size_64 > kAuthorizedWatermarkCleanupMaximumOutputBytes ||
        output_size_64 > std::numeric_limits<std::size_t>::max())
        return invalid("Repaired image exceeds the configured output byte limit.");
    if (cancellation.stop_requested()) return cancelled();

    try {
        const auto output_size = static_cast<std::size_t>(output_size_64);
        std::vector<std::uint8_t> output(output_size);
        const auto row_bytes = static_cast<std::size_t>(source.width) * kChannels;
        for (std::uint32_t y = 0U; y < source.height; ++y) {
            const auto source_row = static_cast<std::size_t>(y) * source.rgb24_row_stride;
            const auto output_row = static_cast<std::size_t>(y) * row_bytes;
            std::copy_n(source.rgb24.begin() + static_cast<std::ptrdiff_t>(source_row), row_bytes,
                        output.begin() + static_cast<std::ptrdiff_t>(output_row));
            if ((y & 31U) == 0U && cancellation.stop_requested()) return cancelled();
        }

        std::vector<std::uint8_t> effective_mask(manual_mask.begin(), manual_mask.end());
        std::size_t initial_mask_count = 0U;
        for (std::size_t index = 0U; index < pixel_count; ++index) {
            if (!source.alpha8.empty() && source.alpha8[index] == 0U) effective_mask[index] = 0U;
            if (effective_mask[index] != 0U) ++initial_mask_count;
            if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) return cancelled();
        }
        if (initial_mask_count == 0U) return invalid("Draw a non-empty manual mask over the visible mark to clean.");

        if (options.mask_dilation_radius != 0U) {
            const auto dilated = dilate_mask(effective_mask, source.width, source.height,
                                             options.mask_dilation_radius, cancellation);
            if (std::holds_alternative<OperationError>(dilated)) return std::get<OperationError>(dilated);
        }
        std::size_t mask_count = 0U;
        for (std::size_t index = 0U; index < effective_mask.size(); ++index) {
            if (!source.alpha8.empty() && source.alpha8[index] == 0U) effective_mask[index] = 0U;
            if (effective_mask[index] != 0U) ++mask_count;
            if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) return cancelled();
        }
        if (mask_count == 0U || mask_count >= pixel_count)
            return invalid("The cleanup mask must cover part of the image and leave source pixels for reconstruction.");

        std::uint64_t work = 0U;
        const auto pixel_count_work = static_cast<std::uint64_t>(pixel_count);
        std::uint64_t base_work = 0U;
        std::uint64_t mask_work = 0U;
        if (!checked_multiply(pixel_count_work,
                              options.mask_dilation_radius == 0U ? 8U : 10U, base_work) ||
            !checked_multiply(static_cast<std::uint64_t>(mask_count), 24U, mask_work) ||
            !add_work(base_work, mask_work, options.maximum_work_units))
            return invalid("Image and mask exceed the configured cleanup work budget.");
        work = base_work;
        if (options.method == AuthorizedWatermarkCleanupMethod::texture_exemplar) {
            const auto search_width = static_cast<std::uint64_t>(2U * options.texture_search_radius + 1U);
            const auto patch_width = static_cast<std::uint64_t>(2U * options.texture_patch_radius + 1U);
            std::uint64_t search_cost = 0U;
            std::uint64_t patch_area = 0U;
            std::uint64_t patch_cost = 0U;
            std::uint64_t total = 0U;
            if (!checked_multiply(search_width, search_width, search_cost) ||
                !checked_multiply(patch_width, patch_width, patch_area) ||
                !checked_multiply(patch_area, kTextureCandidateLimit, patch_cost) ||
                !add_work(search_cost, patch_cost, options.maximum_work_units) ||
                !checked_multiply(static_cast<std::uint64_t>(mask_count), search_cost, total) ||
                !add_work(work, total, options.maximum_work_units))
                return invalid("Texture reconstruction exceeds the configured work budget; reduce the mask or use another method.");
        } else if (options.method == AuthorizedWatermarkCleanupMethod::harmonic_diffusion) {
            std::uint64_t per_pixel = 0U;
            std::uint64_t diffusion_work = 0U;
            if (!checked_multiply(options.harmonic_iterations, 4U, per_pixel) ||
                !checked_multiply(static_cast<std::uint64_t>(mask_count), per_pixel, diffusion_work) ||
                !add_work(work, diffusion_work, options.maximum_work_units))
                return invalid("Harmonic reconstruction exceeds the configured work budget; reduce iterations or mask area.");
        }

        std::vector<std::uint8_t> state(pixel_count, 0U);
        for (std::size_t index = 0U; index < pixel_count; ++index) {
            if (!source.alpha8.empty() && source.alpha8[index] == 0U) state[index] = 4U;
            else if (effective_mask[index] != 0U) state[index] = 1U;
            if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) return cancelled();
        }
        std::vector<std::uint32_t> worklist;
        worklist.reserve(mask_count);
        for (std::uint32_t y = 0U; y < source.height; ++y) {
            for (std::uint32_t x = 0U; x < source.width; ++x) {
                const auto index = static_cast<std::size_t>(y) * source.width + x;
                if (state[index] == 1U && has_source_neighbor(x, y, source.width, source.height, state)) {
                    state[index] = 2U;
                    worklist.push_back(static_cast<std::uint32_t>(index));
                }
            }
            if ((y & 31U) == 0U && cancellation.stop_requested()) return cancelled();
        }
        if (worklist.empty())
            return invalid("The mask leaves no adjacent visible pixels from which to reconstruct the marked area.");

        std::size_t processed = 0U;
        for (std::size_t queue_cursor = 0U; queue_cursor < worklist.size(); ++queue_cursor) {
            const auto index = static_cast<std::size_t>(worklist[queue_cursor]);
            const auto x = static_cast<std::uint32_t>(index % source.width);
            const auto y = static_cast<std::uint32_t>(index / source.width);
            std::array<std::uint8_t, kChannels> reconstructed{};
            bool found = false;
            if (options.method == AuthorizedWatermarkCleanupMethod::texture_exemplar) {
                found = exemplar_color(x, y, source.width, source.height,
                                       options.texture_patch_radius, options.texture_search_radius,
                                       state, output, reconstructed, work, options.maximum_work_units,
                                       cancellation);
                if (cancellation.stop_requested()) return cancelled();
            }
            if (!found)
                found = average_filled_neighbors(x, y, source.width, source.height, state, output, reconstructed);
            if (!found) return OperationError{OperationErrorCode::internal_error,
                                             "Inpainting frontier lost contact with known source pixels."};
            const auto offset = rgb_offset(index);
            std::copy(reconstructed.begin(), reconstructed.end(), output.begin() + static_cast<std::ptrdiff_t>(offset));
            state[index] = 3U;
            ++processed;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (dx == 0 && dy == 0) continue;
                    const auto nx = static_cast<std::int64_t>(x) + dx;
                    const auto ny = static_cast<std::int64_t>(y) + dy;
                    if (nx < 0 || ny < 0 || nx >= source.width || ny >= source.height) continue;
                    const auto neighbor = static_cast<std::size_t>(ny) * source.width +
                                          static_cast<std::size_t>(nx);
                    if (state[neighbor] != 1U) continue;
                    state[neighbor] = 2U;
                    worklist.push_back(static_cast<std::uint32_t>(neighbor));
                }
            }
            if ((processed & 0x3fffU) == 0U && cancellation.stop_requested()) return cancelled();
        }
        if (processed != mask_count)
            return invalid("The selected mask contains a region that cannot be reached from unmasked image pixels.");

        if (options.method == AuthorizedWatermarkCleanupMethod::harmonic_diffusion) {
            for (std::uint32_t iteration = 0U; iteration < options.harmonic_iterations; ++iteration) {
                const bool reverse = (iteration & 1U) != 0U;
                for (std::size_t offset_index = 0U; offset_index < worklist.size(); ++offset_index) {
                    const auto work_index = reverse ? worklist.size() - 1U - offset_index : offset_index;
                    const auto index = static_cast<std::size_t>(worklist[work_index]);
                    const auto x = static_cast<std::uint32_t>(index % source.width);
                    const auto y = static_cast<std::uint32_t>(index / source.width);
                    std::array<std::uint32_t, kChannels> sum{};
                    std::uint32_t count = 0U;
                    constexpr std::array<std::array<int, 2>, 4> neighbors{{{{-1, 0}}, {{1, 0}}, {{0, -1}}, {{0, 1}}}};
                    for (const auto& neighbor_offset : neighbors) {
                        const auto nx = static_cast<std::int64_t>(x) + neighbor_offset[0];
                        const auto ny = static_cast<std::int64_t>(y) + neighbor_offset[1];
                        if (nx < 0 || ny < 0 || nx >= source.width || ny >= source.height) continue;
                        const auto neighbor = static_cast<std::size_t>(ny) * source.width +
                                              static_cast<std::size_t>(nx);
                        if (state[neighbor] == 4U) continue;
                        const auto neighbor_rgb = rgb_offset(neighbor);
                        for (std::size_t channel = 0U; channel < kChannels; ++channel)
                            sum[channel] += output[neighbor_rgb + channel];
                        ++count;
                    }
                    const auto rgb = rgb_offset(index);
                    for (std::size_t channel = 0U; channel < kChannels; ++channel)
                        output[rgb + channel] = static_cast<std::uint8_t>((sum[channel] + count / 2U) / count);
                    if ((offset_index & 0xffffU) == 0U && cancellation.stop_requested()) return cancelled();
                }
            }
        }

        for (std::size_t index = 0U; index < pixel_count; ++index) {
            const auto coverage = effective_mask[index];
            if (coverage != 0U && coverage != 255U) {
                const auto source_x = index % source.width;
                const auto source_y = index / source.width;
                const auto original = source_y * source.rgb24_row_stride + source_x * kChannels;
                const auto repaired = rgb_offset(index);
                const auto inverse = static_cast<std::uint32_t>(255U - coverage);
                for (std::size_t channel = 0U; channel < kChannels; ++channel) {
                    const auto blended = static_cast<std::uint32_t>(source.rgb24[original + channel]) * inverse +
                                         static_cast<std::uint32_t>(output[repaired + channel]) * coverage;
                    output[repaired + channel] = static_cast<std::uint8_t>((blended + 127U) / 255U);
                }
            }
            if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) return cancelled();
        }

        auto preview_result = make_preview(source, output, effective_mask,
                                           options.preview_maximum_dimension, cancellation);
        if (std::holds_alternative<OperationError>(preview_result))
            return std::get<OperationError>(std::move(preview_result));
        AuthorizedWatermarkCleanupResult result;
        result.width = source.width;
        result.height = source.height;
        result.rgb24_row_stride = row_bytes;
        result.rgb24 = std::move(output);
        if (!source.alpha8.empty()) result.alpha8.assign(source.alpha8.begin(), source.alpha8.end());
        result.applied_mask = std::move(effective_mask);
        result.repaired_pixel_count = mask_count;
        result.method = options.method;
        result.preview = std::get<AuthorizedWatermarkCleanupPreview>(std::move(preview_result));
        return result;
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Image restoration could not allocate buffers within available memory."};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error,
                              "Image restoration failed unexpectedly."};
    }
}

const char* to_string(AuthorizedWatermarkCleanupMethod method) noexcept {
    switch (method) {
    case AuthorizedWatermarkCleanupMethod::frontier_inpaint: return "frontier_inpaint";
    case AuthorizedWatermarkCleanupMethod::texture_exemplar: return "texture_exemplar";
    case AuthorizedWatermarkCleanupMethod::harmonic_diffusion: return "harmonic_diffusion";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
