// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "nudglet/diagnostics/animated_image_integrity.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Digest = std::array<std::uint8_t, 32U>;
using DuplicateBuckets = std::map<Digest, std::vector<std::pair<std::size_t, std::string>>>;

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::uint8_t u8(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[offset]));
}

[[nodiscard]] std::uint16_t u16le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(u8(bytes, offset)) |
                                      (static_cast<std::uint16_t>(u8(bytes, offset + 1U)) << 8U));
}

[[nodiscard]] std::uint16_t u16be(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(bytes, offset)) << 8U) |
                                      static_cast<std::uint16_t>(u8(bytes, offset + 1U)));
}

[[nodiscard]] std::uint32_t u24le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(u8(bytes, offset)) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 16U);
}

[[nodiscard]] std::uint32_t u32le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(u8(bytes, offset)) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint32_t u32be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(u8(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(u8(bytes, offset + 3U));
}

[[nodiscard]] bool starts_with(std::string_view bytes, std::string_view prefix) noexcept {
    return bytes.size() >= prefix.size() && bytes.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] std::uint32_t png_crc(std::string_view bytes) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const unsigned char byte : bytes) {
        crc ^= byte;
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            const auto mask = static_cast<std::uint32_t>(0U - (crc & 1U));
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

[[nodiscard]] std::optional<Digest> sha256(std::string_view bytes) {
    Digest result{};
    unsigned int written = 0U;
    if (EVP_Digest(bytes.data(), bytes.size(), result.data(), &written, EVP_sha256(), nullptr) != 1 ||
        written != result.size()) {
        return std::nullopt;
    }
    return result;
}

void add_finding(AnimatedImageIntegrityReport& report, AnimatedImageFindingCode code,
                 std::string message, AnimatedImageSeverity severity = AnimatedImageSeverity::warning,
                 std::optional<std::size_t> frame = std::nullopt) {
    report.findings.push_back({severity, code, frame, std::move(message)});
}

[[nodiscard]] OperationError malformed(std::string message) {
    return fail(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError cancelled() {
    return fail(OperationErrorCode::cancelled, "Animated image inspection was cancelled.");
}

[[nodiscard]] bool valid_options(const AnimatedImageIntegrityOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kAnimatedImageIntegrityMaximumInputBytes &&
           options.maximum_frames > 0U && options.maximum_frames <= kAnimatedImageIntegrityMaximumFrames &&
           options.maximum_chunks > 0U && options.maximum_chunks <= kAnimatedImageIntegrityMaximumChunks &&
           options.maximum_frame_pixels > 0U &&
           options.maximum_frame_pixels <= kAnimatedImageIntegrityMaximumFramePixels &&
           options.maximum_total_decoded_pixels <= kAnimatedImageIntegrityMaximumTotalDecodedPixels &&
           options.long_frame_duration_ms > 0U;
}

void record_duration_findings(AnimatedImageIntegrityReport& report, const AnimatedImageIntegrityOptions& options,
                              const AnimatedImageFrame& frame) {
    if (!frame.duration_ms) return;
    if (*frame.duration_ms == 0U) {
        add_finding(report, AnimatedImageFindingCode::zero_duration,
                    "Frame duration is zero milliseconds; playback behavior may vary by decoder.",
                    AnimatedImageSeverity::warning, frame.index);
    } else if (*frame.duration_ms > options.long_frame_duration_ms) {
        add_finding(report, AnimatedImageFindingCode::unusually_long_duration,
                    "Frame duration exceeds the configured long-frame threshold.",
                    AnimatedImageSeverity::information, frame.index);
    }
    if (frame.disposal == AnimatedImageDisposal::previous) {
        add_finding(report, AnimatedImageFindingCode::disposal_previous,
                    "Frame disposal restores the previous canvas; check that the target decoder supports it.",
                    AnimatedImageSeverity::information, frame.index);
        if (frame.index == 0U) {
            add_finding(report, AnimatedImageFindingCode::disposal_previous_on_first_frame,
                        "The first frame requests previous-canvas disposal, which formats interpret using a fallback canvas state.",
                        AnimatedImageSeverity::warning, frame.index);
        }
    } else if (frame.disposal == AnimatedImageDisposal::background) {
        add_finding(report, AnimatedImageFindingCode::disposal_background,
                    "Frame disposal clears its rectangle to the format-defined background.",
                    AnimatedImageSeverity::information, frame.index);
    }
}

void record_encoded_duplicate(AnimatedImageIntegrityReport& report, DuplicateBuckets& seen,
                              const AnimatedImageFrame& frame, std::string payload) {
    const auto digest = sha256(payload);
    if (!digest) return;
    auto& bucket = seen[*digest];
    const auto previous = std::find_if(bucket.begin(), bucket.end(), [&](const auto& value) {
        return value.second == payload;
    });
    if (previous != bucket.end()) {
        add_finding(report, AnimatedImageFindingCode::duplicate_encoded_frame,
                    "The compressed frame payload exactly matches an earlier frame; this does not compare rendered pixels.",
                    AnimatedImageSeverity::information, frame.index);
    } else {
        bucket.emplace_back(frame.index, std::move(payload));
    }
}

[[nodiscard]] bool rect_inside(std::uint32_t x, std::uint32_t y, std::uint32_t width,
                               std::uint32_t height, std::uint32_t canvas_width,
                               std::uint32_t canvas_height) noexcept {
    return width > 0U && height > 0U && x <= canvas_width && y <= canvas_height &&
           width <= canvas_width - x && height <= canvas_height - y;
}

void check_rect(AnimatedImageIntegrityReport& report, const AnimatedImageFrame& frame) {
    if (!rect_inside(frame.x, frame.y, frame.width, frame.height,
                     report.canvas_width, report.canvas_height)) {
        add_finding(report, AnimatedImageFindingCode::invalid_frame_rectangle,
                    "Frame rectangle is empty or extends outside the animation canvas.",
                    AnimatedImageSeverity::error, frame.index);
    }
}

[[nodiscard]] OperationResult<AnimatedImageIntegrityReport> partial_at_limit(
    AnimatedImageIntegrityReport report, AnimatedImageFindingCode code, std::string message) {
    report.metadata_scan_complete = false;
    report.frames_examined = report.frames.size();
    add_finding(report, code, std::move(message), AnimatedImageSeverity::warning);
    return report;
}

struct GifControl {
    std::uint16_t delay_centiseconds{};
    std::uint8_t disposal{};
    bool transparency{};
    std::uint8_t transparent_index{};
    bool present{};
};

enum class GifBlocksResult { complete, truncated, limit };

[[nodiscard]] GifBlocksResult collect_gif_subblocks(std::string_view bytes, std::size_t& cursor,
                                                     std::size_t maximum_chunks, std::size_t& chunks,
                                                     std::string* collected,
                                                     std::stop_token cancellation) {
    for (;;) {
        if (cancellation.stop_requested()) return GifBlocksResult::limit;
        if (chunks >= maximum_chunks) return GifBlocksResult::limit;
        if (cursor >= bytes.size()) return GifBlocksResult::truncated;
        ++chunks;
        const auto size = static_cast<std::size_t>(u8(bytes, cursor++));
        if (size == 0U) return GifBlocksResult::complete;
        if (size > bytes.size() - cursor) return GifBlocksResult::truncated;
        if (collected != nullptr) collected->append(bytes.substr(cursor, size));
        cursor += size;
    }
}

[[nodiscard]] OperationResult<AnimatedImageIntegrityReport> inspect_gif(
    std::string_view bytes, const AnimatedImageIntegrityOptions& options, std::stop_token cancellation) {
    if (bytes.size() < 13U || (!starts_with(bytes, "GIF87a") && !starts_with(bytes, "GIF89a"))) {
        return malformed("The GIF header or logical-screen descriptor is incomplete.");
    }
    AnimatedImageIntegrityReport report;
    report.format = AnimatedImageFormat::gif;
    report.input_bytes = bytes.size();
    report.canvas_width = u16le(bytes, 6U);
    report.canvas_height = u16le(bytes, 8U);
    if (report.canvas_width == 0U || report.canvas_height == 0U) return malformed("GIF canvas dimensions must be nonzero.");
    const auto screen_flags = u8(bytes, 10U);
    std::size_t cursor = 13U;
    if ((screen_flags & 0x80U) != 0U) {
        report.global_palette_entries = std::size_t{1U} << ((screen_flags & 0x07U) + 1U);
        const auto palette_bytes = report.global_palette_entries * 3U;
        if (palette_bytes > bytes.size() - cursor) return malformed("GIF global color table exceeds the input bounds.");
        cursor += palette_bytes;
    }
    GifControl control;
    DuplicateBuckets encoded_frames;
    bool trailer = false;
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= options.maximum_chunks) {
            return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                    "GIF block inspection stopped at the configured block limit.");
        }
        ++report.chunks_examined;
        const auto marker = u8(bytes, cursor++);
        if (marker == 0x3BU) {
            trailer = true;
            if (cursor != bytes.size()) return malformed("GIF contains trailing bytes after its trailer.");
            break;
        }
        if (marker == 0x21U) {
            if (cursor >= bytes.size()) return malformed("GIF extension label is missing.");
            const auto label = u8(bytes, cursor++);
            if (label == 0xF9U) {
                if (bytes.size() - cursor < 6U || u8(bytes, cursor) != 4U || u8(bytes, cursor + 5U) != 0U) {
                    return malformed("GIF graphic-control extension has an invalid size or terminator.");
                }
                const auto flags = u8(bytes, cursor + 1U);
                control.disposal = static_cast<std::uint8_t>((flags >> 2U) & 0x07U);
                control.delay_centiseconds = u16le(bytes, cursor + 2U);
                control.transparency = (flags & 1U) != 0U;
                control.transparent_index = u8(bytes, cursor + 4U);
                control.present = true;
                cursor += 6U;
                if (control.disposal > 3U) {
                    add_finding(report, AnimatedImageFindingCode::reserved_disposal_value,
                                "GIF graphic-control extension uses a reserved disposal value.");
                }
            } else if (label == 0xFFU) {
                if (cursor >= bytes.size()) return malformed("GIF application extension header is missing.");
                const auto header_size = static_cast<std::size_t>(u8(bytes, cursor++));
                if (header_size > bytes.size() - cursor) return malformed("GIF application identifier is truncated.");
                const auto app = bytes.substr(cursor, header_size);
                cursor += header_size;
                std::string extension_data;
                const auto blocks = collect_gif_subblocks(bytes, cursor, options.maximum_chunks,
                                                          report.chunks_examined, &extension_data, cancellation);
                if (blocks == GifBlocksResult::truncated) return malformed("GIF application extension data is truncated.");
                if (blocks == GifBlocksResult::limit) {
                    if (cancellation.stop_requested()) return cancelled();
                    return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                            "GIF application blocks reached the configured block limit.");
                }
                if ((app == "NETSCAPE2.0" || app == "ANIMEXTS1.0") && extension_data.size() >= 3U &&
                    static_cast<std::uint8_t>(static_cast<unsigned char>(extension_data[0])) == 1U) {
                    report.loop_metadata_present = true;
                    report.loop_count = static_cast<std::uint16_t>(
                        static_cast<std::uint8_t>(static_cast<unsigned char>(extension_data[1])) |
                        (static_cast<std::uint16_t>(static_cast<std::uint8_t>(static_cast<unsigned char>(extension_data[2]))) << 8U));
                    report.loops_forever = *report.loop_count == 0U;
                }
            } else {
                const auto blocks = collect_gif_subblocks(bytes, cursor, options.maximum_chunks,
                                                          report.chunks_examined, nullptr, cancellation);
                if (blocks == GifBlocksResult::truncated) return malformed("GIF extension sub-blocks are truncated.");
                if (blocks == GifBlocksResult::limit) {
                    if (cancellation.stop_requested()) return cancelled();
                    return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                            "GIF extension inspection reached the configured block limit.");
                }
            }
            continue;
        }
        if (marker != 0x2CU) return malformed("GIF block stream contains an unknown introducer.");
        if (bytes.size() - cursor < 9U) return malformed("GIF image descriptor is truncated.");
        AnimatedImageFrame frame;
        frame.index = report.frames.size();
        frame.x = u16le(bytes, cursor);
        frame.y = u16le(bytes, cursor + 2U);
        frame.width = u16le(bytes, cursor + 4U);
        frame.height = u16le(bytes, cursor + 6U);
        const auto flags = u8(bytes, cursor + 8U);
        cursor += 9U;
        frame.uses_local_palette = (flags & 0x80U) != 0U;
        frame.palette_entries = frame.uses_local_palette
            ? (std::size_t{1U} << ((flags & 0x07U) + 1U)) : report.global_palette_entries;
        if (frame.uses_local_palette) {
            const auto palette_bytes = frame.palette_entries * 3U;
            if (palette_bytes > bytes.size() - cursor) return malformed("GIF local color table exceeds the input bounds.");
            cursor += palette_bytes;
        }
        if (cursor >= bytes.size()) return malformed("GIF LZW minimum code size is missing.");
        const auto minimum_code_size = u8(bytes, cursor++);
        if (minimum_code_size < 2U || minimum_code_size > 8U) return malformed("GIF LZW minimum code size is outside 2 through 8.");
        std::string compressed;
        const auto blocks = collect_gif_subblocks(bytes, cursor, options.maximum_chunks,
                                                  report.chunks_examined, &compressed, cancellation);
        if (blocks == GifBlocksResult::truncated) return malformed("GIF image data sub-blocks are truncated.");
        if (blocks == GifBlocksResult::limit) {
            if (cancellation.stop_requested()) return cancelled();
            return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                    "GIF image data reached the configured sub-block limit.");
        }
        if (report.frames.size() >= options.maximum_frames) {
            return partial_at_limit(std::move(report), AnimatedImageFindingCode::frame_limit_reached,
                                    "GIF frame inspection stopped at the configured frame limit.");
        }
        compressed.insert(compressed.begin(), static_cast<char>(minimum_code_size));
        frame.compressed_payload_bytes = compressed.size();
        if (compressed.empty()) return malformed("GIF image frame has no LZW payload bytes.");
        if (control.present) {
            frame.duration_ms = static_cast<std::uint32_t>(control.delay_centiseconds) * 10U;
            frame.disposal = control.disposal == 0U ? AnimatedImageDisposal::unspecified
                : control.disposal == 1U ? AnimatedImageDisposal::none
                : control.disposal == 2U ? AnimatedImageDisposal::background
                : control.disposal == 3U ? AnimatedImageDisposal::previous
                : AnimatedImageDisposal::unknown;
            frame.transparency_enabled = control.transparency;
            if (control.transparency) frame.transparent_palette_index = control.transparent_index;
        }
        check_rect(report, frame);
        if (frame.palette_entries == 0U) {
            add_finding(report, AnimatedImageFindingCode::missing_palette,
                        "GIF frame has neither a global nor local color table.", AnimatedImageSeverity::error, frame.index);
        }
        if (frame.transparent_palette_index && *frame.transparent_palette_index >= frame.palette_entries) {
            add_finding(report, AnimatedImageFindingCode::palette_index_out_of_range,
                        "GIF transparent color index is outside the active palette.", AnimatedImageSeverity::error, frame.index);
        }
        record_duration_findings(report, options, frame);
        record_encoded_duplicate(report, encoded_frames, frame, std::move(compressed));
        report.frames.push_back(frame);
        control = {};
    }
    if (!trailer) return malformed("GIF trailer block is missing.");
    report.frames_examined = report.frames.size();
    report.metadata_scan_complete = true;
    if (report.frames.empty()) return malformed("GIF contains no image frames.");
    report.transparency_present = std::any_of(report.frames.begin(), report.frames.end(), [](const auto& frame) {
        return frame.transparency_enabled;
    });
    if (report.loop_metadata_present) {
        add_finding(report, report.loops_forever ? AnimatedImageFindingCode::infinite_loop
                                                 : AnimatedImageFindingCode::finite_loop_count,
                    report.loops_forever ? "GIF loop metadata requests indefinite repetition."
                                         : "GIF loop metadata specifies a finite repeat count.",
                    AnimatedImageSeverity::information);
    } else if (report.frames.size() > 1U) {
        add_finding(report, AnimatedImageFindingCode::missing_loop_extension,
                    "GIF has multiple frames but no recognized loop extension; playback commonly occurs once.",
                    AnimatedImageSeverity::information);
    }
    return report;
}

[[nodiscard]] OperationResult<AnimatedImageIntegrityReport> inspect_apng(
    std::string_view bytes, const AnimatedImageIntegrityOptions& options, std::stop_token cancellation) {
    constexpr std::string_view signature("\x89PNG\r\n\x1A\n", 8U);
    if (!starts_with(bytes, signature)) return malformed("The PNG signature is invalid.");
    AnimatedImageIntegrityReport report;
    report.format = AnimatedImageFormat::apng;
    report.input_bytes = bytes.size();
    std::size_t cursor = 8U;
    bool seen_ihdr = false;
    bool seen_idat = false;
    bool seen_iend = false;
    bool seen_actl = false;
    bool idat_ended = false;
    bool seen_plte = false;
    bool seen_trns = false;
    std::uint8_t png_color_type = 0U;
    std::uint8_t png_bit_depth = 0U;
    std::uint32_t next_sequence = 0U;
    std::optional<AnimatedImageFrame> current;
    std::string current_payload;
    DuplicateBuckets encoded_frames;
    auto finish_frame = [&]() {
        if (!current) return;
        current->compressed_payload_bytes = current_payload.size();
        check_rect(report, *current);
        record_duration_findings(report, options, *current);
        record_encoded_duplicate(report, encoded_frames, *current, std::move(current_payload));
        report.frames.push_back(*current);
        current.reset();
        current_payload.clear();
    };
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= options.maximum_chunks) {
            return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                    "APNG chunk inspection stopped at the configured chunk limit.");
        }
        if (bytes.size() - cursor < 12U) return malformed("PNG chunk header or checksum is truncated.");
        const auto length32 = u32be(bytes, cursor);
        const auto length = static_cast<std::size_t>(length32);
        if (length > bytes.size() - cursor - 12U) return malformed("PNG chunk payload exceeds the input bounds.");
        const auto name = bytes.substr(cursor + 4U, 4U);
        const auto data = bytes.substr(cursor + 8U, length);
        const auto expected_crc = u32be(bytes, cursor + 8U + length);
        if (png_crc(bytes.substr(cursor + 4U, length + 4U)) != expected_crc) {
            return malformed("A PNG chunk checksum does not match its contents.");
        }
        ++report.chunks_examined;
        if (!seen_ihdr) {
            if (name != "IHDR" || length != 13U) return malformed("PNG must begin with one 13-byte IHDR chunk.");
            report.canvas_width = u32be(data, 0U);
            report.canvas_height = u32be(data, 4U);
            if (report.canvas_width == 0U || report.canvas_height == 0U) return malformed("PNG canvas dimensions must be nonzero.");
            png_bit_depth = u8(data, 8U);
            png_color_type = u8(data, 9U);
            if (png_color_type != 0U && png_color_type != 2U && png_color_type != 3U &&
                png_color_type != 4U && png_color_type != 6U) return malformed("PNG IHDR color type is reserved.");
            const bool valid_depth = png_color_type == 0U
                ? (png_bit_depth == 1U || png_bit_depth == 2U || png_bit_depth == 4U || png_bit_depth == 8U || png_bit_depth == 16U)
                : png_color_type == 3U
                    ? (png_bit_depth == 1U || png_bit_depth == 2U || png_bit_depth == 4U || png_bit_depth == 8U)
                    : (png_bit_depth == 8U || png_bit_depth == 16U);
            if (!valid_depth) return malformed("PNG bit depth is invalid for the declared color type.");
            if (u8(data, 10U) != 0U || u8(data, 11U) != 0U || u8(data, 12U) > 1U) {
                return malformed("PNG compression, filter, or interlace method is unsupported.");
            }
            report.transparency_present = png_color_type == 4U || png_color_type == 6U;
            seen_ihdr = true;
        } else if (name == "IHDR") {
            return malformed("PNG contains a duplicate IHDR chunk.");
        }
        if (name == "acTL") {
            if (length != 8U || seen_actl || seen_idat) return malformed("APNG animation control chunk is malformed or out of order.");
            seen_actl = true;
            const auto declared = u32be(data, 0U);
            if (declared == 0U || declared > options.maximum_frames) {
                if (declared > options.maximum_frames) {
                    report.declared_frame_count = declared;
                    return partial_at_limit(std::move(report), AnimatedImageFindingCode::frame_limit_reached,
                                            "APNG declared frame count exceeds the configured frame limit.");
                }
                return malformed("APNG declares zero animation frames.");
            }
            report.declared_frame_count = declared;
            report.loop_count = u32be(data, 4U);
            report.loop_metadata_present = true;
            report.loops_forever = *report.loop_count == 0U;
        } else if (name == "fcTL") {
            if (!seen_actl || length != 26U) return malformed("APNG frame control is missing animation control or has an invalid size.");
            finish_frame();
            const auto sequence = u32be(data, 0U);
            if (sequence != next_sequence++) {
                add_finding(report, AnimatedImageFindingCode::invalid_sequence_number,
                            "APNG frame-control sequence number is not contiguous.", AnimatedImageSeverity::error,
                            report.frames.size());
            }
            AnimatedImageFrame frame;
            frame.index = report.frames.size();
            frame.width = u32be(data, 4U);
            frame.height = u32be(data, 8U);
            frame.x = u32be(data, 12U);
            frame.y = u32be(data, 16U);
            const auto numerator = u16be(data, 20U);
            const auto denominator_raw = u16be(data, 22U);
            const auto denominator = denominator_raw == 0U ? 100U : denominator_raw;
            frame.duration_ms = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(numerator) * 1000U + denominator / 2U) / denominator);
            const auto disposal = u8(data, 24U);
            const auto blend = u8(data, 25U);
            frame.transparency_enabled = report.transparency_present;
            frame.disposal = disposal == 0U ? AnimatedImageDisposal::none
                : disposal == 1U ? AnimatedImageDisposal::background
                : disposal == 2U ? AnimatedImageDisposal::previous : AnimatedImageDisposal::unknown;
            frame.blend = blend == 0U ? AnimatedImageBlend::source
                : blend == 1U ? AnimatedImageBlend::over : AnimatedImageBlend::unknown;
            if (disposal > 2U || blend > 1U) return malformed("APNG frame control contains an unsupported disposal or blend value.");
            current = frame;
            current_payload.clear();
        } else if (name == "IDAT") {
            if (idat_ended) return malformed("PNG IDAT chunks are not contiguous.");
            seen_idat = true;
            if (current) current_payload.append(data);
        } else {
            if (seen_idat && name != "fdAT") idat_ended = true;
            if (name == "PLTE") {
                if (seen_idat || seen_plte || length == 0U || (length % 3U) != 0U || length > 768U ||
                    png_color_type == 0U || png_color_type == 4U) {
                    return malformed("PNG palette chunk has an invalid size, position, or color type.");
                }
                seen_plte = true;
                report.global_palette_entries = length / 3U;
                if (png_color_type == 3U && report.global_palette_entries > (std::size_t{1U} << png_bit_depth)) {
                    return malformed("Indexed PNG palette has more entries than its bit depth can address.");
                }
            } else if (name == "tRNS") {
                if (seen_idat || seen_trns) return malformed("PNG transparency chunk is duplicated or appears after image data.");
                seen_trns = true;
                if (png_color_type == 3U) {
                    if (report.global_palette_entries == 0U || length == 0U || length > report.global_palette_entries) {
                        add_finding(report, AnimatedImageFindingCode::palette_index_out_of_range,
                                    "PNG palette transparency table is absent, empty, or longer than its palette.",
                                    AnimatedImageSeverity::error);
                        if (report.global_palette_entries == 0U || length == 0U) {
                            return malformed("Indexed PNG transparency has no valid palette table.");
                        }
                    }
                } else if ((png_color_type == 0U && length != 2U) ||
                           (png_color_type == 2U && length != 6U) ||
                           png_color_type == 4U || png_color_type == 6U) {
                    return malformed("PNG transparency chunk length is incompatible with its color type.");
                }
                if (png_color_type == 0U || png_color_type == 2U) {
                    const auto maximum_sample = png_bit_depth == 16U ? 65'535U : ((1U << png_bit_depth) - 1U);
                    for (std::size_t sample_offset = 0U; sample_offset < length; sample_offset += 2U) {
                        if (u16be(data, sample_offset) > maximum_sample) {
                            return malformed("PNG transparent sample exceeds the channel bit depth.");
                        }
                    }
                }
                report.transparency_present = true;
            }
            if (name == "fdAT") {
                if (!seen_actl || !current || length < 4U) return malformed("APNG frame data has no preceding frame control or sequence number.");
                const auto sequence = u32be(data, 0U);
                if (sequence != next_sequence++) {
                    add_finding(report, AnimatedImageFindingCode::invalid_sequence_number,
                                "APNG frame-data sequence number is not contiguous.", AnimatedImageSeverity::error,
                                current->index);
                }
                current_payload.append(data.substr(4U));
            } else if (name == "IEND") {
                if (length != 0U || seen_iend) return malformed("PNG IEND chunk is malformed.");
                finish_frame();
                seen_iend = true;
                cursor += length + 12U;
                if (cursor != bytes.size()) return malformed("PNG contains bytes after IEND.");
                break;
            } else if ((static_cast<unsigned char>(name[0]) & 0x20U) == 0U && name != "PLTE") {
                return fail(OperationErrorCode::unsupported, "APNG contains an unsupported critical PNG chunk.");
            }
        }
        cursor += length + 12U;
    }
    if (!seen_ihdr || !seen_idat || !seen_iend) return malformed("PNG is missing IHDR, IDAT, or IEND.");
    if (!seen_actl) return fail(OperationErrorCode::unsupported, "The selected PNG is static, not an animated PNG.");
    if (current) finish_frame();
    if (png_color_type == 3U && !seen_plte) {
        add_finding(report, AnimatedImageFindingCode::missing_palette,
                    "Indexed APNG has no palette chunk.", AnimatedImageSeverity::error);
    }
    if (std::any_of(report.frames.begin(), report.frames.end(), [](const AnimatedImageFrame& frame) {
            return frame.compressed_payload_bytes == 0U;
        })) return malformed("APNG frame has no compressed image payload.");
    report.frames_examined = report.frames.size();
    report.metadata_scan_complete = true;
    for (auto& frame : report.frames) {
        frame.transparency_enabled = report.transparency_present;
        frame.palette_entries = report.global_palette_entries;
    }
    if (report.declared_frame_count != report.frames.size()) {
        add_finding(report, AnimatedImageFindingCode::declared_frame_count_mismatch,
                    "APNG declared frame count does not match the number of frame-control chunks.",
                    AnimatedImageSeverity::error);
    }
    add_finding(report, report.loops_forever ? AnimatedImageFindingCode::infinite_loop
                                             : AnimatedImageFindingCode::finite_loop_count,
                report.loops_forever ? "APNG play count zero requests indefinite repetition."
                                     : "APNG metadata specifies a finite play count.",
                AnimatedImageSeverity::information);
    return report;
}

[[nodiscard]] OperationResult<AnimatedImageIntegrityReport> inspect_webp(
    std::string_view bytes, const AnimatedImageIntegrityOptions& options, std::stop_token cancellation) {
    if (bytes.size() < 12U || bytes.substr(0U, 4U) != "RIFF" || bytes.substr(8U, 4U) != "WEBP") {
        return malformed("The WebP RIFF header is incomplete or invalid.");
    }
    const auto riff_size = static_cast<std::size_t>(u32le(bytes, 4U));
    if (riff_size < 4U || riff_size > bytes.size() - 8U || riff_size + 8U != bytes.size()) {
        return malformed("WebP RIFF size does not exactly match the supplied input.");
    }
    AnimatedImageIntegrityReport report;
    report.format = AnimatedImageFormat::webp;
    report.input_bytes = bytes.size();
    std::size_t cursor = 12U;
    const auto end = bytes.size();
    bool seen_vp8x = false;
    bool animated_flag = false;
    bool seen_anim = false;
    bool seen_anmf = false;
    bool extension_alpha_flag = false;
    bool any_frame_alpha_payload = false;
    bool extension_alpha_flag = false;
    DuplicateBuckets encoded_frames;
    while (cursor < end) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= options.maximum_chunks) {
            return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                    "WebP chunk inspection stopped at the configured chunk limit.");
        }
        if (end - cursor < 8U) return malformed("WebP chunk header is truncated.");
        const auto name = bytes.substr(cursor, 4U);
        const auto length = static_cast<std::size_t>(u32le(bytes, cursor + 4U));
        const auto padded = length + (length & 1U);
        if (padded < length || padded > end - cursor - 8U) return malformed("WebP chunk exceeds the RIFF container.");
        const auto data = bytes.substr(cursor + 8U, length);
        ++report.chunks_examined;
        if (name == "VP8X") {
            if (cursor != 12U || length != 10U || seen_vp8x) return malformed("WebP extended header has an invalid size, position, or duplication.");
            seen_vp8x = true;
            const auto flags = u8(data, 0U);
            if ((flags & 0xC1U) != 0U) return malformed("WebP extended header uses reserved feature flag bits.");
            animated_flag = (flags & 0x02U) != 0U;
            extension_alpha_flag = (flags & 0x10U) != 0U;
            report.transparency_present = extension_alpha_flag;
            report.canvas_width = u24le(data, 4U) + 1U;
            report.canvas_height = u24le(data, 7U) + 1U;
        } else if (name == "ANIM") {
            if (length != 6U || seen_anim) return malformed("WebP animation control chunk is malformed or duplicated.");
            seen_anim = true;
            report.loop_count = u16le(data, 4U);
            report.loop_metadata_present = true;
            report.loops_forever = *report.loop_count == 0U;
        } else if (name == "ANMF") {
            if (!seen_anim || !seen_vp8x || length < 16U) return malformed("WebP animation frame has no animation control or a short header.");
            if (report.frames.size() >= options.maximum_frames) {
                return partial_at_limit(std::move(report), AnimatedImageFindingCode::frame_limit_reached,
                                        "WebP frame inspection stopped at the configured frame limit.");
            }
            const auto flags = u8(data, 15U);
            if ((flags & 0xFCU) != 0U) return malformed("WebP animation frame uses reserved flag bits.");
            AnimatedImageFrame frame;
            frame.index = report.frames.size();
            frame.x = u24le(data, 0U) * 2U;
            frame.y = u24le(data, 3U) * 2U;
            frame.width = u24le(data, 6U) + 1U;
            frame.height = u24le(data, 9U) + 1U;
            frame.duration_ms = u24le(data, 12U);
            frame.disposal = (flags & 1U) != 0U ? AnimatedImageDisposal::background : AnimatedImageDisposal::none;
            frame.blend = (flags & 2U) != 0U ? AnimatedImageBlend::source : AnimatedImageBlend::over;
            std::string compressed;
            std::size_t nested = 16U;
            bool has_image_payload = false;
            bool frame_has_alpha = false;
            while (nested < data.size()) {
                if (data.size() - nested < 8U) return malformed("Nested WebP frame chunk header is truncated.");
                if (report.chunks_examined >= options.maximum_chunks) {
                    return partial_at_limit(std::move(report), AnimatedImageFindingCode::metadata_scan_limited,
                                            "Nested WebP frame chunks reached the configured chunk limit.");
                }
                ++report.chunks_examined;
                const auto nested_name = data.substr(nested, 4U);
                const auto nested_length = static_cast<std::size_t>(u32le(data, nested + 4U));
                const auto nested_padded = nested_length + (nested_length & 1U);
                if (nested_padded < nested_length || nested_padded > data.size() - nested - 8U) {
                    return malformed("Nested WebP frame chunk exceeds its animation frame.");
                }
                if (nested_name == "VP8 " || nested_name == "VP8L" || nested_name == "ALPH") {
                    has_image_payload = has_image_payload || nested_name != "ALPH";
                    if (nested_name == "ALPH") frame_has_alpha = true;
                    if (nested_name == "VP8L" && nested_length >= 5U && u8(data, nested + 8U) == 0x2FU) {
                        frame_has_alpha = frame_has_alpha || (u8(data, nested + 12U) & 0x10U) != 0U;
                    }
                    compressed.append(data.substr(nested, 8U + nested_padded));
                }
                nested += 8U + nested_padded;
            }
            if (!has_image_payload) return malformed("WebP animation frame has no VP8 or VP8L image payload.");
            frame.compressed_payload_bytes = compressed.size();
            if (frame.compressed_payload_bytes == 0U) return malformed("WebP animation frame has empty image payloads.");
            frame.transparency_enabled = frame_has_alpha || extension_alpha_flag;
            any_frame_alpha_payload = any_frame_alpha_payload || frame_has_alpha;
            report.transparency_present = report.transparency_present || frame_has_alpha;
            check_rect(report, frame);
            record_duration_findings(report, options, frame);
            record_encoded_duplicate(report, encoded_frames, frame, std::move(compressed));
            report.frames.push_back(frame);
            seen_anmf = true;
        }
        cursor += 8U + padded;
    }
    if (!seen_vp8x || !animated_flag) {
        return fail(OperationErrorCode::unsupported, "The selected WebP is not an extended animated WebP image.");
    }
    if (!seen_anim || !seen_anmf || report.frames.empty()) return malformed("Animated WebP is missing ANIM or ANMF chunks.");
    report.frames_examined = report.frames.size();
    report.metadata_scan_complete = true;
    if (extension_alpha_flag != any_frame_alpha_payload) {
        add_finding(report, AnimatedImageFindingCode::transparency_flag_mismatch,
                    "WebP VP8X alpha feature flag and parsed frame alpha payloads do not agree.");
    }
    if (!report.loop_metadata_present) return malformed("Animated WebP has no ANIM loop metadata.");
    add_finding(report, report.loops_forever ? AnimatedImageFindingCode::infinite_loop
                                             : AnimatedImageFindingCode::finite_loop_count,
                report.loops_forever ? "WebP loop count zero requests indefinite repetition."
                                     : "WebP animation metadata specifies a finite loop count.",
                AnimatedImageSeverity::information);
    return report;
}

struct ByteReader {
    std::string_view bytes;
    std::size_t offset{};
};

int read_bytes(void* opaque, std::uint8_t* destination, int requested) noexcept {
    auto* reader = static_cast<ByteReader*>(opaque);
    if (reader == nullptr || destination == nullptr || requested <= 0 || reader->offset >= reader->bytes.size()) {
        return AVERROR_EOF;
    }
    const auto count = std::min(static_cast<std::size_t>(requested), reader->bytes.size() - reader->offset);
    std::copy_n(reinterpret_cast<const std::uint8_t*>(reader->bytes.data() + reader->offset), count, destination);
    reader->offset += count;
    return static_cast<int>(count);
}

std::int64_t seek_bytes(void* opaque, std::int64_t offset, int whence) noexcept {
    auto* reader = static_cast<ByteReader*>(opaque);
    if (reader == nullptr) return AVERROR(EINVAL);
    if ((whence & AVSEEK_SIZE) != 0) return static_cast<std::int64_t>(reader->bytes.size());
    const auto base_whence = whence & ~AVSEEK_FORCE;
    std::int64_t base = 0;
    if (base_whence == SEEK_CUR) {
        base = static_cast<std::int64_t>(reader->offset);
    } else if (base_whence == SEEK_END) {
        base = static_cast<std::int64_t>(reader->bytes.size());
    } else if (base_whence != SEEK_SET) {
        return AVERROR(EINVAL);
    }
    if ((offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && base < std::numeric_limits<std::int64_t>::min() - offset)) return AVERROR(EINVAL);
    const auto target = base + offset;
    if (target < 0 || static_cast<std::uint64_t>(target) > reader->bytes.size()) return AVERROR(EINVAL);
    reader->offset = static_cast<std::size_t>(target);
    return target;
}

int interrupt_on_stop(void* opaque) noexcept {
    const auto* token = static_cast<const std::stop_token*>(opaque);
    return token != nullptr && token->stop_requested() ? 1 : 0;
}

struct FormatDeleter {
    void operator()(AVFormatContext* context) const noexcept { avformat_close_input(&context); }
};
struct CodecDeleter {
    void operator()(AVCodecContext* context) const noexcept { avcodec_free_context(&context); }
};
struct PacketDeleter {
    void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};
struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};
struct SwsDeleter {
    void operator()(SwsContext* context) const noexcept { sws_freeContext(context); }
};
[[nodiscard]] std::string av_error_text(int code) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
    if (av_strerror(code, buffer.data(), buffer.size()) < 0) return "unknown FFmpeg error";
    return buffer.data();
}

[[nodiscard]] OperationResult<AnimatedImageIntegrityReport> decode_frames(
    std::string_view bytes, AnimatedImageIntegrityReport report, const AnimatedImageIntegrityOptions& options,
    std::stop_token cancellation) {
    ByteReader reader{bytes, 0U};
    auto* io_buffer = static_cast<std::uint8_t*>(av_malloc(32'768U));
    if (io_buffer == nullptr) return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate a bounded input buffer.");
    AVIOContext* io = avio_alloc_context(io_buffer, 32'768, 0, &reader, read_bytes, nullptr, seek_bytes);
    if (io == nullptr) {
        av_free(io_buffer);
        return fail(OperationErrorCode::internal_error, "FFmpeg could not create a bounded input reader.");
    }
    AVFormatContext* raw_format = avformat_alloc_context();
    if (raw_format == nullptr) {
        avio_context_free(&io);
        return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an animation demuxer.");
    }
    raw_format->pb = io;
    raw_format->flags |= AVFMT_FLAG_CUSTOM_IO;
    raw_format->probesize = static_cast<std::int64_t>(std::min(bytes.size(), std::size_t{8U << 20U}));
    raw_format->max_analyze_duration = 5LL * AV_TIME_BASE;
    raw_format->interrupt_callback.callback = interrupt_on_stop;
    raw_format->interrupt_callback.opaque = const_cast<std::stop_token*>(&cancellation);
    AVFormatContext* opened = raw_format;
    int status = avformat_open_input(&opened, nullptr, nullptr, nullptr);
    if (status < 0) {
        if (opened != nullptr) avformat_close_input(&opened);
        avio_context_free(&io);
        report.decode_status = status == AVERROR_EXIT ? AnimatedImageDecodeStatus::partial : AnimatedImageDecodeStatus::failed;
        add_finding(report, AnimatedImageFindingCode::decode_incomplete,
                    "FFmpeg could not open the animation stream: " + av_error_text(status), AnimatedImageSeverity::warning);
        if (cancellation.stop_requested()) return cancelled();
        return report;
    }
    std::unique_ptr<AVFormatContext, FormatDeleter> format(opened);
    const int stream_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        report.decode_status = AnimatedImageDecodeStatus::unsupported;
        add_finding(report, AnimatedImageFindingCode::decode_unavailable,
                    "The linked FFmpeg build has no usable animation video stream decoder.");
        format.reset();
        avio_context_free(&io);
        return report;
    }
    AVStream* stream = format->streams[stream_index];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) {
        report.decode_status = AnimatedImageDecodeStatus::unsupported;
        add_finding(report, AnimatedImageFindingCode::decode_unavailable,
                    "The linked FFmpeg build does not contain a decoder for this animation codec.");
        format.reset();
        avio_context_free(&io);
        return report;
    }
    std::unique_ptr<AVCodecContext, CodecDeleter> codec(avcodec_alloc_context3(decoder));
    if (!codec || avcodec_parameters_to_context(codec.get(), stream->codecpar) < 0) {
        report.decode_status = AnimatedImageDecodeStatus::failed;
        add_finding(report, AnimatedImageFindingCode::decode_incomplete,
                    "FFmpeg could not initialize the bounded animation decoder.");
        format.reset();
        avio_context_free(&io);
        return report;
    }
    codec->max_pixels = static_cast<std::int64_t>(options.maximum_frame_pixels);
    codec->thread_count = 1;
    status = avcodec_open2(codec.get(), decoder, nullptr);
    if (status < 0) {
        report.decode_status = AnimatedImageDecodeStatus::failed;
        add_finding(report, AnimatedImageFindingCode::decode_incomplete,
                    "FFmpeg could not open the animation decoder: " + av_error_text(status));
        format.reset();
        avio_context_free(&io);
        return report;
    }
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    if (!packet || !frame) {
        format.reset();
        avio_context_free(&io);
        return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an animation frame decoder.");
    }
    std::map<Digest, std::vector<std::pair<std::size_t, std::pair<int, int>>>> decoded_digests;
    std::uint64_t total_pixels = 0U;
    std::size_t packets = 0U;
    std::size_t decoded = 0U;
    bool limit_reached = false;
    bool decode_failed = false;
    auto consume_frame = [&](AVFrame* decoded_frame) -> bool {
        if (decoded >= options.maximum_frames) {
            limit_reached = true;
            return false;
        }
        if (decoded_frame->width <= 0 || decoded_frame->height <= 0) {
            decode_failed = true;
            return false;
        }
        const auto width = static_cast<std::uint64_t>(decoded_frame->width);
        const auto height = static_cast<std::uint64_t>(decoded_frame->height);
        if (width > std::numeric_limits<std::uint64_t>::max() / height) {
            limit_reached = true;
            return false;
        }
        const auto pixels = width * height;
        if (pixels > options.maximum_frame_pixels || pixels > options.maximum_total_decoded_pixels - total_pixels) {
            limit_reached = true;
            return false;
        }
        total_pixels += pixels;
        const auto bytes_needed = pixels * 4U;
        if (bytes_needed > static_cast<std::uint64_t>(std::numeric_limits<int>::max()) * height) {
            limit_reached = true;
            return false;
        }
        const auto row_bytes = static_cast<int>(width * 4U);
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(bytes_needed));
        std::unique_ptr<SwsContext, SwsDeleter> scaler(sws_getContext(decoded_frame->width, decoded_frame->height,
            static_cast<AVPixelFormat>(decoded_frame->format), decoded_frame->width, decoded_frame->height,
            AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr));
        if (!scaler) {
            decode_failed = true;
            return false;
        }
        std::array<std::uint8_t*, 4U> destinations{rgba.data(), nullptr, nullptr, nullptr};
        std::array<int, 4U> destination_strides{row_bytes, 0, 0, 0};
        const int rows = sws_scale(scaler.get(), decoded_frame->data, decoded_frame->linesize, 0,
                                   decoded_frame->height, destinations.data(), destination_strides.data());
        if (rows != decoded_frame->height) {
            decode_failed = true;
            return false;
        }
        const auto digest = sha256(std::string_view(reinterpret_cast<const char*>(rgba.data()), rgba.size()));
        if (!digest) {
            decode_failed = true;
            return false;
        }
        auto& bucket = decoded_digests[*digest];
        const auto geometry = std::pair{decoded_frame->width, decoded_frame->height};
        if (std::any_of(bucket.begin(), bucket.end(), [geometry](const auto& entry) { return entry.second == geometry; })) {
            if (static_cast<std::uint32_t>(decoded_frame->width) == report.canvas_width &&
                static_cast<std::uint32_t>(decoded_frame->height) == report.canvas_height) {
                add_finding(report, AnimatedImageFindingCode::duplicate_decoded_frame,
                            "Decoded full-canvas RGBA pixels exactly match an earlier frame.",
                            AnimatedImageSeverity::information, decoded);
            }
        } else {
            bucket.emplace_back(decoded, geometry);
        }
        ++decoded;
        return true;
    };
    auto drain = [&]() -> int {
        for (;;) {
            if (cancellation.stop_requested()) return AVERROR_EXIT;
            const int received = avcodec_receive_frame(codec.get(), frame.get());
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return received;
            if (received < 0) return received;
            const bool consumed = consume_frame(frame.get());
            av_frame_unref(frame.get());
            if (!consumed) return AVERROR(ENOSPC);
        }
    };
    bool demux_eof = false;
    bool flush_sent = false;
    while (!limit_reached && !decode_failed) {
        if (cancellation.stop_requested()) {
            format.reset();
            avio_context_free(&io);
            return cancelled();
        }
        status = drain();
        if (status == AVERROR_EXIT) {
            format.reset();
            avio_context_free(&io);
            return cancelled();
        }
        if (status == AVERROR(ENOSPC)) break;
        if (status != AVERROR(EAGAIN) && status != AVERROR_EOF) {
            decode_failed = true;
            break;
        }
        if (status == AVERROR_EOF) break;
        if (demux_eof) {
            if (flush_sent) { decode_failed = true; break; }
            status = avcodec_send_packet(codec.get(), nullptr);
            if (status < 0 && status != AVERROR_EOF) { decode_failed = true; break; }
            flush_sent = true;
            continue;
        }
        status = av_read_frame(format.get(), packet.get());
        if (status == AVERROR_EOF) { demux_eof = true; continue; }
        if (status < 0) { decode_failed = true; break; }
        if (++packets > options.maximum_chunks) {
            av_packet_unref(packet.get());
            limit_reached = true;
            break;
        }
        if (packet->stream_index != stream_index) {
            av_packet_unref(packet.get());
            continue;
        }
        status = avcodec_send_packet(codec.get(), packet.get());
        av_packet_unref(packet.get());
        if (status < 0 && status != AVERROR(EAGAIN)) { decode_failed = true; break; }
    }
    if (!limit_reached && !decode_failed && decoded < options.maximum_frames) {
        for (;;) {
            status = drain();
            if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) break;
            if (status == AVERROR_EXIT) { format.reset(); avio_context_free(&io); return cancelled(); }
            if (status == AVERROR(ENOSPC)) { limit_reached = true; break; }
            decode_failed = true;
            break;
        }
    }
    report.decoded_frame_count = decoded;
    report.decode_status = (decode_failed || limit_reached) ? AnimatedImageDecodeStatus::partial
                                                             : AnimatedImageDecodeStatus::complete;
    if (decode_failed || limit_reached) {
        add_finding(report, AnimatedImageFindingCode::decode_incomplete,
                    decode_failed ? "FFmpeg stopped before all frames could be decoded."
                                  : "Decoding stopped at the configured frame or pixel-work limit.");
    }
    if (!limit_reached && !decode_failed && report.metadata_scan_complete && decoded != report.frames_examined) {
        add_finding(report, AnimatedImageFindingCode::declared_frame_count_mismatch,
                    "The decoder frame count differs from the parsed animation frame count.",
                    AnimatedImageSeverity::warning);
    }
    format.reset();
    avio_context_free(&io);
    return report;
}

struct BoundedFileRead {
    std::optional<std::string> bytes;
    OperationErrorCode error{OperationErrorCode::io_error};
};

[[nodiscard]] BoundedFileRead read_ordinary_file(const std::filesystem::path& path,
                                                  std::size_t maximum_bytes) {
#if defined(_WIN32)
    const auto native_path = path.native();
    if (native_path.size() >= 2U && (native_path[0] == L'\\' || native_path[0] == L'/') &&
        (native_path[1] == L'\\' || native_path[1] == L'/')) {
        return {{}, OperationErrorCode::unsupported};
    }
    const auto root = path.root_path().native();
    if (root.empty()) return {{}, OperationErrorCode::unsupported};
    const UINT drive_type = GetDriveTypeW(root.c_str());
    if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE &&
        drive_type != DRIVE_CDROM && drive_type != DRIVE_RAMDISK) {
        return {{}, OperationErrorCode::unsupported};
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        return {{}, error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
                        ? OperationErrorCode::not_found
                        : (error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                        : OperationErrorCode::io_error)};
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) != 0 &&
                       (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes &&
                       static_cast<std::uint64_t>(size.QuadPart) <= kAnimatedImageIntegrityMaximumInputBytes;
    if (!valid) {
        CloseHandle(file);
        return {{}, OperationErrorCode::invalid_input};
    }
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD count = 0U;
        if (ReadFile(file, bytes.data() + offset, request, &count, nullptr) == 0 || count == 0U) {
            CloseHandle(file);
            return {{}, OperationErrorCode::io_error};
        }
        offset += static_cast<std::size_t>(count);
    }
    char trailing{};
    DWORD trailing_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool unchanged = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
        GetFileInformationByHandle(file, &after) != 0 &&
        after.dwVolumeSerialNumber == info.dwVolumeSerialNumber &&
        after.nFileIndexHigh == info.nFileIndexHigh && after.nFileIndexLow == info.nFileIndexLow &&
        after.nFileSizeHigh == info.nFileSizeHigh && after.nFileSizeLow == info.nFileSizeLow &&
        after.ftLastWriteTime.dwHighDateTime == info.ftLastWriteTime.dwHighDateTime &&
        after.ftLastWriteTime.dwLowDateTime == info.ftLastWriteTime.dwLowDateTime;
    CloseHandle(file);
    return unchanged ? BoundedFileRead{std::move(bytes), OperationErrorCode::io_error}
                     : BoundedFileRead{{}, OperationErrorCode::io_error};
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        const int error = errno;
        auto code = OperationErrorCode::io_error;
        if (error == ENOENT) code = OperationErrorCode::not_found;
        else if (error == ELOOP) code = OperationErrorCode::invalid_input;
        else if (error == EACCES || error == EPERM) code = OperationErrorCode::permission_denied;
        return {{}, code};
    }
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode)) {
        ::close(descriptor);
        return {{}, OperationErrorCode::invalid_input};
    }
    if (before.st_size <= 0 || static_cast<std::uint64_t>(before.st_size) > maximum_bytes ||
        static_cast<std::uint64_t>(before.st_size) > kAnimatedImageIntegrityMaximumInputBytes) {
        ::close(descriptor);
        return {{}, OperationErrorCode::invalid_input};
    }
    std::string bytes(static_cast<std::size_t>(before.st_size), '\0');
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            return {{}, OperationErrorCode::io_error};
        }
        offset += static_cast<std::size_t>(count);
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after) == 0 &&
                     after.st_size == before.st_size && after.st_dev == before.st_dev &&
                     after.st_ino == before.st_ino;
#if defined(__APPLE__)
    unchanged = unchanged && after.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
                after.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec &&
                after.st_ctimespec.tv_sec == before.st_ctimespec.tv_sec &&
                after.st_ctimespec.tv_nsec == before.st_ctimespec.tv_nsec;
#else
    unchanged = unchanged && after.st_mtim.tv_sec == before.st_mtim.tv_sec &&
                after.st_mtim.tv_nsec == before.st_mtim.tv_nsec &&
                after.st_ctim.tv_sec == before.st_ctim.tv_sec &&
                after.st_ctim.tv_nsec == before.st_ctim.tv_nsec;
#endif
    ::close(descriptor);
    return unchanged ? BoundedFileRead{std::move(bytes), OperationErrorCode::io_error}
                     : BoundedFileRead{{}, OperationErrorCode::io_error};
#endif
}

} // namespace

OperationResult<AnimatedImageIntegrityReport> inspect_animated_image_integrity(
    std::string_view bytes, const AnimatedImageIntegrityOptions& options, std::stop_token cancellation) {
    if (!valid_options(options)) return malformed("Animated image inspection limits are invalid or exceed hard bounds.");
    if (cancellation.stop_requested()) return cancelled();
    if (bytes.empty() || bytes.size() > options.maximum_input_bytes) {
        return malformed("Animated image input is empty or exceeds the configured byte limit.");
    }
    if (starts_with(bytes, "GIF87a") || starts_with(bytes, "GIF89a")) return inspect_gif(bytes, options, cancellation);
    constexpr std::string_view png_signature("\x89PNG\r\n\x1A\n", 8U);
    if (starts_with(bytes, png_signature)) return inspect_apng(bytes, options, cancellation);
    if (starts_with(bytes, "RIFF") && bytes.size() >= 12U && bytes.substr(8U, 4U) == "WEBP") {
        return inspect_webp(bytes, options, cancellation);
    }
    return fail(OperationErrorCode::unsupported, "Only GIF, animated PNG, and animated WebP containers are supported.");
}

OperationResult<AnimatedImageIntegrityReport> inspect_animated_image_file(
    const std::filesystem::path& path, const AnimatedImageIntegrityOptions& options,
    std::stop_token cancellation) {
    if (!valid_options(options)) return malformed("Animated image inspection limits are invalid or exceed hard bounds.");
    if (cancellation.stop_requested()) return cancelled();
    if (cancellation.stop_requested()) return cancelled();
    auto input = read_ordinary_file(path, options.maximum_input_bytes);
    if (!input.bytes) return fail(input.error, "Could not read a bounded ordinary animation file.");
    const auto& bytes = *input.bytes;
    if (cancellation.stop_requested()) return cancelled();
    auto parsed = inspect_animated_image_integrity(bytes, options, cancellation);
    if (const auto* error_result = std::get_if<OperationError>(&parsed)) return *error_result;
    auto report = std::get<AnimatedImageIntegrityReport>(std::move(parsed));
    if (!report.metadata_scan_complete) {
        report.decode_status = AnimatedImageDecodeStatus::not_attempted;
        add_finding(report, AnimatedImageFindingCode::payload_not_decoded,
                    "Pixel decoding was skipped because container inspection stopped at a configured limit.",
                    AnimatedImageSeverity::information);
        return report;
    }
    auto decoded = decode_frames(bytes, std::move(report), options, cancellation);
    return decoded;
}

std::string_view to_string(AnimatedImageFormat format) noexcept {
    switch (format) {
    case AnimatedImageFormat::gif: return "gif";
    case AnimatedImageFormat::apng: return "apng";
    case AnimatedImageFormat::webp: return "webp";
    }
    return "unknown";
}
std::string_view to_string(AnimatedImageSeverity severity) noexcept {
    switch (severity) {
    case AnimatedImageSeverity::information: return "information";
    case AnimatedImageSeverity::warning: return "warning";
    case AnimatedImageSeverity::error: return "error";
    }
    return "unknown";
}
std::string_view to_string(AnimatedImageDisposal disposal) noexcept {
    switch (disposal) {
    case AnimatedImageDisposal::unspecified: return "unspecified";
    case AnimatedImageDisposal::none: return "none";
    case AnimatedImageDisposal::background: return "background";
    case AnimatedImageDisposal::previous: return "previous";
    case AnimatedImageDisposal::unknown: return "unknown";
    }
    return "unknown";
}
std::string_view to_string(AnimatedImageBlend blend) noexcept {
    switch (blend) {
    case AnimatedImageBlend::unspecified: return "unspecified";
    case AnimatedImageBlend::source: return "source";
    case AnimatedImageBlend::over: return "over";
    case AnimatedImageBlend::unknown: return "unknown";
    }
    return "unknown";
}
std::string_view to_string(AnimatedImageDecodeStatus status) noexcept {
    switch (status) {
    case AnimatedImageDecodeStatus::not_attempted: return "not_attempted";
    case AnimatedImageDecodeStatus::complete: return "complete";
    case AnimatedImageDecodeStatus::partial: return "partial";
    case AnimatedImageDecodeStatus::unsupported: return "unsupported";
    case AnimatedImageDecodeStatus::failed: return "failed";
    }
    return "unknown";
}
std::string_view to_string(AnimatedImageFindingCode code) noexcept {
    switch (code) {
    case AnimatedImageFindingCode::zero_duration: return "zero_duration";
    case AnimatedImageFindingCode::unusually_long_duration: return "unusually_long_duration";
    case AnimatedImageFindingCode::disposal_previous: return "disposal_previous";
    case AnimatedImageFindingCode::disposal_background: return "disposal_background";
    case AnimatedImageFindingCode::disposal_previous_on_first_frame: return "disposal_previous_on_first_frame";
    case AnimatedImageFindingCode::invalid_frame_rectangle: return "invalid_frame_rectangle";
    case AnimatedImageFindingCode::duplicate_encoded_frame: return "duplicate_encoded_frame";
    case AnimatedImageFindingCode::duplicate_decoded_frame: return "duplicate_decoded_frame";
    case AnimatedImageFindingCode::declared_frame_count_mismatch: return "declared_frame_count_mismatch";
    case AnimatedImageFindingCode::infinite_loop: return "infinite_loop";
    case AnimatedImageFindingCode::finite_loop_count: return "finite_loop_count";
    case AnimatedImageFindingCode::missing_loop_extension: return "missing_loop_extension";
    case AnimatedImageFindingCode::palette_index_out_of_range: return "palette_index_out_of_range";
    case AnimatedImageFindingCode::transparency_flag_mismatch: return "transparency_flag_mismatch";
    case AnimatedImageFindingCode::missing_palette: return "missing_palette";
    case AnimatedImageFindingCode::reserved_disposal_value: return "reserved_disposal_value";
    case AnimatedImageFindingCode::invalid_sequence_number: return "invalid_sequence_number";
    case AnimatedImageFindingCode::frame_limit_reached: return "frame_limit_reached";
    case AnimatedImageFindingCode::decode_incomplete: return "decode_incomplete";
    case AnimatedImageFindingCode::decode_unavailable: return "decode_unavailable";
    case AnimatedImageFindingCode::payload_not_decoded: return "payload_not_decoded";
    case AnimatedImageFindingCode::metadata_scan_limited: return "metadata_scan_limited";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
