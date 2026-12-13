// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scroll_capture_stitcher.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumSingleFrameBytes = 64U << 20U;
constexpr std::uint32_t kThumbnailMaximumWidth = 128U;
constexpr std::uint32_t kThumbnailMaximumHeight = 256U;
constexpr std::uint32_t kThumbnailSampleStep = 4U;
constexpr std::uint32_t kFullResolutionSampleTarget = 256U;

struct LumaPlane {
    std::uint32_t width{};
    std::uint32_t height{};
    std::span<const std::uint8_t> pixels;
    std::size_t row_stride{};
};

struct Thumbnail {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t scale_x{1U};
    std::uint32_t scale_y{1U};
    std::vector<std::uint8_t> pixels;
};

struct Match {
    std::int32_t dx{};
    std::int32_t dy{};
    double error{std::numeric_limits<double>::infinity()};
};

struct FramePlacement {
    std::int64_t x{};
    std::int64_t y{};
};

[[nodiscard]] std::size_t bytes_per_pixel(ScrollCapturePixelFormat format) noexcept {
    switch (format) {
    case ScrollCapturePixelFormat::luminance8:
        return 1U;
    case ScrollCapturePixelFormat::rgb24:
    case ScrollCapturePixelFormat::bgr24:
        return 3U;
    case ScrollCapturePixelFormat::rgba32:
    case ScrollCapturePixelFormat::bgra32:
        return 4U;
    }
    return 0U;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Scrolling capture stitching was cancelled."};
}

[[nodiscard]] bool valid_options(const ScrollStitchOptions& options) noexcept {
    return options.maximum_frames > 0U && options.maximum_frames <= kScrollStitcherMaximumFrames &&
           std::isfinite(options.minimum_overlap_ratio) && std::isfinite(options.maximum_overlap_ratio) &&
           options.minimum_overlap_ratio > 0.0 && options.maximum_overlap_ratio < 1.0 &&
           options.minimum_overlap_ratio < options.maximum_overlap_ratio &&
           std::isfinite(options.minimum_alignment_confidence) &&
           options.minimum_alignment_confidence >= 0.0 && options.minimum_alignment_confidence <= 1.0 &&
           std::isfinite(options.duplicate_similarity_threshold) &&
           options.duplicate_similarity_threshold >= 0.0 && options.duplicate_similarity_threshold <= 255.0 &&
           std::isfinite(options.duplicate_advance_ratio) && options.duplicate_advance_ratio >= 0.0 &&
           options.duplicate_advance_ratio < 0.5 && options.maximum_horizontal_shift_pixels <= 256U &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kScrollStitcherMaximumOutputBytes;
}

[[nodiscard]] OperationResult<std::size_t> required_frame_bytes(const ScrollCaptureFrameView& frame) {
    if (frame.width == 0U || frame.height == 0U || frame.width > kScrollStitcherMaximumFrameDimension ||
        frame.height > kScrollStitcherMaximumFrameDimension) {
        return invalid_input("Capture frame dimensions must be nonzero and within the 8192-pixel limit.");
    }
    const auto pixels = static_cast<std::uint64_t>(frame.width) * frame.height;
    if (pixels > kScrollStitcherMaximumFramePixels) {
        return invalid_input("Capture frame exceeds the 16-megapixel limit.");
    }
    const auto bpp = bytes_per_pixel(frame.pixel_format);
    if (bpp == 0U) {
        return invalid_input("Capture frame uses an unsupported pixel format.");
    }
    const auto minimum_stride = static_cast<std::size_t>(frame.width) * bpp;
    const auto stride = frame.row_stride == 0U ? minimum_stride : frame.row_stride;
    if (stride < minimum_stride || stride > kMaximumSingleFrameBytes ||
        stride > std::numeric_limits<std::size_t>::max() / frame.height) {
        return invalid_input("Capture frame row stride is inconsistent or exceeds the frame byte limit.");
    }
    const auto required = stride * frame.height;
    if (required > kMaximumSingleFrameBytes || frame.pixels.size() < required ||
        frame.pixels.size() > kMaximumSingleFrameBytes) {
        return invalid_input("Capture frame buffer does not cover every row or exceeds the 64 MiB limit.");
    }
    return required;
}

[[nodiscard]] OperationResult<std::size_t> required_owned_frame_bytes(const OwnedScrollCaptureFrame& frame) {
    const ScrollCaptureFrameView view{frame.pixels, frame.width, frame.height, frame.row_stride, frame.pixel_format};
    return required_frame_bytes(view);
}

[[nodiscard]] std::uint8_t luminance_at(const ScrollCaptureFrameView& frame, std::uint32_t x,
                                        std::uint32_t y) noexcept {
    const auto bpp = bytes_per_pixel(frame.pixel_format);
    const auto stride = frame.row_stride == 0U ? static_cast<std::size_t>(frame.width) * bpp : frame.row_stride;
    const auto* pixel = frame.pixels.data() + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * bpp;
    if (frame.pixel_format == ScrollCapturePixelFormat::luminance8) {
        return pixel[0U];
    }
    const bool bgr = frame.pixel_format == ScrollCapturePixelFormat::bgr24 ||
                     frame.pixel_format == ScrollCapturePixelFormat::bgra32;
    const auto red = static_cast<unsigned>(pixel[bgr ? 2U : 0U]);
    const auto green = static_cast<unsigned>(pixel[1U]);
    const auto blue = static_cast<unsigned>(pixel[bgr ? 0U : 2U]);
    return static_cast<std::uint8_t>((306U * red + 601U * green + 117U * blue + 512U) >> 10U);
}

void rgba_at(const ScrollCaptureFrameView& frame, std::uint32_t x, std::uint32_t y,
             std::uint8_t& red, std::uint8_t& green, std::uint8_t& blue) noexcept {
    const auto bpp = bytes_per_pixel(frame.pixel_format);
    const auto stride = frame.row_stride == 0U ? static_cast<std::size_t>(frame.width) * bpp : frame.row_stride;
    const auto* pixel = frame.pixels.data() + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * bpp;
    if (frame.pixel_format == ScrollCapturePixelFormat::luminance8) {
        red = pixel[0U];
        green = pixel[0U];
        blue = pixel[0U];
        return;
    }
    const bool bgr = frame.pixel_format == ScrollCapturePixelFormat::bgr24 ||
                     frame.pixel_format == ScrollCapturePixelFormat::bgra32;
    red = pixel[bgr ? 2U : 0U];
    green = pixel[1U];
    blue = pixel[bgr ? 0U : 2U];
}

[[nodiscard]] Thumbnail make_thumbnail(const ScrollCaptureFrameView& frame, std::stop_token cancellation) {
    Thumbnail thumbnail;
    thumbnail.scale_x = std::max(1U, (frame.width + kThumbnailMaximumWidth - 1U) / kThumbnailMaximumWidth);
    thumbnail.scale_y = std::max(1U, (frame.height + kThumbnailMaximumHeight - 1U) / kThumbnailMaximumHeight);
    thumbnail.width = (frame.width + thumbnail.scale_x - 1U) / thumbnail.scale_x;
    thumbnail.height = (frame.height + thumbnail.scale_y - 1U) / thumbnail.scale_y;
    thumbnail.pixels.resize(static_cast<std::size_t>(thumbnail.width) * thumbnail.height);

    for (std::uint32_t ty = 0U; ty < thumbnail.height; ++ty) {
        if ((ty & 15U) == 0U && cancellation.stop_requested()) {
            return {};
        }
        const auto y0 = ty * thumbnail.scale_y;
        const auto y1 = std::min(frame.height, y0 + thumbnail.scale_y);
        for (std::uint32_t tx = 0U; tx < thumbnail.width; ++tx) {
            const auto x0 = tx * thumbnail.scale_x;
            const auto x1 = std::min(frame.width, x0 + thumbnail.scale_x);
            std::uint64_t sum = 0U;
            std::uint64_t count = 0U;
            for (std::uint32_t y = y0; y < y1; ++y) {
                for (std::uint32_t x = x0; x < x1; ++x) {
                    sum += luminance_at(frame, x, y);
                    ++count;
                }
            }
            thumbnail.pixels[static_cast<std::size_t>(ty) * thumbnail.width + tx] =
                static_cast<std::uint8_t>((sum + count / 2U) / count);
        }
    }
    return thumbnail;
}

[[nodiscard]] LumaPlane plane_of(const Thumbnail& thumbnail) {
    return {thumbnail.width, thumbnail.height, thumbnail.pixels,
            static_cast<std::size_t>(thumbnail.width)};
}

[[nodiscard]] std::uint8_t plane_at(const LumaPlane& plane, std::uint32_t x, std::uint32_t y) noexcept {
    return plane.pixels[static_cast<std::size_t>(y) * plane.row_stride + x];
}

[[nodiscard]] double translation_error(const LumaPlane& previous, const LumaPlane& current,
                                       std::int32_t dx, std::int32_t dy,
                                       std::uint32_t sample_x, std::uint32_t sample_y,
                                       std::stop_token cancellation, bool& was_cancelled) {
    if (dy < 0 || static_cast<std::uint32_t>(dy) >= previous.height ||
        static_cast<std::uint32_t>(dy) >= current.height) {
        return std::numeric_limits<double>::infinity();
    }
    const auto abs_dx = static_cast<std::uint32_t>(dx < 0 ? -dx : dx);
    if (abs_dx >= previous.width || abs_dx >= current.width) {
        return std::numeric_limits<double>::infinity();
    }
    const auto x_begin = dx < 0 ? static_cast<std::uint32_t>(-dx) : 0U;
    const auto x_end = dx > 0 ? std::min(current.width, previous.width - static_cast<std::uint32_t>(dx))
                              : std::min(current.width, previous.width);
    if (x_begin >= x_end) {
        return std::numeric_limits<double>::infinity();
    }
    const auto y_end = std::min(current.height, previous.height - static_cast<std::uint32_t>(dy));
    std::uint64_t difference_sum = 0U;
    std::uint64_t count = 0U;
    sample_x = std::max(1U, sample_x);
    sample_y = std::max(1U, sample_y);
    std::uint32_t visited_rows = 0U;
    for (std::uint32_t y = 0U; y < y_end; y += sample_y) {
        if ((visited_rows++ & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return std::numeric_limits<double>::infinity();
        }
        const auto py = y + static_cast<std::uint32_t>(dy);
        for (std::uint32_t x = x_begin; x < x_end; x += sample_x) {
            const auto px = static_cast<std::uint32_t>(static_cast<std::int64_t>(x) + dx);
            const auto a = static_cast<int>(plane_at(previous, px, py));
            const auto b = static_cast<int>(plane_at(current, x, y));
            difference_sum += static_cast<std::uint64_t>(std::abs(a - b));
            ++count;
        }
    }
    return count == 0U ? std::numeric_limits<double>::infinity()
                       : static_cast<double>(difference_sum) / static_cast<double>(count);
}

[[nodiscard]] double frame_translation_error(const ScrollCaptureFrameView& previous,
                                             const ScrollCaptureFrameView& current,
                                             std::int32_t dx, std::int32_t dy,
                                             std::uint32_t sample_x, std::uint32_t sample_y,
                                             std::stop_token cancellation, bool& was_cancelled) {
    if (dy < 0 || static_cast<std::uint32_t>(dy) >= previous.height ||
        static_cast<std::uint32_t>(dy) >= current.height) {
        return std::numeric_limits<double>::infinity();
    }
    const auto abs_dx = static_cast<std::uint32_t>(dx < 0 ? -dx : dx);
    if (abs_dx >= previous.width || abs_dx >= current.width) {
        return std::numeric_limits<double>::infinity();
    }
    const auto x_begin = dx < 0 ? static_cast<std::uint32_t>(-dx) : 0U;
    const auto x_end = dx > 0 ? std::min(current.width, previous.width - static_cast<std::uint32_t>(dx))
                              : std::min(current.width, previous.width);
    if (x_begin >= x_end) {
        return std::numeric_limits<double>::infinity();
    }
    const auto y_end = std::min(current.height, previous.height - static_cast<std::uint32_t>(dy));
    std::uint64_t difference_sum = 0U;
    std::uint64_t count = 0U;
    sample_x = std::max(1U, sample_x);
    sample_y = std::max(1U, sample_y);
    std::uint32_t visited_rows = 0U;
    for (std::uint32_t y = 0U; y < y_end; y += sample_y) {
        if ((visited_rows++ & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return std::numeric_limits<double>::infinity();
        }
        const auto py = y + static_cast<std::uint32_t>(dy);
        for (std::uint32_t x = x_begin; x < x_end; x += sample_x) {
            const auto px = static_cast<std::uint32_t>(static_cast<std::int64_t>(x) + dx);
            const auto a = static_cast<int>(luminance_at(previous, px, py));
            const auto b = static_cast<int>(luminance_at(current, x, y));
            difference_sum += static_cast<std::uint64_t>(std::abs(a - b));
            ++count;
        }
    }
    return count == 0U ? std::numeric_limits<double>::infinity()
                       : static_cast<double>(difference_sum) / static_cast<double>(count);
}

[[nodiscard]] std::vector<std::int32_t> refinement_candidates(std::int32_t center, std::uint32_t scale,
                                                                std::int32_t lower, std::int32_t upper) {
    std::vector<std::int32_t> candidates;
    const auto radius = static_cast<std::int32_t>(std::max(1U, scale));
    const auto step = static_cast<std::int32_t>(std::max(1U, scale / 2U));
    for (std::int32_t value = center - radius; value <= center + radius; value += step) {
        if (value >= lower && value <= upper) {
            candidates.push_back(value);
        }
    }
    if (center >= lower && center <= upper &&
        std::find(candidates.begin(), candidates.end(), center) == candidates.end()) {
        candidates.push_back(center);
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
    return candidates;
}

[[nodiscard]] std::uint32_t choose_seam_row(const ScrollCaptureFrameView& previous,
                                            const ScrollCaptureFrameView& current,
                                            std::int32_t dx, std::uint32_t overlap_height,
                                            std::stop_token cancellation, bool& was_cancelled) {
    if (overlap_height <= 2U) {
        return overlap_height / 2U;
    }
    const auto margin = std::min(overlap_height / 4U, std::max(1U, overlap_height / 20U));
    const auto first_row = margin;
    const auto last_row = overlap_height - margin;
    const auto abs_dx = static_cast<std::uint32_t>(dx < 0 ? -dx : dx);
    if (abs_dx >= previous.width || abs_dx >= current.width) {
        return overlap_height / 2U;
    }
    const auto x_begin = dx < 0 ? static_cast<std::uint32_t>(-dx) : 0U;
    const auto x_end = dx > 0 ? std::min(current.width, previous.width - static_cast<std::uint32_t>(dx))
                              : std::min(current.width, previous.width);
    const auto sample_x = std::max(1U, current.width / 512U);
    double best_error = std::numeric_limits<double>::infinity();
    std::uint32_t best_row = overlap_height / 2U;
    for (std::uint32_t y = first_row; y < last_row; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return best_row;
        }
        std::uint64_t row_sum = 0U;
        std::uint64_t count = 0U;
        for (std::uint32_t x = x_begin; x < x_end; x += sample_x) {
            const auto px = static_cast<std::uint32_t>(static_cast<std::int64_t>(x) + dx);
            const auto a = static_cast<int>(luminance_at(previous, px, y + (previous.height - overlap_height)));
            const auto b = static_cast<int>(luminance_at(current, x, y));
            row_sum += static_cast<std::uint64_t>(std::abs(a - b));
            ++count;
        }
        if (count != 0U) {
            const auto row_error = static_cast<double>(row_sum) / static_cast<double>(count);
            if (row_error < best_error) {
                best_error = row_error;
                best_row = y;
            }
        }
    }
    return best_row;
}

[[nodiscard]] std::uint64_t frame_fingerprint(const Thumbnail& thumbnail) noexcept {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const auto value : thumbnail.pixels) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    hash ^= thumbnail.width;
    hash *= 1099511628211ULL;
    hash ^= thumbnail.height;
    return hash;
}

[[nodiscard]] bool same_thumbnail(const Thumbnail& left, const Thumbnail& right) noexcept {
    return left.width == right.width && left.height == right.height && left.scale_x == right.scale_x &&
           left.scale_y == right.scale_y && left.pixels == right.pixels;
}

void copy_frame_rows(const ScrollCaptureFrameView& frame, StitchedScrollImage& output,
                     std::int64_t destination_x, std::int64_t destination_y,
                     std::uint32_t source_y_start, std::stop_token cancellation, bool& was_cancelled) {
    for (std::uint32_t y = source_y_start; y < frame.height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return;
        }
        const auto output_y = destination_y + y;
        if (output_y < 0 || output_y >= output.height) {
            continue;
        }
        for (std::uint32_t x = 0U; x < frame.width; ++x) {
            const auto output_x = destination_x + x;
            if (output_x < 0 || output_x >= output.width) {
                continue;
            }
            std::uint8_t red = 0U;
            std::uint8_t green = 0U;
            std::uint8_t blue = 0U;
            rgba_at(frame, x, y, red, green, blue);
            const auto offset = static_cast<std::size_t>(output_y) * output.row_stride +
                                static_cast<std::size_t>(output_x) * 4U;
            output.rgba_pixels[offset] = red;
            output.rgba_pixels[offset + 1U] = green;
            output.rgba_pixels[offset + 2U] = blue;
            output.rgba_pixels[offset + 3U] = 255U;
        }
    }
}

[[nodiscard]] bool valid_stitched_image(const StitchedScrollImage& image) noexcept {
    if (image.width == 0U || image.height == 0U || image.width > kScrollStitcherMaximumOutputDimension ||
        image.height > kScrollStitcherMaximumOutputDimension || image.row_stride < static_cast<std::size_t>(image.width) * 4U ||
        image.height > std::numeric_limits<std::size_t>::max() / image.row_stride) {
        return false;
    }
    const auto bytes = image.row_stride * image.height;
    return bytes <= kScrollStitcherMaximumOutputBytes && image.rgba_pixels.size() == bytes;
}

[[nodiscard]] OperationResult<StitchedScrollImage> render_aligned_frames(
    std::span<const ScrollCaptureFrameView> frames, std::span<const FramePlacement> placements,
    std::span<const std::uint8_t> duplicate_frames, std::span<const std::uint32_t> seam_rows,
    std::size_t maximum_output_bytes, std::stop_token cancellation) {
    if (frames.empty() || placements.size() != frames.size() || duplicate_frames.size() != frames.size() ||
        seam_rows.size() != frames.size() - 1U || maximum_output_bytes == 0U ||
        maximum_output_bytes > kScrollStitcherMaximumOutputBytes) {
        return invalid_input("Stitched output frame placements, seam rows, or output limits are invalid.");
    }
    std::int64_t minimum_x = 0;
    std::int64_t maximum_x = 0;
    std::int64_t maximum_y = 0;
    std::size_t accepted_frame_count = 0U;
    for (std::size_t i = 0U; i < frames.size(); ++i) {
        if (duplicate_frames[i]) continue;
        ++accepted_frame_count;
        minimum_x = std::min(minimum_x, placements[i].x);
        maximum_x = std::max(maximum_x, placements[i].x + frames[i].width);
        maximum_y = std::max(maximum_y, placements[i].y + frames[i].height);
    }
    if (accepted_frame_count == 0U || maximum_x <= minimum_x || maximum_y <= 0 ||
        maximum_x - minimum_x > kScrollStitcherMaximumOutputDimension ||
        maximum_y > kScrollStitcherMaximumOutputDimension) {
        return invalid_input("Aligned output dimensions exceed the configured 100,000-pixel limit.");
    }
    const auto output_width = static_cast<std::size_t>(maximum_x - minimum_x);
    const auto output_height = static_cast<std::size_t>(maximum_y);
    if (output_width > std::numeric_limits<std::size_t>::max() / 4U / output_height) {
        return invalid_input("Stitched output byte count overflows the platform size range.");
    }
    const auto output_bytes = output_width * output_height * 4U;
    if (output_bytes > maximum_output_bytes) {
        return invalid_input("Stitched RGBA image exceeds the configured output byte limit.");
    }

    StitchedScrollImage output;
    output.width = static_cast<std::uint32_t>(output_width);
    output.height = static_cast<std::uint32_t>(output_height);
    output.row_stride = output_width * 4U;
    output.rgba_pixels.assign(output_bytes, 0U);
    bool was_cancelled = false;
    for (std::size_t i = 0U; i < frames.size(); ++i) {
        if (duplicate_frames[i]) continue;
        const auto source_start = i == 0U ? 0U : seam_rows[i - 1U];
        if (source_start > frames[i].height) {
            return invalid_input("A selected seam row falls outside its capture frame.");
        }
        copy_frame_rows(frames[i], output, placements[i].x - minimum_x, placements[i].y,
                        source_start, cancellation, was_cancelled);
        if (was_cancelled) return cancelled();
    }
    return output;
}

} // namespace

OperationResult<ScrollCaptureStitchReport>
stitch_scroll_capture_frames(std::span<const ScrollCaptureFrameView> frames, const ScrollStitchOptions& options,
                             std::stop_token cancellation) {
    if (!valid_options(options)) {
        return invalid_input("Scrolling stitch options exceed their supported ranges or contain invalid ratios.");
    }
    if (frames.empty() || frames.size() > options.maximum_frames || frames.size() > kScrollStitcherMaximumFrames) {
        return invalid_input("Supply between one frame and the configured maximum frame count.");
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    std::size_t total_input_bytes = 0U;
    const auto width = frames.front().width;
    const auto height = frames.front().height;
    for (const auto& frame : frames) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        auto size_result = required_frame_bytes(frame);
        if (const auto* error = std::get_if<OperationError>(&size_result)) {
            return *error;
        }
        const auto size = std::get<std::size_t>(size_result);
        if (size > kScrollStitcherMaximumInputBytes - total_input_bytes) {
            return invalid_input("Combined capture frame data exceeds the 512 MiB input limit.");
        }
        total_input_bytes += size;
        if (frame.width != width || frame.height != height) {
            return invalid_input("All ordered capture frames must have identical width and height.");
        }
    }

    std::vector<Thumbnail> thumbnails;
    thumbnails.reserve(frames.size());
    for (const auto& frame : frames) {
        thumbnails.push_back(make_thumbnail(frame, cancellation));
        if (cancellation.stop_requested()) {
            return cancelled();
        }
    }

    ScrollCaptureStitchReport report;
    report.input_frame_count = frames.size();
    report.alignments.reserve(frames.size() - 1U);
    std::vector<FramePlacement> placements(frames.size());
    std::vector<std::uint8_t> duplicate_frames(frames.size(), 0U);
    std::vector<std::uint64_t> fingerprints;
    fingerprints.reserve(frames.size());
    for (const auto& thumbnail : thumbnails) {
        fingerprints.push_back(frame_fingerprint(thumbnail));
    }

    const auto min_advance = frames.size() > 1U
                                 ? std::max(1U, static_cast<std::uint32_t>(
                                                   std::ceil(static_cast<double>(height) *
                                                             (1.0 - options.maximum_overlap_ratio))))
                                 : 0U;
    const auto max_advance = frames.size() > 1U
                                 ? std::min(height - 1U, static_cast<std::uint32_t>(
                                                             std::floor(static_cast<double>(height) *
                                                                        (1.0 - options.minimum_overlap_ratio))))
                                 : 0U;
    if (frames.size() > 1U && min_advance > max_advance) {
        return invalid_input("Frame height is too small for the configured overlap search range.");
    }

    for (std::size_t i = 1U; i < frames.size(); ++i) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const auto& previous = frames[i - 1U];
        const auto& current = frames[i];
        const auto& previous_thumb = thumbnails[i - 1U];
        const auto& current_thumb = thumbnails[i];
        const auto previous_plane = plane_of(previous_thumb);
        const auto current_plane = plane_of(current_thumb);

        ScrollFrameAlignment alignment;
        alignment.previous_frame_index = i - 1U;
        alignment.frame_index = i;

        bool was_cancelled = false;
        const auto same_position_error = translation_error(previous_plane, current_plane, 0, 0, 1U, 1U,
                                                            cancellation, was_cancelled);
        if (was_cancelled || cancellation.stop_requested()) {
            return cancelled();
        }
        bool exact_or_near_duplicate = same_position_error <= options.duplicate_similarity_threshold;
        if (!exact_or_near_duplicate && fingerprints[i] == fingerprints[i - 1U] &&
            same_thumbnail(previous_thumb, current_thumb)) {
            exact_or_near_duplicate = true;
        }

        if (exact_or_near_duplicate) {
            alignment.duplicate_section = true;
            alignment.collapsed_as_duplicate = true;
            alignment.duplicate_of_frame = i - 1U;
            alignment.alignment_confidence = std::clamp(1.0 - same_position_error / 255.0, 0.0, 1.0);
            alignment.mean_absolute_luminance_error = same_position_error;
            alignment.seam_row_in_current_frame = height / 2U;
            duplicate_frames[i] = true;
            placements[i] = placements[i - 1U];
            report.alignments.push_back(alignment);
            continue;
        }

        const auto min_thumb_advance = std::max(1U, (min_advance + current_thumb.scale_y - 1U) /
                                                         current_thumb.scale_y);
        const auto max_thumb_advance = std::min(current_thumb.height - 1U, max_advance / current_thumb.scale_y);
        const auto thumb_dy_min = static_cast<std::int32_t>(min_thumb_advance);
        const auto thumb_dy_max = static_cast<std::int32_t>(std::max(min_thumb_advance, max_thumb_advance));
        const auto thumb_dx_limit = std::min({12U,
                                              (options.maximum_horizontal_shift_pixels + current_thumb.scale_x - 1U) /
                                                  current_thumb.scale_x,
                                              current_thumb.width - 1U});
        std::vector<Match> candidates;
        const auto dy_count = static_cast<std::size_t>(std::max(0, thumb_dy_max - thumb_dy_min + 1));
        const auto dx_count = static_cast<std::size_t>(thumb_dx_limit * 2U + 1U);
        candidates.reserve(dy_count * dx_count);
        for (auto dy = thumb_dy_min; dy <= thumb_dy_max; ++dy) {
            for (std::int32_t dx = -static_cast<std::int32_t>(thumb_dx_limit);
                 dx <= static_cast<std::int32_t>(thumb_dx_limit); ++dx) {
                const auto full_dx = static_cast<std::int64_t>(dx) * current_thumb.scale_x;
                if (std::abs(full_dx) > options.maximum_horizontal_shift_pixels) {
                    continue;
                }
                const auto error = translation_error(previous_plane, current_plane, dx, dy,
                                                     kThumbnailSampleStep, kThumbnailSampleStep,
                                                     cancellation, was_cancelled);
                if (was_cancelled) {
                    return cancelled();
                }
                if (std::isfinite(error)) {
                    candidates.push_back({dx, dy, error});
                }
            }
        }
        if (candidates.empty()) {
            alignment.requires_review = true;
            report.requires_review = true;
            report.alignments.push_back(alignment);
            placements[i] = placements[i - 1U];
            continue;
        }
        std::sort(candidates.begin(), candidates.end(), [](const Match& left, const Match& right) {
            return left.error < right.error;
        });
        const auto coarse_best = candidates.front();
        auto coarse_second_error = std::numeric_limits<double>::infinity();
        for (std::size_t candidate_index = 1U; candidate_index < candidates.size(); ++candidate_index) {
            const auto& candidate = candidates[candidate_index];
            if (std::abs(candidate.dx - coarse_best.dx) > 2 || std::abs(candidate.dy - coarse_best.dy) > 2) {
                coarse_second_error = candidate.error;
                break;
            }
        }

        const auto centered_dx = static_cast<std::int32_t>(coarse_best.dx *
                                                            static_cast<std::int32_t>(current_thumb.scale_x));
        const auto centered_dy = static_cast<std::int32_t>(coarse_best.dy *
                                                            static_cast<std::int32_t>(current_thumb.scale_y));
        const auto maximum_frame_shift = std::min(options.maximum_horizontal_shift_pixels, width - 1U);
        const auto dx_candidates = refinement_candidates(centered_dx, current_thumb.scale_x,
                                                          -static_cast<std::int32_t>(maximum_frame_shift),
                                                          static_cast<std::int32_t>(maximum_frame_shift));
        const auto dy_candidates = refinement_candidates(centered_dy,
                                                          current_thumb.scale_y,
                                                          static_cast<std::int32_t>(min_advance),
                                                          static_cast<std::int32_t>(max_advance));
        Match best_full;
        const auto sample_x = std::max(1U, width / kFullResolutionSampleTarget);
        const auto sample_y = std::max(1U, height / kFullResolutionSampleTarget);
        for (const auto dy : dy_candidates) {
            for (const auto dx : dx_candidates) {
                const auto error = frame_translation_error(previous, current, dx, dy, sample_x, sample_y,
                                                           cancellation, was_cancelled);
                if (was_cancelled) {
                    return cancelled();
                }
                if (error < best_full.error) {
                    best_full = {dx, dy, error};
                }
            }
        }
        if (!std::isfinite(best_full.error)) {
            alignment.requires_review = true;
            report.requires_review = true;
            report.alignments.push_back(alignment);
            placements[i] = placements[i - 1U];
            continue;
        }

        alignment.horizontal_shift = best_full.dx;
        alignment.vertical_advance = static_cast<std::uint32_t>(best_full.dy);
        alignment.overlap_height = height - alignment.vertical_advance;
        alignment.mean_absolute_luminance_error = best_full.error;
        const auto quality = std::clamp(1.0 - best_full.error / 90.0, 0.0, 1.0);
        const auto ambiguity = std::isfinite(coarse_second_error)
                                   ? std::clamp((coarse_second_error - coarse_best.error) / 16.0, 0.0, 1.0)
                                   : 1.0;
        alignment.alignment_confidence = quality * (0.55 + 0.45 * ambiguity);
        alignment.seam_row_in_current_frame = choose_seam_row(previous, current, best_full.dx,
                                                               alignment.overlap_height, cancellation,
                                                               was_cancelled);
        if (was_cancelled || cancellation.stop_requested()) {
            return cancelled();
        }

        const auto short_advance = static_cast<double>(alignment.vertical_advance) /
                                   static_cast<double>(height) <= options.duplicate_advance_ratio;
        const auto strong_match = best_full.error <= std::max(12.0, options.duplicate_similarity_threshold * 3.0);
        if (short_advance && strong_match) {
            alignment.duplicate_section = true;
            alignment.duplicate_of_frame = i - 1U;
        }
        placements[i].x = placements[i - 1U].x + best_full.dx;
        placements[i].y = placements[i - 1U].y + best_full.dy;
        alignment.requires_review = alignment.alignment_confidence < options.minimum_alignment_confidence ||
                                    best_full.error > 70.0;
        report.requires_review = report.requires_review || alignment.requires_review;
        report.alignments.push_back(alignment);
    }

    if (report.requires_review) {
        return report;
    }
    std::vector<std::uint32_t> seam_rows;
    seam_rows.reserve(report.alignments.size());
    for (const auto& alignment : report.alignments) {
        seam_rows.push_back(alignment.seam_row_in_current_frame);
    }
    auto rendered = render_aligned_frames(frames, placements, duplicate_frames, seam_rows,
                                          options.maximum_output_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&rendered)) return *error;
    report.rendered_frame_count = frames.size() - static_cast<std::size_t>(std::count(
        duplicate_frames.begin(), duplicate_frames.end(), static_cast<std::uint8_t>(1U)));
    report.image = std::get<StitchedScrollImage>(std::move(rendered));
    return report;
}

OperationResult<StitchedScrollImage>
rerender_scroll_capture_with_seams(std::span<const ScrollCaptureFrameView> frames,
                                   const ScrollCaptureStitchReport& alignment,
                                   std::span<const std::uint32_t> seam_rows_in_current_frames,
                                   std::size_t maximum_output_bytes,
                                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (frames.empty() || frames.size() > kScrollStitcherMaximumFrames ||
        frames.size() != alignment.input_frame_count || alignment.requires_review ||
        alignment.alignments.size() != frames.size() - 1U ||
        seam_rows_in_current_frames.size() != alignment.alignments.size() ||
        maximum_output_bytes == 0U || maximum_output_bytes > kScrollStitcherMaximumOutputBytes) {
        return invalid_input("Seam correction requires a successful bounded alignment with one selected row per join.");
    }

    std::size_t total_input_bytes = 0U;
    const auto width = frames.front().width;
    const auto height = frames.front().height;
    for (const auto& frame : frames) {
        if (cancellation.stop_requested()) return cancelled();
        auto size_result = required_frame_bytes(frame);
        if (const auto* error = std::get_if<OperationError>(&size_result)) return *error;
        const auto size = std::get<std::size_t>(size_result);
        if (size > kScrollStitcherMaximumInputBytes - total_input_bytes) {
            return invalid_input("Combined capture frame data exceeds the 512 MiB input limit.");
        }
        total_input_bytes += size;
        if (frame.width != width || frame.height != height) {
            return invalid_input("All ordered capture frames must have identical width and height.");
        }
    }

    std::vector<FramePlacement> placements(frames.size());
    std::vector<std::uint8_t> duplicate_frames(frames.size(), 0U);
    for (std::size_t i = 1U; i < frames.size(); ++i) {
        const auto& join = alignment.alignments[i - 1U];
        if (join.previous_frame_index != i - 1U || join.frame_index != i || join.requires_review) {
            return invalid_input("A seam cannot be changed while its join remains uncertain or inconsistent.");
        }
        if (join.collapsed_as_duplicate) {
            if (!join.duplicate_section || join.vertical_advance != 0U || join.overlap_height != 0U) {
                return invalid_input("Collapsed duplicate-frame seam data is inconsistent.");
            }
            duplicate_frames[i] = 1U;
            placements[i] = placements[i - 1U];
            continue;
        }
        if (join.vertical_advance == 0U || join.vertical_advance >= height ||
            join.overlap_height != height - join.vertical_advance ||
            std::abs(static_cast<std::int64_t>(join.horizontal_shift)) >
                static_cast<std::int64_t>(kScrollStitcherMaximumFrameDimension) ||
            seam_rows_in_current_frames[i - 1U] > join.overlap_height) {
            return invalid_input("A selected seam row or its alignment falls outside the overlap bounds.");
        }
        placements[i].x = placements[i - 1U].x + join.horizontal_shift;
        placements[i].y = placements[i - 1U].y + join.vertical_advance;
    }
    return render_aligned_frames(frames, placements, duplicate_frames,
                                 seam_rows_in_current_frames, maximum_output_bytes, cancellation);
}

OperationResult<ScrollCaptureStitchReport>
capture_and_stitch_scroll(ScrollCaptureFrameProvider& provider, const ScrollStitchOptions& options,
                          std::stop_token cancellation) {
    if (!valid_options(options)) {
        return invalid_input("Scrolling stitch options exceed their supported ranges or contain invalid ratios.");
    }
    std::vector<OwnedScrollCaptureFrame> owned_frames;
    owned_frames.reserve(options.maximum_frames);
    std::size_t total_input_bytes = 0U;
    bool provider_finished = false;
    for (std::size_t i = 0U; i < options.maximum_frames; ++i) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        auto next_result = provider.capture_next_frame(i, cancellation);
        if (const auto* error = std::get_if<OperationError>(&next_result)) {
            return *error;
        }
        auto next = std::get<std::optional<OwnedScrollCaptureFrame>>(std::move(next_result));
        if (!next) {
            provider_finished = true;
            break;
        }
        auto size_result = required_owned_frame_bytes(*next);
        if (const auto* error = std::get_if<OperationError>(&size_result)) {
            return *error;
        }
        const auto size = std::get<std::size_t>(size_result);
        if (size > kScrollStitcherMaximumInputBytes - total_input_bytes) {
            return invalid_input("Combined captured frame data exceeds the 512 MiB input limit.");
        }
        total_input_bytes += size;
        owned_frames.push_back(std::move(*next));
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }
    if (owned_frames.empty()) {
        return invalid_input("The capture provider returned no frames.");
    }

    std::vector<ScrollCaptureFrameView> views;
    views.reserve(owned_frames.size());
    for (const auto& frame : owned_frames) {
        views.push_back({std::span<const std::uint8_t>(frame.pixels.data(), frame.pixels.size()),
                         frame.width, frame.height, frame.row_stride, frame.pixel_format});
    }
    auto result = stitch_scroll_capture_frames(views, options, cancellation);
    if (auto* report = std::get_if<ScrollCaptureStitchReport>(&result)) {
        report->capture_frame_limit_reached =
            !provider_finished && owned_frames.size() == options.maximum_frames;
    }
    return result;
}

OperationResult<PdfRasterExportPlan> make_scroll_pdf_export_plan(const StitchedScrollImage& image,
                                                                 const PdfRasterExportOptions& options,
                                                                 std::stop_token cancellation) {
    if (!valid_stitched_image(image)) {
        return invalid_input("PDF page planning requires a valid bounded RGBA8 stitched image.");
    }
    if (!std::isfinite(options.page_width_points) || !std::isfinite(options.page_height_points) ||
        !std::isfinite(options.margin_points) || !std::isfinite(options.overlap_points) ||
        options.page_width_points <= 0.0 || options.page_width_points > 20'000.0 ||
        options.page_height_points <= 0.0 || options.page_height_points > 20'000.0 ||
        options.margin_points < 0.0 || options.margin_points > 10'000.0 || options.overlap_points < 0.0 ||
        options.overlap_points > 20'000.0 || options.maximum_pages == 0U ||
        options.maximum_pages > kScrollStitcherMaximumPdfPages) {
        return invalid_input("PDF page-plan dimensions, overlap, margin, and page cap must be within valid ranges.");
    }
    const auto content_width_points = options.page_width_points - 2.0 * options.margin_points;
    const auto content_height_points = options.page_height_points - 2.0 * options.margin_points;
    if (content_width_points < 1.0 || content_height_points < 1.0 ||
        options.overlap_points >= content_height_points) {
        return invalid_input("PDF margins leave no usable page content area.");
    }
    const auto pixels_to_points = content_width_points / static_cast<double>(image.width);
    const auto source_height_exact = content_height_points / pixels_to_points;
    if (!std::isfinite(source_height_exact) || source_height_exact < 1.0) {
        return invalid_input("PDF page width leaves less than one source row per page.");
    }
    const auto page_source_height = source_height_exact >= image.height
                                        ? image.height
                                        : std::max(1U, static_cast<std::uint32_t>(std::floor(source_height_exact)));
    const auto source_overlap_exact = std::ceil(options.overlap_points / pixels_to_points);
    if (!std::isfinite(source_overlap_exact) ||
        source_overlap_exact > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        return invalid_input("PDF overlap is too large to represent in source pixels.");
    }
    const auto source_overlap = static_cast<std::uint32_t>(source_overlap_exact);
    if (source_overlap >= page_source_height) {
        return invalid_input("PDF page overlap must be smaller than the source rows that fit on a page.");
    }
    const auto advance = page_source_height - source_overlap;

    PdfRasterExportPlan plan;
    plan.image_width = image.width;
    plan.image_height = image.height;
    plan.source_pixels_to_points = pixels_to_points;
    plan.pages.reserve(std::min<std::size_t>(options.maximum_pages,
                                             (static_cast<std::size_t>(image.height) + advance - 1U) / advance));
    std::uint32_t source_y = 0U;
    while (source_y < image.height) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        if (plan.pages.size() >= options.maximum_pages) {
            return invalid_input("PDF page plan exceeds the configured page count limit.");
        }
        const auto source_height = std::min(page_source_height, image.height - source_y);
        PdfRasterPageSlice page;
        page.page_index = plan.pages.size();
        page.source_x = 0U;
        page.source_y = source_y;
        page.source_width = image.width;
        page.source_height = source_height;
        page.page_width_points = options.page_width_points;
        page.page_height_points = options.page_height_points;
        page.content_x_points = options.margin_points;
        page.content_y_points = options.margin_points;
        page.content_width_points = content_width_points;
        page.content_height_points = static_cast<double>(source_height) * pixels_to_points;
        plan.pages.push_back(page);
        if (source_y + source_height >= image.height) {
            break;
        }
        source_y += advance;
    }
    return plan;
}

std::string_view to_string(ScrollCapturePixelFormat format) noexcept {
    switch (format) {
    case ScrollCapturePixelFormat::luminance8:
        return "luminance8";
    case ScrollCapturePixelFormat::rgb24:
        return "rgb24";
    case ScrollCapturePixelFormat::bgr24:
        return "bgr24";
    case ScrollCapturePixelFormat::rgba32:
        return "rgba32";
    case ScrollCapturePixelFormat::bgra32:
        return "bgra32";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
