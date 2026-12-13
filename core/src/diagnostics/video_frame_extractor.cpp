// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/video_frame_extractor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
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

constexpr std::size_t kPpmHeaderMaximumBytes = 64U;
constexpr std::uint32_t kContactLabelHeight = 16U;
constexpr std::size_t kSceneGridWidth = 32U;
constexpr std::size_t kSceneGridHeight = 32U;
constexpr std::size_t kHardMaximumTotalDecodedBytes = 1U << 30U;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool cancelled(std::stop_token token) noexcept {
    return token.stop_requested();
}

[[nodiscard]] std::string timestamp_label(std::uint64_t timestamp_ms) {
    const auto hours = timestamp_ms / 3'600'000U;
    const auto minutes = (timestamp_ms / 60'000U) % 60U;
    const auto seconds = (timestamp_ms / 1'000U) % 60U;
    const auto millis = timestamp_ms % 1'000U;
    std::string result;
    const auto append_number = [&result](std::uint64_t value, std::size_t width) {
        std::array<char, 24U> digits{};
        std::size_t count = 0U;
        do {
            digits[count++] = static_cast<char>('0' + value % 10U);
            value /= 10U;
        } while (value != 0U && count < digits.size());
        const auto digit_count = count;
        for (std::size_t padding = digit_count; padding < width; ++padding) {
            result.push_back('0');
        }
        while (count != 0U) {
            result.push_back(digits[--count]);
        }
    };
    append_number(hours, 2U);
    result.push_back(':');
    append_number(minutes, 2U);
    result.push_back(':');
    append_number(seconds, 2U);
    result.push_back('.');
    append_number(millis, 3U);
    return result;
}

[[nodiscard]] std::array<std::uint8_t, 7U> glyph(char value) noexcept {
    switch (value) {
    case '0': return {14U, 17U, 19U, 21U, 25U, 17U, 14U};
    case '1': return {4U, 12U, 4U, 4U, 4U, 4U, 14U};
    case '2': return {14U, 17U, 1U, 2U, 4U, 8U, 31U};
    case '3': return {30U, 1U, 1U, 14U, 1U, 1U, 30U};
    case '4': return {2U, 6U, 10U, 18U, 31U, 2U, 2U};
    case '5': return {31U, 16U, 16U, 30U, 1U, 1U, 30U};
    case '6': return {6U, 8U, 16U, 30U, 17U, 17U, 14U};
    case '7': return {31U, 1U, 2U, 4U, 8U, 8U, 8U};
    case '8': return {14U, 17U, 17U, 14U, 17U, 17U, 14U};
    case '9': return {14U, 17U, 17U, 15U, 1U, 2U, 12U};
    case ':': return {0U, 4U, 4U, 0U, 4U, 4U, 0U};
    case '.': return {0U, 0U, 0U, 0U, 0U, 4U, 4U};
    default: return {};
    }
}

[[nodiscard]] bool valid_rgb24_frame(const VideoFrame& frame, std::size_t maximum_bytes) noexcept {
    if (frame.width == 0U || frame.height == 0U ||
        frame.width > std::numeric_limits<std::size_t>::max() / 3U) {
        return false;
    }
    const auto row_bytes = static_cast<std::size_t>(frame.width) * 3U;
    if (frame.height > std::numeric_limits<std::size_t>::max() / row_bytes) {
        return false;
    }
    const auto expected = row_bytes * frame.height;
    return expected <= maximum_bytes && expected == frame.rgb24.size();
}

[[nodiscard]] std::string ppm_header(std::uint32_t width, std::uint32_t height) {
    return "P6\n" + std::to_string(width) + " " + std::to_string(height) + "\n255\n";
}

[[nodiscard]] std::string frame_to_ppm(const VideoFrame& frame) {
    auto output = ppm_header(frame.width, frame.height);
    output.append(reinterpret_cast<const char*>(frame.rgb24.data()), frame.rgb24.size());
    return output;
}

[[nodiscard]] double sample_luminance(const VideoFrame& frame, std::size_t gx, std::size_t gy) noexcept {
    const auto x = std::min<std::uint64_t>(frame.width - 1U,
        (static_cast<std::uint64_t>(gx) * frame.width) / kSceneGridWidth);
    const auto y = std::min<std::uint64_t>(frame.height - 1U,
        (static_cast<std::uint64_t>(gy) * frame.height) / kSceneGridHeight);
    const auto index = (static_cast<std::size_t>(y) * frame.width + static_cast<std::size_t>(x)) * 3U;
    const auto red = frame.rgb24[index];
    const auto green = frame.rgb24[index + 1U];
    const auto blue = frame.rgb24[index + 2U];
    return (0.2126 * red) + (0.7152 * green) + (0.0722 * blue);
}

[[nodiscard]] double luminance_difference(const VideoFrame& left, const VideoFrame& right) noexcept {
    double total = 0.0;
    for (std::size_t y = 0U; y < kSceneGridHeight; ++y) {
        for (std::size_t x = 0U; x < kSceneGridWidth; ++x) {
            total += std::abs(sample_luminance(left, x, y) - sample_luminance(right, x, y));
        }
    }
    return total / static_cast<double>(kSceneGridWidth * kSceneGridHeight);
}

[[nodiscard]] OperationResult<bool> validate_output_directory(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
        return failure(OperationErrorCode::invalid_input,
                       "The output path must be an existing ordinary directory, not a symlink.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_new_file_paths(const std::filesystem::path& output_directory,
                                                             const std::vector<std::string>& filenames) {
    for (const auto& filename : filenames) {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(output_directory / filename, error);
        if (!error && std::filesystem::exists(status)) {
            return failure(OperationErrorCode::io_error,
                           "An output already exists; no existing file will be replaced: " + filename);
        }
        if (error && error != std::errc::no_such_file_or_directory) {
            return failure(OperationErrorCode::io_error, "Could not inspect an output path: " + filename);
        }
    }
    return true;
}

[[nodiscard]] OperationResult<bool> write_new_file(const std::filesystem::path& path, std::string_view bytes) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return failure(GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                           ? OperationErrorCode::io_error : OperationErrorCode::permission_denied,
                       "Could not exclusively create output file: " + path.filename().string());
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            success = false;
            break;
        }
        offset += written;
    }
    if (CloseHandle(file) == 0) {
        success = false;
    }
    if (!success) {
        (void)DeleteFileW(path.c_str());
        return failure(OperationErrorCode::io_error, "Could not fully write output file: " + path.filename().string());
    }
#else
    const int descriptor = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL
#ifdef O_NOFOLLOW
                                | O_NOFOLLOW
#endif
                                , S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        return failure(errno == EEXIST ? OperationErrorCode::io_error : OperationErrorCode::permission_denied,
                       "Could not exclusively create output file: " + path.filename().string());
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto written = write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) {
                continue;
            }
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (close(descriptor) != 0) {
        success = false;
    }
    if (!success) {
        (void)unlink(path.c_str());
        return failure(OperationErrorCode::io_error, "Could not fully write output file: " + path.filename().string());
    }
#endif
    return true;
}

[[nodiscard]] std::string frame_filename(std::uint64_t timestamp_ms) {
    return "frame-" + std::to_string(timestamp_ms) + "ms.ppm";
}

void remove_created_files(const std::filesystem::path& directory, const std::vector<std::string>& filenames) noexcept {
    for (const auto& filename : filenames) {
        std::error_code ignored;
        (void)std::filesystem::remove(directory / filename, ignored);
    }
}

[[nodiscard]] OperationResult<bool> validate_metadata(const VideoFrameMetadata& metadata) {
    if (metadata.duration_ms == 0U || metadata.duration_ms > kVideoFrameHardMaximumDurationMs ||
        metadata.width == 0U || metadata.height == 0U || metadata.width > 65'536U || metadata.height > 65'536U ||
        metadata.container_format.size() > 256U || metadata.video_codec.size() > 256U) {
        return failure(OperationErrorCode::invalid_input, "The decoder returned invalid or out-of-bounds video metadata.");
    }
    return true;
}

} // namespace

OperationResult<std::vector<std::uint64_t>>
plan_video_frame_timestamps(std::uint64_t duration_ms, std::span<const std::uint64_t> timestamps_ms,
                            std::optional<std::uint64_t> interval_ms, std::size_t maximum_frames) {
    if (duration_ms == 0U || duration_ms > kVideoFrameHardMaximumDurationMs || maximum_frames == 0U ||
        maximum_frames > kVideoFrameHardMaximumFrames || timestamps_ms.size() > maximum_frames ||
        (!timestamps_ms.empty() && timestamps_ms.size() > kVideoFrameHardMaximumFrames)) {
        return failure(OperationErrorCode::invalid_input, "Timestamp plan inputs exceed supported bounds.");
    }
    if (interval_ms && *interval_ms == 0U) {
        return failure(OperationErrorCode::invalid_input, "Frame interval must be greater than zero.");
    }
    if (timestamps_ms.empty() && !interval_ms) {
        return failure(OperationErrorCode::invalid_input, "Specify timestamps, an interval, or both.");
    }
    std::set<std::uint64_t> unique;
    for (const auto timestamp : timestamps_ms) {
        if (timestamp >= duration_ms) {
            return failure(OperationErrorCode::invalid_input, "A requested timestamp lies outside the video duration.");
        }
        unique.insert(timestamp);
    }
    if (interval_ms) {
        const auto interval_count = ((duration_ms - 1U) / *interval_ms) + 1U;
        if (interval_count > maximum_frames) {
            return failure(OperationErrorCode::invalid_input, "The timestamp plan exceeds the maximum frame count.");
        }
        for (std::uint64_t timestamp = 0U; timestamp < duration_ms;) {
            unique.insert(timestamp);
            if (unique.size() > maximum_frames) {
                return failure(OperationErrorCode::invalid_input, "The timestamp plan exceeds the maximum frame count.");
            }
            if (*interval_ms > std::numeric_limits<std::uint64_t>::max() - timestamp) {
                break;
            }
            timestamp += *interval_ms;
        }
    }
    if (unique.empty() || unique.size() > maximum_frames) {
        return failure(OperationErrorCode::invalid_input, "The timestamp plan is empty or exceeds its frame limit.");
    }
    return std::vector<std::uint64_t>(unique.begin(), unique.end());
}

OperationResult<std::vector<VideoSceneChangeSuggestion>>
suggest_video_scene_changes(std::span<const VideoFrame> sampled_frames, double threshold,
                            std::uint64_t minimum_gap_ms, std::size_t maximum_suggestions) {
    if (!std::isfinite(threshold) || threshold < 0.0 || threshold > 255.0 || maximum_suggestions == 0U ||
        maximum_suggestions > kVideoFrameHardMaximumSceneSamples || sampled_frames.size() > kVideoFrameHardMaximumSceneSamples) {
        return failure(OperationErrorCode::invalid_input, "Scene-change options exceed supported bounds.");
    }
    std::vector<VideoSceneChangeSuggestion> suggestions;
    for (std::size_t index = 0U; index < sampled_frames.size(); ++index) {
        const auto& frame = sampled_frames[index];
        if (!valid_rgb24_frame(frame, kVideoFrameHardMaximumFrameBytes)) {
            return failure(OperationErrorCode::invalid_input, "A sampled frame is not a bounded packed RGB24 image.");
        }
        if (index == 0U) {
            continue;
        }
        if (frame.timestamp_ms <= sampled_frames[index - 1U].timestamp_ms) {
            return failure(OperationErrorCode::invalid_input, "Scene samples must be strictly timestamp ordered.");
        }
        const double score = luminance_difference(sampled_frames[index - 1U], frame);
        const bool outside_gap = suggestions.empty() || frame.timestamp_ms - suggestions.back().timestamp_ms >= minimum_gap_ms;
        if (score >= threshold && outside_gap) {
            suggestions.push_back({frame.timestamp_ms, score});
            if (suggestions.size() > maximum_suggestions) {
                return failure(OperationErrorCode::invalid_input, "Scene suggestions exceed the requested maximum.");
            }
        }
    }
    return suggestions;
}

OperationResult<std::string>
render_video_contact_sheet_ppm(std::span<const VideoFrame> frames, std::size_t columns,
                               std::uint32_t tile_width, std::uint32_t tile_height,
                               std::size_t maximum_bytes) {
    if (frames.empty() || frames.size() > kVideoFrameHardMaximumFrames || columns == 0U || columns > 64U ||
        tile_width < 32U || tile_width > 4'096U || tile_height < 32U || tile_height > 4'096U ||
        maximum_bytes == 0U || maximum_bytes > kVideoFrameHardMaximumContactSheetBytes) {
        return failure(OperationErrorCode::invalid_input, "Contact-sheet options exceed supported bounds.");
    }
    for (const auto& frame : frames) {
        if (!valid_rgb24_frame(frame, kVideoFrameHardMaximumFrameBytes)) {
            return failure(OperationErrorCode::invalid_input, "A contact-sheet frame is not a bounded packed RGB24 image.");
        }
    }
    const auto actual_columns = std::min(columns, frames.size());
    const auto rows = (frames.size() + actual_columns - 1U) / actual_columns;
    const std::uint64_t sheet_width = static_cast<std::uint64_t>(actual_columns) * tile_width;
    const std::uint64_t tile_height_with_label = static_cast<std::uint64_t>(tile_height) + kContactLabelHeight;
    const std::uint64_t sheet_height = static_cast<std::uint64_t>(rows) * tile_height_with_label;
    if (sheet_width > 65'536U || sheet_height > 65'536U ||
        sheet_width * sheet_height > std::numeric_limits<std::size_t>::max() / 3U) {
        return failure(OperationErrorCode::invalid_input, "Contact-sheet dimensions exceed supported limits.");
    }
    const auto pixel_bytes = static_cast<std::size_t>(sheet_width * sheet_height * 3U);
    if (pixel_bytes > maximum_bytes || pixel_bytes > std::numeric_limits<std::size_t>::max() - kPpmHeaderMaximumBytes) {
        return failure(OperationErrorCode::invalid_input, "Contact sheet exceeds its configured byte limit.");
    }
    std::string output = ppm_header(static_cast<std::uint32_t>(sheet_width), static_cast<std::uint32_t>(sheet_height));
    if (output.size() > maximum_bytes - pixel_bytes) {
        return failure(OperationErrorCode::invalid_input, "Contact sheet exceeds its configured byte limit.");
    }
    const auto pixel_start = output.size();
    output.resize(pixel_start + pixel_bytes, '\0');
    const auto put_pixel = [&](std::uint32_t x, std::uint32_t y, std::uint8_t red, std::uint8_t green,
                               std::uint8_t blue) {
        const auto index = pixel_start + (static_cast<std::size_t>(y) * static_cast<std::size_t>(sheet_width) + x) * 3U;
        output[index] = static_cast<char>(red);
        output[index + 1U] = static_cast<char>(green);
        output[index + 2U] = static_cast<char>(blue);
    };
    for (std::size_t frame_index = 0U; frame_index < frames.size(); ++frame_index) {
        const auto& frame = frames[frame_index];
        const auto column = static_cast<std::uint32_t>(frame_index % actual_columns);
        const auto row = static_cast<std::uint32_t>(frame_index / actual_columns);
        const auto origin_x = column * tile_width;
        const auto origin_y = row * static_cast<std::uint32_t>(tile_height_with_label);
        for (std::uint32_t y = 0U; y < tile_height; ++y) {
            for (std::uint32_t x = 0U; x < tile_width; ++x) {
                put_pixel(origin_x + x, origin_y + y, 24U, 26U, 30U);
            }
        }
        for (std::uint32_t y = 0U; y < kContactLabelHeight; ++y) {
            for (std::uint32_t x = 0U; x < tile_width; ++x) {
                put_pixel(origin_x + x, origin_y + tile_height + y, 10U, 10U, 10U);
            }
        }
        const bool width_limited = static_cast<std::uint64_t>(frame.width) * tile_height <=
                                   static_cast<std::uint64_t>(frame.height) * tile_width;
        const auto scaled_width = width_limited ? tile_width : static_cast<std::uint32_t>(
            std::max<std::uint64_t>(1U, (static_cast<std::uint64_t>(frame.width) * tile_height) / frame.height));
        const auto scaled_height = width_limited ? static_cast<std::uint32_t>(
            std::max<std::uint64_t>(1U, (static_cast<std::uint64_t>(frame.height) * tile_width) / frame.width)) : tile_height;
        const auto image_origin_x = origin_x + (tile_width - scaled_width) / 2U;
        const auto image_origin_y = origin_y + (tile_height - scaled_height) / 2U;
        for (std::uint32_t y = 0U; y < scaled_height; ++y) {
            const auto source_y = static_cast<std::uint32_t>((static_cast<std::uint64_t>(y) * frame.height) / scaled_height);
            for (std::uint32_t x = 0U; x < scaled_width; ++x) {
                const auto source_x = static_cast<std::uint32_t>((static_cast<std::uint64_t>(x) * frame.width) / scaled_width);
                const auto source_index = (static_cast<std::size_t>(source_y) * frame.width + source_x) * 3U;
                put_pixel(image_origin_x + x, image_origin_y + y, frame.rgb24[source_index],
                          frame.rgb24[source_index + 1U], frame.rgb24[source_index + 2U]);
            }
        }
        const auto label = timestamp_label(frame.timestamp_ms);
        const std::uint32_t text_width = static_cast<std::uint32_t>(label.size() * 6U - 1U);
        const auto text_start_x = origin_x + (tile_width > text_width ? (tile_width - text_width) / 2U : 0U);
        const auto text_start_y = origin_y + tile_height + 4U;
        for (std::size_t character = 0U; character < label.size(); ++character) {
            const auto rows_glyph = glyph(label[character]);
            for (std::size_t gy = 0U; gy < rows_glyph.size(); ++gy) {
                for (std::size_t gx = 0U; gx < 5U; ++gx) {
                    const auto label_x = character * 6U + gx;
                    if (label_x < tile_width && (rows_glyph[gy] & (1U << (4U - gx))) != 0U) {
                        put_pixel(text_start_x + static_cast<std::uint32_t>(character * 6U + gx),
                                  text_start_y + static_cast<std::uint32_t>(gy), 240U, 240U, 240U);
                    }
                }
            }
        }
    }
    return output;
}

OperationResult<VideoFrameExtractionReport>
extract_video_frames(const VideoFrameExtractionOptions& options, const VideoFrameDecoder* decoder,
                    std::stop_token cancellation) {
    std::vector<std::string> created_names;
    try {
        if (decoder == nullptr || !decoder->probe || !decoder->decode_rgb24) {
            return failure(OperationErrorCode::unsupported,
                           "Video decoding is unavailable: provide a codec backend implementing probe and RGB24 frame decoding.");
        }
        if (cancelled(cancellation)) {
            return failure(OperationErrorCode::cancelled, "Video frame extraction was cancelled.");
        }
        if (options.maximum_input_file_bytes == 0U || options.maximum_input_file_bytes > (64ULL << 30U) ||
            options.maximum_frame_bytes == 0U || options.maximum_frame_bytes > kVideoFrameHardMaximumFrameBytes ||
            options.maximum_total_decoded_bytes == 0U || options.maximum_total_decoded_bytes > kHardMaximumTotalDecodedBytes ||
            options.maximum_frames == 0U ||
            options.maximum_frames > kVideoFrameHardMaximumFrames || options.maximum_scene_samples == 0U ||
            options.maximum_scene_samples > kVideoFrameHardMaximumSceneSamples) {
            return failure(OperationErrorCode::invalid_input, "Video extraction limits exceed supported bounds.");
        }
        if (decoder->backend_name.size() > 256U) {
            return failure(OperationErrorCode::invalid_input, "The decoder backend name exceeds its size limit.");
        }
        std::error_code fs_error;
        const auto input_status = std::filesystem::symlink_status(options.input_file, fs_error);
        if (fs_error || !std::filesystem::is_regular_file(input_status) || std::filesystem::is_symlink(input_status)) {
            return failure(OperationErrorCode::invalid_input, "The input must be an existing ordinary video file, not a symlink.");
        }
        const auto input_bytes = std::filesystem::file_size(options.input_file, fs_error);
        if (fs_error) {
            return failure(OperationErrorCode::io_error, "Could not read the video input file size.");
        }
        if (input_bytes > options.maximum_input_file_bytes) {
            return failure(OperationErrorCode::invalid_input, "The video input exceeds its configured byte limit.");
        }
        const auto output_directory_result = validate_output_directory(options.output_directory);
        if (std::holds_alternative<OperationError>(output_directory_result)) {
            return std::get<OperationError>(output_directory_result);
        }

        auto metadata_result = decoder->probe(options.input_file, options.maximum_input_file_bytes, cancellation);
        if (std::holds_alternative<OperationError>(metadata_result)) {
            return std::get<OperationError>(metadata_result);
        }
        auto metadata = std::get<VideoFrameMetadata>(std::move(metadata_result));
        const auto metadata_validation = validate_metadata(metadata);
        if (std::holds_alternative<OperationError>(metadata_validation)) {
            return std::get<OperationError>(metadata_validation);
        }

        const auto extraction_plan_result = plan_video_frame_timestamps(metadata.duration_ms, options.timestamps_ms,
                                                                        options.interval_ms, options.maximum_frames);
        if (std::holds_alternative<OperationError>(extraction_plan_result)) {
            return std::get<OperationError>(extraction_plan_result);
        }
        auto extraction_plan = std::get<std::vector<std::uint64_t>>(std::move(extraction_plan_result));
        if (options.suggest_scene_changes && (!std::isfinite(options.scene_change_threshold) ||
            options.scene_change_threshold < 0.0 || options.scene_change_threshold > 255.0 ||
            options.scene_sample_interval_ms == 0U)) {
            return failure(OperationErrorCode::invalid_input, "Scene-change sampling options are invalid.");
        }

        std::vector<std::uint64_t> scene_times;
        if (options.suggest_scene_changes) {
            const auto count = ((metadata.duration_ms - 1U) / options.scene_sample_interval_ms) + 1U;
            if (count > options.maximum_scene_samples) {
                return failure(OperationErrorCode::invalid_input, "Scene sampling would exceed its configured sample limit.");
            }
            scene_times.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t timestamp = 0U; timestamp < metadata.duration_ms;) {
                scene_times.push_back(timestamp);
                if (options.scene_sample_interval_ms > std::numeric_limits<std::uint64_t>::max() - timestamp) {
                    break;
                }
                timestamp += options.scene_sample_interval_ms;
            }
        }
        std::set<std::uint64_t> decode_times(extraction_plan.begin(), extraction_plan.end());
        decode_times.insert(scene_times.begin(), scene_times.end());
        if (decode_times.size() > options.maximum_frames + options.maximum_scene_samples) {
            return failure(OperationErrorCode::invalid_input, "Combined extraction and scene sampling exceeds its bounded frame count.");
        }

        VideoFrameDecodeLimits decode_limits;
        decode_limits.maximum_frame_bytes = options.maximum_frame_bytes;
        std::map<std::uint64_t, VideoFrame> decoded_frames;
        std::size_t decoded_bytes = 0U;
        for (const auto requested_time : decode_times) {
            if (cancelled(cancellation)) {
                return failure(OperationErrorCode::cancelled, "Video frame extraction was cancelled.");
            }
            auto frame_result = decoder->decode_rgb24(options.input_file, requested_time, decode_limits, cancellation);
            if (std::holds_alternative<OperationError>(frame_result)) {
                return std::get<OperationError>(frame_result);
            }
            auto frame = std::get<VideoFrame>(std::move(frame_result));
            if (frame.width > decode_limits.maximum_width || frame.height > decode_limits.maximum_height ||
                !valid_rgb24_frame(frame, options.maximum_frame_bytes) || frame.timestamp_ms > metadata.duration_ms) {
                return failure(OperationErrorCode::invalid_input, "The decoder returned an invalid, oversized, or out-of-range RGB24 frame.");
            }
            if (frame.rgb24.size() > options.maximum_total_decoded_bytes - std::min(decoded_bytes, options.maximum_total_decoded_bytes)) {
                return failure(OperationErrorCode::invalid_input, "Decoded frame data exceeds its configured aggregate byte limit.");
            }
            decoded_bytes += frame.rgb24.size();
            decoded_frames.emplace(requested_time, std::move(frame));
        }

        std::vector<VideoSceneChangeSuggestion> suggestions;
        if (options.suggest_scene_changes) {
            for (std::size_t index = 1U; index < scene_times.size(); ++index) {
                const auto timestamp = scene_times[index];
                const auto& previous = decoded_frames.at(scene_times[index - 1U]);
                const auto& current = decoded_frames.at(timestamp);
                const double score = luminance_difference(previous, current);
                const bool outside_gap = suggestions.empty() ||
                    timestamp - suggestions.back().timestamp_ms >= options.minimum_scene_change_gap_ms;
                if (score >= options.scene_change_threshold && outside_gap) {
                    suggestions.push_back({timestamp, score});
                }
            }
        }

        std::vector<VideoFrame> selected_frames;
        std::vector<std::uint64_t> decoded_timestamps;
        selected_frames.reserve(extraction_plan.size());
        decoded_timestamps.reserve(extraction_plan.size());
        for (const auto timestamp : extraction_plan) {
            auto& frame = decoded_frames.at(timestamp);
            decoded_timestamps.push_back(frame.timestamp_ms);
            frame.timestamp_ms = timestamp;
            selected_frames.push_back(std::move(frame));
        }

        auto sheet_result = render_video_contact_sheet_ppm(selected_frames, options.contact_sheet_columns,
                                                            options.contact_sheet_tile_width,
                                                            options.contact_sheet_tile_height,
                                                            options.maximum_contact_sheet_bytes);
        if (std::holds_alternative<OperationError>(sheet_result)) {
            return std::get<OperationError>(sheet_result);
        }
        auto sheet = std::get<std::string>(std::move(sheet_result));
        std::vector<std::string> output_names;
        output_names.reserve(selected_frames.size() + 1U);
        for (const auto timestamp : extraction_plan) {
            output_names.push_back(frame_filename(timestamp));
        }
        output_names.emplace_back("contact-sheet.ppm");
        const auto output_validation = validate_new_file_paths(options.output_directory, output_names);
        if (std::holds_alternative<OperationError>(output_validation)) {
            return std::get<OperationError>(output_validation);
        }

        created_names.reserve(output_names.size());
        VideoFrameExtractionReport report;
        report.extracted_frames.reserve(selected_frames.size());
        report.metadata = std::move(metadata);
        report.decoder_backend = decoder->backend_name;
        for (std::size_t index = 0U; index < selected_frames.size(); ++index) {
            if (cancelled(cancellation)) {
                remove_created_files(options.output_directory, created_names);
                return failure(OperationErrorCode::cancelled, "Video frame extraction was cancelled.");
            }
            auto ppm = frame_to_ppm(selected_frames[index]);
            const auto& filename = output_names[index];
            auto write_result = write_new_file(options.output_directory / filename, ppm);
            if (std::holds_alternative<OperationError>(write_result)) {
                remove_created_files(options.output_directory, created_names);
                return std::get<OperationError>(write_result);
            }
            created_names.push_back(filename);
            report.extracted_frames.push_back({extraction_plan[index], decoded_timestamps[index], filename,
                                               selected_frames[index].width, selected_frames[index].height, ppm.size()});
        }
        auto sheet_write = write_new_file(options.output_directory / "contact-sheet.ppm", sheet);
        if (std::holds_alternative<OperationError>(sheet_write)) {
            remove_created_files(options.output_directory, created_names);
            return std::get<OperationError>(sheet_write);
        }
        created_names.emplace_back("contact-sheet.ppm");

        report.scene_change_suggestions = std::move(suggestions);
        report.contact_sheet_filename = "contact-sheet.ppm";
        report.contact_sheet_byte_size = sheet.size();
        const auto sheet_columns = std::min(options.contact_sheet_columns, selected_frames.size());
        const auto sheet_rows = (selected_frames.size() + sheet_columns - 1U) / sheet_columns;
        report.contact_sheet_width = static_cast<std::uint32_t>(sheet_columns * options.contact_sheet_tile_width);
        report.contact_sheet_height = static_cast<std::uint32_t>(
            sheet_rows * (options.contact_sheet_tile_height + kContactLabelHeight));
        return report;
    } catch (const std::exception&) {
        remove_created_files(options.output_directory, created_names);
        return failure(OperationErrorCode::internal_error, "An unexpected error occurred during video frame extraction.");
    } catch (...) {
        remove_created_files(options.output_directory, created_names);
        return failure(OperationErrorCode::internal_error, "An unexpected error occurred during video frame extraction.");
    }
}

} // namespace nudglet::diagnostics
