// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_format_compatibility_doctor.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Image compatibility inspection was cancelled."};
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

[[nodiscard]] std::uint32_t u24be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(u8(bytes, offset)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 8U) |
           static_cast<std::uint32_t>(u8(bytes, offset + 2U));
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

[[nodiscard]] std::uint64_t u64(std::string_view bytes, std::size_t offset, bool little) noexcept {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        const auto source = little ? index : 7U - index;
        value |= static_cast<std::uint64_t>(u8(bytes, offset + index)) << (source * 8U);
    }
    return value;
}

[[nodiscard]] bool at(std::string_view bytes, std::size_t offset, std::string_view value) noexcept {
    return offset <= bytes.size() && value.size() <= bytes.size() - offset &&
           bytes.substr(offset, value.size()) == value;
}

void finding(ImageFormatCompatibilityReport& report, ImageCompatibilityFindingCode code,
             std::string message, ImageCompatibilitySeverity severity = ImageCompatibilitySeverity::information) {
    report.findings.push_back({severity, code, std::move(message)});
}

[[nodiscard]] bool is_jpeg_sof(std::uint8_t marker) noexcept {
    return (marker >= 0xC0U && marker <= 0xC3U) || (marker >= 0xC5U && marker <= 0xC7U) ||
           (marker >= 0xC9U && marker <= 0xCBU) || (marker >= 0xCDU && marker <= 0xCFU);
}

[[nodiscard]] bool has_heif_brand(std::string_view brand) noexcept {
    constexpr std::array<std::string_view, 10U> brands{
        "heic", "heix", "hevc", "hevx", "heim", "heis", "hevm", "hevs", "mif1", "msf1"};
    return std::find(brands.begin(), brands.end(), brand) != brands.end();
}

[[nodiscard]] bool has_avif_brand(std::string_view brand) noexcept {
    return brand == "avif" || brand == "avis";
}

[[nodiscard]] bool is_svg(std::string_view bytes, std::size_t maximum_scan, std::size_t& root_offset,
                          std::size_t& root_end, bool& unsafe_declarations) noexcept {
    const auto scan = bytes.substr(0U, std::min(bytes.size(), maximum_scan));
    unsafe_declarations = false;

    std::size_t cursor = 0U;
    if (at(scan, cursor, "\xEF\xBB\xBF")) cursor += 3U;
    for (;;) {
        while (cursor < scan.size() && (scan[cursor] == ' ' || scan[cursor] == '\t' ||
                                       scan[cursor] == '\r' || scan[cursor] == '\n')) {
            ++cursor;
        }
        if (at(scan, cursor, "<?")) {
            const auto end = scan.find("?>", cursor + 2U);
            if (end == std::string_view::npos) return false;
            cursor = end + 2U;
            continue;
        }
        if (at(scan, cursor, "<!--")) {
            const auto end = scan.find("-->", cursor + 4U);
            if (end == std::string_view::npos) return false;
            cursor = end + 3U;
            continue;
        }
        if (at(scan, cursor, "<!DOCTYPE") || at(scan, cursor, "<!ENTITY")) {
            unsafe_declarations = true;
            char quote = '\0';
            std::size_t subset_depth = 0U;
            bool ended = false;
            while (cursor < scan.size()) {
                const char current = scan[cursor++];
                if (quote != '\0') {
                    if (current == quote) quote = '\0';
                    continue;
                }
                if (current == '\'' || current == '"') {
                    quote = current;
                } else if (current == '[') {
                    ++subset_depth;
                } else if (current == ']' && subset_depth > 0U) {
                    --subset_depth;
                } else if (current == '>' && subset_depth == 0U) {
                    ended = true;
                    break;
                }
            }
            if (!ended) return false;
            continue;
        }
        break;
    }

    // A declaration is skipped as opaque text; it is never parsed, expanded, or resolved.
    if (!at(scan, cursor, "<svg") || (cursor + 4U < scan.size() &&
        scan[cursor + 4U] != ' ' && scan[cursor + 4U] != '\t' && scan[cursor + 4U] != '\r' &&
        scan[cursor + 4U] != '\n' && scan[cursor + 4U] != '>' && scan[cursor + 4U] != '/')) {
        return false;
    }
    char quote = '\0';
    std::size_t end = cursor + 4U;
    for (; end < scan.size(); ++end) {
        if (quote != '\0') {
            if (scan[end] == quote) quote = '\0';
        } else if (scan[end] == '\'' || scan[end] == '"') {
            quote = scan[end];
        } else if (scan[end] == '>') {
            break;
        }
    }
    if (end == scan.size()) return false;
    root_offset = cursor;
    root_end = end;
    return true;
}

[[nodiscard]] std::optional<std::uint32_t> svg_dimension(std::string_view tag, std::string_view name) noexcept {
    std::size_t cursor = 4U;
    while (cursor < tag.size()) {
        while (cursor < tag.size() && (tag[cursor] == ' ' || tag[cursor] == '\t' ||
                                       tag[cursor] == '\r' || tag[cursor] == '\n' || tag[cursor] == '/')) ++cursor;
        const auto name_begin = cursor;
        while (cursor < tag.size() && ((tag[cursor] >= 'a' && tag[cursor] <= 'z') ||
                                       (tag[cursor] >= 'A' && tag[cursor] <= 'Z') ||
                                       (tag[cursor] >= '0' && tag[cursor] <= '9') || tag[cursor] == ':' ||
                                       tag[cursor] == '_' || tag[cursor] == '-')) ++cursor;
        if (name_begin == cursor) {
            ++cursor;
            continue;
        }
        const auto attribute = tag.substr(name_begin, cursor - name_begin);
        while (cursor < tag.size() && (tag[cursor] == ' ' || tag[cursor] == '\t' ||
                                       tag[cursor] == '\r' || tag[cursor] == '\n')) ++cursor;
        if (cursor >= tag.size() || tag[cursor] != '=') continue;
        ++cursor;
        while (cursor < tag.size() && (tag[cursor] == ' ' || tag[cursor] == '\t' ||
                                       tag[cursor] == '\r' || tag[cursor] == '\n')) ++cursor;
        if (cursor >= tag.size() || (tag[cursor] != '\'' && tag[cursor] != '"')) continue;
        const char quote = tag[cursor++];
        const auto value_begin = cursor;
        while (cursor < tag.size() && tag[cursor] != quote) ++cursor;
        if (cursor >= tag.size()) return std::nullopt;
        const auto value = tag.substr(value_begin, cursor - value_begin);
        ++cursor;
        if (attribute == name) {
            std::uint32_t dimension{};
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), dimension);
            if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() &&
                dimension > 0U && dimension <= 100'000'000U) return dimension;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_jpeg(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    std::size_t offset = 2U;
    bool frame_found = false;
    bool scan_found = false;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= maximum_chunks) {
            report.metadata_scan_complete = false;
            finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                    "JPEG marker inspection reached the configured marker limit.", ImageCompatibilitySeverity::warning);
            return report;
        }
        if (u8(bytes, offset) != 0xFFU) return invalid("The JPEG marker stream is malformed.");
        while (offset < bytes.size() && u8(bytes, offset) == 0xFFU) ++offset;
        if (offset >= bytes.size()) return invalid("The JPEG marker stream ends before a marker code.");
        const auto marker = u8(bytes, offset++);
        ++report.chunks_examined;
        if (marker == 0x00U) return invalid("A stuffed JPEG byte appears outside image scan data.");
        if (marker == 0xD9U) {
            if (!frame_found) return invalid("The JPEG ends before a frame header is present.");
            scan_found = true;
            break;
        }
        if (marker == 0xD8U || marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) continue;
        if (offset > bytes.size() || bytes.size() - offset < 2U) return invalid("A JPEG segment length is truncated.");
        const auto segment_length = static_cast<std::size_t>(u16be(bytes, offset));
        if (segment_length < 2U || segment_length > bytes.size() - offset) {
            return invalid("A JPEG segment extends beyond the supplied bytes.");
        }
        const auto payload = offset + 2U;
        const auto payload_size = segment_length - 2U;
        if (is_jpeg_sof(marker)) {
            if (payload_size < 6U) return invalid("A JPEG frame header is incomplete.");
            const auto components = static_cast<std::size_t>(u8(bytes, payload + 5U));
            if (components == 0U || payload_size < 6U + components * 3U) {
                return invalid("A JPEG frame header has invalid component bounds.");
            }
            const auto depth = u8(bytes, payload);
            const auto height = static_cast<std::uint32_t>(u16be(bytes, payload + 1U));
            const auto width = static_cast<std::uint32_t>(u16be(bytes, payload + 3U));
            if (depth == 0U || depth > 16U || width == 0U || height == 0U) {
                return invalid("The JPEG frame header contains invalid dimensions or precision.");
            }
            report.bit_depth = depth;
            report.width = width;
            report.height = height;
            frame_found = true;
        } else if (marker == 0xE2U && payload_size >= 12U &&
                   at(bytes, payload, std::string_view("ICC_PROFILE\0", 12U))) {
            report.embedded_color_profile_present = true;
        } else if (marker == 0xDAU) {
            if (payload_size < 4U || !frame_found) return invalid("The JPEG scan header is invalid or precedes its frame header.");
            scan_found = true;
            break; // Header inspection intentionally stops before entropy-coded image data.
        }
        offset += segment_length;
    }
    if (!frame_found) return invalid("The JPEG does not contain a supported frame header.");
    if (!scan_found) return invalid("The JPEG is incomplete before its first scan header.");
    report.metadata_scan_complete = true;
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "JPEG image data was not decoded or validated.", ImageCompatibilitySeverity::information);
    if (report.embedded_color_profile_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::embedded_color_profile,
                "An embedded JPEG ICC profile was detected.");
    }
    return report;
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_png(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    std::size_t offset = 8U;
    bool header_found = false;
    bool image_data_found = false;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= maximum_chunks) {
            report.metadata_scan_complete = false;
            finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                    "PNG chunk inspection reached the configured chunk limit.", ImageCompatibilitySeverity::warning);
            break;
        }
        if (bytes.size() - offset < 12U) return invalid("A PNG chunk header or checksum is truncated.");
        const auto length = static_cast<std::size_t>(u32be(bytes, offset));
        if (length > bytes.size() - offset - 12U) return invalid("A PNG chunk extends beyond the supplied bytes.");
        const auto name = bytes.substr(offset + 4U, 4U);
        const auto payload = offset + 8U;
        ++report.chunks_examined;
        if (!header_found && name != "IHDR") return invalid("The PNG image header is missing or out of order.");
        if (name == "IHDR") {
            if (header_found || length != 13U) return invalid("The PNG image header has invalid framing.");
            const auto width = u32be(bytes, payload);
            const auto height = u32be(bytes, payload + 4U);
            const auto depth = u8(bytes, payload + 8U);
            const auto color_type = u8(bytes, payload + 9U);
            const bool valid_depth = (color_type == 0U && (depth == 1U || depth == 2U || depth == 4U || depth == 8U || depth == 16U)) ||
                                     (color_type == 2U && (depth == 8U || depth == 16U)) ||
                                     (color_type == 3U && (depth == 1U || depth == 2U || depth == 4U || depth == 8U)) ||
                                     ((color_type == 4U || color_type == 6U) && (depth == 8U || depth == 16U));
            if (width == 0U || height == 0U || !valid_depth || u8(bytes, payload + 10U) != 0U ||
                u8(bytes, payload + 11U) != 0U || u8(bytes, payload + 12U) > 1U) {
                return invalid("The PNG image header contains unsupported dimensions, depth, or methods.");
            }
            report.width = width;
            report.height = height;
            report.bit_depth = depth;
            report.transparency_present = color_type == 4U || color_type == 6U;
            header_found = true;
        } else if (name == "iCCP" || name == "sRGB") {
            report.embedded_color_profile_present = true;
        } else if (name == "tRNS") {
            report.transparency_present = true;
        } else if (name == "IDAT") {
            image_data_found = true;
            break; // PNG profile and transparency declarations must precede image data.
        } else if (name == "IEND") {
            return invalid("The PNG ends before image data is present.");
        }
        offset += length + 12U;
    }
    if (!header_found) return invalid("The PNG image header is incomplete.");
    if (!image_data_found) {
        report.metadata_scan_complete = false;
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "PNG metadata was inspected, but the first image-data chunk was not reached.", ImageCompatibilitySeverity::warning);
    } else {
        report.metadata_scan_complete = true;
        finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
                "PNG image data and checksums were not decoded or validated.", ImageCompatibilitySeverity::information);
    }
    if (report.embedded_color_profile_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::embedded_color_profile,
                "An embedded PNG color profile or sRGB declaration was detected.");
    }
    if (report.transparency_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::transparency_present,
                "The PNG color type or tRNS chunk indicates transparency.");
    }
    return report;
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_webp(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    if (bytes.size() < 12U) return invalid("The WebP RIFF header is incomplete.");
    const auto riff_size = static_cast<std::size_t>(u32le(bytes, 4U));
    if (riff_size < 4U || riff_size > bytes.size() - 8U) return invalid("The WebP RIFF size is outside the supplied bytes.");
    const auto end = riff_size + 8U;
    std::size_t offset = 12U;
    std::optional<bool> alpha_from_frame;
    while (offset < end) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= maximum_chunks) {
            report.metadata_scan_complete = false;
            finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                    "WebP chunk inspection reached the configured chunk limit.", ImageCompatibilitySeverity::warning);
            return report;
        }
        if (end - offset < 8U) return invalid("A WebP chunk header is truncated.");
        const auto name = bytes.substr(offset, 4U);
        const auto length = static_cast<std::size_t>(u32le(bytes, offset + 4U));
        const auto payload = offset + 8U;
        const auto padded = length + (length & 1U);
        if (padded < length || padded > end - payload) return invalid("A WebP chunk extends beyond its RIFF container.");
        ++report.chunks_examined;
        if (name == "VP8X") {
            if (length < 10U) return invalid("The WebP extended header is incomplete.");
            const auto flags = u8(bytes, payload);
            report.transparency_present = (flags & 0x10U) != 0U;
            if ((flags & 0x20U) != 0U) report.embedded_color_profile_present = true;
            report.width = u24le(bytes, payload + 4U) + 1U;
            report.height = u24le(bytes, payload + 7U) + 1U;
        } else if (name == "ICCP") {
            report.embedded_color_profile_present = true;
        } else if (name == "ALPH") {
            alpha_from_frame = true;
        } else if (name == "VP8 ") {
            if (length >= 10U && at(bytes, payload + 3U, "\x9d\x01\x2a")) {
                report.width = static_cast<std::uint32_t>(u16le(bytes, payload + 6U) & 0x3FFFU);
                report.height = static_cast<std::uint32_t>(u16le(bytes, payload + 8U) & 0x3FFFU);
                alpha_from_frame = false;
            }
        } else if (name == "VP8L") {
            if (length < 5U || u8(bytes, payload) != 0x2FU) return invalid("The WebP lossless header is incomplete.");
            const auto b1 = u8(bytes, payload + 1U);
            const auto b2 = u8(bytes, payload + 2U);
            const auto b3 = u8(bytes, payload + 3U);
            const auto b4 = u8(bytes, payload + 4U);
            report.width = 1U + static_cast<std::uint32_t>(b1) +
                           (static_cast<std::uint32_t>(b2 & 0x3FU) << 8U);
            report.height = 1U + static_cast<std::uint32_t>((b2 >> 6U) & 0x03U) +
                            (static_cast<std::uint32_t>(b3) << 2U) +
                            (static_cast<std::uint32_t>(b4 & 0x0FU) << 10U);
            alpha_from_frame = (b4 & 0x10U) != 0U;
        }
        offset = payload + padded;
    }
    if (offset != end) return invalid("The WebP chunk table does not end on a chunk boundary.");
    if (!report.width || !report.height) return invalid("No supported WebP image frame header was found.");
    if (alpha_from_frame.value_or(false)) report.transparency_present = true;
    else if (!report.transparency_present) report.transparency_present = false;
    report.bit_depth = 8U;
    report.metadata_scan_complete = true;
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "WebP image payload was not decoded or validated.", ImageCompatibilitySeverity::information);
    if (report.embedded_color_profile_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::embedded_color_profile,
                "An embedded WebP ICC profile was detected.");
    }
    if (report.transparency_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::transparency_present,
                "The WebP frame flags indicate transparency.");
    }
    return report;
}

[[nodiscard]] bool tiff_integer(std::string_view bytes, std::size_t offset, std::uint16_t type,
                                std::uint64_t& value, bool little) noexcept {
    if (type == 3U) {
        value = little ? u16le(bytes, offset) : u16be(bytes, offset);
        return true;
    }
    if (type == 4U) {
        value = little ? u32le(bytes, offset) : u32be(bytes, offset);
        return true;
    }
    if (type == 1U || type == 2U || type == 6U || type == 7U) {
        value = u8(bytes, offset);
        return true;
    }
    return false;
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_tiff(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    if (bytes.size() < 8U) return invalid("The TIFF header is incomplete.");
    const bool little = at(bytes, 0U, "II");
    const auto magic = little ? u16le(bytes, 2U) : u16be(bytes, 2U);
    if (magic == 43U) {
        if (bytes.size() < 16U || (little ? u16le(bytes, 4U) : u16be(bytes, 4U)) != 8U ||
            (little ? u16le(bytes, 6U) : u16be(bytes, 6U)) != 0U) {
            return invalid("The BigTIFF header is incomplete or invalid.");
        }
        const auto first_ifd = u64(bytes, 8U, little);
        if (first_ifd != 0U && (first_ifd < 16U || first_ifd >= bytes.size())) {
            return invalid("The BigTIFF first-directory offset is outside the supplied bytes.");
        }
        report.metadata_scan_complete = false;
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "BigTIFF is recognized, but this inspector reads classic TIFF directories only.", ImageCompatibilitySeverity::warning);
        return report;
    }
    if (magic != 42U) return invalid("The TIFF byte order or magic number is invalid.");
    const auto ifd_offset = static_cast<std::size_t>(little ? u32le(bytes, 4U) : u32be(bytes, 4U));
    if (ifd_offset < 8U || ifd_offset > bytes.size() || bytes.size() - ifd_offset < 2U) {
        return invalid("The TIFF first-directory offset is outside the supplied bytes.");
    }
    const auto entry_count = static_cast<std::size_t>(little ? u16le(bytes, ifd_offset) : u16be(bytes, ifd_offset));
    if (entry_count > (bytes.size() - ifd_offset - 2U) / 12U) {
        return invalid("The TIFF first directory is truncated.");
    }
    if (entry_count > maximum_chunks) {
        report.metadata_scan_complete = false;
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "The TIFF first directory exceeds the configured entry limit; image facts were not guessed.",
                ImageCompatibilitySeverity::warning);
        return report;
    }
    std::optional<std::uint32_t> width;
    std::optional<std::uint32_t> height;
    std::optional<std::uint16_t> sample_depth;
    bool uniform_depth = true;
    bool alpha_extra_sample = false;
    bool profile = false;
    const auto table_begin = ifd_offset + 2U;
    for (std::size_t index = 0U; index < entry_count; ++index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto entry = table_begin + index * 12U;
        ++report.chunks_examined;
        const auto tag = little ? u16le(bytes, entry) : u16be(bytes, entry);
        const auto type = little ? u16le(bytes, entry + 2U) : u16be(bytes, entry + 2U);
        const auto count = static_cast<std::uint64_t>(little ? u32le(bytes, entry + 4U) : u32be(bytes, entry + 4U));
        const std::uint64_t unit_size = type == 1U || type == 2U || type == 6U || type == 7U ? 1U
                                       : type == 3U || type == 8U ? 2U
                                       : type == 4U || type == 9U || type == 11U || type == 13U ? 4U
                                       : type == 5U || type == 10U || type == 12U ? 8U : 0U;
        if (unit_size == 0U || count == 0U || count > std::numeric_limits<std::uint64_t>::max() / unit_size) {
            return invalid("The TIFF directory contains an unsupported type or value count.");
        }
        const auto value_bytes = count * unit_size;
        std::size_t value_offset = entry + 8U;
        if (value_bytes > 4U) {
            const auto offset32 = little ? u32le(bytes, entry + 8U) : u32be(bytes, entry + 8U);
            if (offset32 > bytes.size() || value_bytes > bytes.size() - offset32) {
                return invalid("A TIFF directory value points beyond the supplied bytes.");
            }
            value_offset = static_cast<std::size_t>(offset32);
        }
        if (tag == 34675U) profile = true;
        if (tag == 338U && (type == 3U || type == 4U)) {
            if (count > 16U) return invalid("The TIFF extra-sample list exceeds the supported bounds.");
            for (std::uint64_t sample = 0U; sample < count; ++sample) {
                std::uint64_t value{};
                if (tiff_integer(bytes, value_offset + static_cast<std::size_t>(sample * unit_size), type, value, little) &&
                    (value == 1U || value == 2U)) alpha_extra_sample = true;
            }
        }
        if ((tag == 256U || tag == 257U) && (type == 3U || type == 4U)) {
            std::uint64_t value{};
            if (!tiff_integer(bytes, value_offset, type, value, little) || value == 0U || value > 100'000'000U) {
                return invalid("A TIFF image dimension is invalid.");
            }
            if (tag == 256U) width = static_cast<std::uint32_t>(value);
            else height = static_cast<std::uint32_t>(value);
        }
        if (tag == 258U && (type == 3U || type == 4U)) {
            if (count > 16U) {
                uniform_depth = false;
            } else {
                std::optional<std::uint64_t> common;
                for (std::uint64_t sample = 0U; sample < count; ++sample) {
                    const auto value_offset_for_sample = value_offset + static_cast<std::size_t>(sample * unit_size);
                    std::uint64_t value{};
                    if (!tiff_integer(bytes, value_offset_for_sample, type, value, little) || value == 0U || value > 64U) {
                        return invalid("A TIFF bits-per-sample value is invalid.");
                    }
                    if (common && *common != value) {
                        uniform_depth = false;
                        sample_depth.reset();
                    }
                    common = value;
                }
                if (common && uniform_depth) sample_depth = static_cast<std::uint16_t>(*common);
            }
        }
    }
    if (!width || !height) return invalid("The TIFF first directory does not contain image dimensions.");
    const auto next_ifd_offset = table_begin + entry_count * 12U;
    if (next_ifd_offset > bytes.size() || bytes.size() - next_ifd_offset < 4U) {
        return invalid("The TIFF next-directory pointer is truncated.");
    }
    const auto next_ifd = little ? u32le(bytes, next_ifd_offset) : u32be(bytes, next_ifd_offset);
    if (next_ifd != 0U && (next_ifd < 8U || next_ifd >= bytes.size())) {
        return invalid("The TIFF next-directory pointer is outside the supplied bytes.");
    }
    report.width = width;
    report.height = height;
    report.bit_depth = sample_depth;
    report.embedded_color_profile_present = profile;
    report.transparency_present = alpha_extra_sample;
    report.metadata_scan_complete = next_ifd == 0U;
    if (next_ifd != 0U) {
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "Only the first TIFF directory was inspected; later pages were not examined.",
                ImageCompatibilitySeverity::warning);
    }
    if (!sample_depth) {
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "TIFF sample depths are absent or differ by channel, so one bit-depth value is not reported.", ImageCompatibilitySeverity::warning);
    }
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "TIFF image strips or tiles were not decoded or validated.", ImageCompatibilitySeverity::information);
    if (profile) finding(report, ImageCompatibilityFindingCode::embedded_color_profile,
                         "An embedded TIFF ICC profile was detected.");
    if (report.transparency_present.value_or(false)) finding(report, ImageCompatibilityFindingCode::transparency_present,
                                                             "TIFF samples indicate an alpha or extra-sample channel.");
    return report;
}

enum class GifSubblockScan { complete, truncated, limit_reached, cancelled };

[[nodiscard]] GifSubblockScan skip_gif_subblocks(std::string_view bytes, std::size_t& offset,
                                                 std::size_t maximum_chunks,
                                                 std::size_t& chunks_examined,
                                                 std::stop_token cancellation) noexcept {
    for (;;) {
        if (cancellation.stop_requested()) return GifSubblockScan::cancelled;
        if (chunks_examined >= maximum_chunks) return GifSubblockScan::limit_reached;
        if (offset >= bytes.size()) return GifSubblockScan::truncated;
        ++chunks_examined;
        const auto length = static_cast<std::size_t>(u8(bytes, offset++));
        if (length == 0U) return GifSubblockScan::complete;
        if (length > bytes.size() - offset) return GifSubblockScan::truncated;
        offset += length;
    }
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_gif(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    if (bytes.size() < 13U) return invalid("The GIF logical-screen header is incomplete.");
    report.width = u16le(bytes, 6U);
    report.height = u16le(bytes, 8U);
    if (*report.width == 0U || *report.height == 0U) return invalid("The GIF logical screen has zero dimensions.");
    const auto packed = u8(bytes, 10U);
    std::size_t offset = 13U;
    if ((packed & 0x80U) != 0U) {
        const auto color_table_bytes = 3U * (std::size_t{1U} << ((packed & 0x07U) + 1U));
        if (color_table_bytes > bytes.size() - offset) return invalid("The GIF global color table is truncated.");
        offset += color_table_bytes;
        report.bit_depth = static_cast<std::uint16_t>((packed & 0x07U) + 1U);
    }
    report.transparency_present = false;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        if (report.chunks_examined >= maximum_chunks) {
            report.metadata_scan_complete = false;
            finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                    "GIF block inspection reached the configured block limit.", ImageCompatibilitySeverity::warning);
            return report;
        }
        ++report.chunks_examined;
        const auto introducer = u8(bytes, offset++);
        if (introducer == 0x3BU) {
            report.metadata_scan_complete = true;
            break;
        }
        if (introducer == 0x21U) {
            if (offset >= bytes.size()) return invalid("A GIF extension header is truncated.");
            const auto label = u8(bytes, offset++);
            if (label == 0xF9U) {
                if (offset >= bytes.size() || u8(bytes, offset) != 4U || bytes.size() - offset < 6U) {
                    return invalid("The GIF graphic-control extension is malformed.");
                }
                const auto control_flags = u8(bytes, offset + 1U);
                if ((control_flags & 0x01U) != 0U) report.transparency_present = true;
                offset += 6U;
            } else {
                const auto scan = skip_gif_subblocks(bytes, offset, maximum_chunks,
                                                     report.chunks_examined, cancellation);
                if (scan == GifSubblockScan::cancelled) return cancelled();
                if (scan == GifSubblockScan::limit_reached) {
                    report.metadata_scan_complete = false;
                    finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                            "GIF extension inspection reached the configured sub-block limit.",
                            ImageCompatibilitySeverity::warning);
                    return report;
                }
                if (scan == GifSubblockScan::truncated) return invalid("A GIF extension sub-block sequence is truncated.");
            }
            continue;
        }
        if (introducer == 0x2CU) {
            if (bytes.size() - offset < 9U) return invalid("A GIF image descriptor is truncated.");
            const auto image_packed = u8(bytes, offset + 8U);
            offset += 9U;
            if ((image_packed & 0x80U) != 0U) {
                const auto color_table_bytes = 3U * (std::size_t{1U} << ((image_packed & 0x07U) + 1U));
                if (color_table_bytes > bytes.size() - offset) return invalid("A GIF local color table is truncated.");
                offset += color_table_bytes;
            }
            if (offset >= bytes.size()) return invalid("The GIF image-data code size is missing.");
            ++offset; // LZW minimum code size.
            const auto scan = skip_gif_subblocks(bytes, offset, maximum_chunks,
                                                 report.chunks_examined, cancellation);
            if (scan == GifSubblockScan::cancelled) return cancelled();
            if (scan == GifSubblockScan::limit_reached) {
                report.metadata_scan_complete = false;
                finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                        "GIF image-data inspection reached the configured sub-block limit.",
                        ImageCompatibilitySeverity::warning);
                return report;
            }
            if (scan == GifSubblockScan::truncated) return invalid("A GIF image-data sub-block sequence is truncated.");
            continue;
        }
        return invalid("The GIF block stream contains an unknown introducer.");
    }
    if (!report.metadata_scan_complete) return invalid("The GIF stream has no trailer block.");
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "GIF LZW image data was not decoded or validated.", ImageCompatibilitySeverity::information);
    if (report.transparency_present.value_or(false)) finding(report, ImageCompatibilityFindingCode::transparency_present,
                                                             "A GIF graphic-control extension selects a transparent palette index.");
    return report;
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> inspect_svg(
    std::string_view bytes, ImageFormatCompatibilityReport report, const ImageFormatCompatibilityOptions& options) {
    std::size_t root{};
    std::size_t root_end{};
    bool unsafe_declarations{};
    if (!is_svg(bytes, options.maximum_svg_scan_bytes, root, root_end, unsafe_declarations)) {
        return invalid("The XML-like input has no safely identifiable SVG root tag within the configured scan bound.");
    }
    const auto tag = bytes.substr(root, root_end - root + 1U);
    report.width = svg_dimension(tag, "width");
    report.height = svg_dimension(tag, "height");
    report.metadata_scan_complete = bytes.size() <= options.maximum_svg_scan_bytes && !unsafe_declarations;
    report.embedded_color_profile_present = std::nullopt;
    report.transparency_present = std::nullopt;
    if (unsafe_declarations) {
        finding(report, ImageCompatibilityFindingCode::svg_declarations_not_processed,
                "SVG DTD or entity declarations were detected and left unprocessed; no external entity was read.",
                ImageCompatibilitySeverity::warning);
    }
    if (!report.metadata_scan_complete) {
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "SVG inspection stopped at the configured XML scan bound; attributes beyond it were not examined.",
                ImageCompatibilitySeverity::warning);
    }
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "SVG markup was not evaluated, rendered, or used to load external resources.", ImageCompatibilitySeverity::information);
    return report;
}

[[nodiscard]] bool set_intrinsic_features(ImageFormatCompatibilityReport& report) noexcept {
    switch (report.container) {
    case ImageFormatKind::jpeg:
        report.format_supports_embedded_color_profiles = true;
        report.embedded_color_profile_present = false;
        report.format_supports_transparency = false;
        report.transparency_present = false;
        return true;
    case ImageFormatKind::png:
    case ImageFormatKind::webp:
    case ImageFormatKind::tiff:
        report.format_supports_embedded_color_profiles = true;
        report.embedded_color_profile_present = false;
        report.format_supports_transparency = true;
        report.transparency_present = false;
        return true;
    case ImageFormatKind::avif:
    case ImageFormatKind::heif:
        // The HEIF/AVIF parser initializes and fills the optional profile/transparency
        // facts itself; setting them again here would discard its results.
        report.format_supports_embedded_color_profiles = true;
        report.format_supports_transparency = true;
        return true;
    case ImageFormatKind::gif:
        report.format_supports_embedded_color_profiles = false;
        report.embedded_color_profile_present = false;
        report.format_supports_transparency = true;
        report.transparency_present = false;
        return true;
    case ImageFormatKind::svg:
        report.format_supports_embedded_color_profiles = true;
        report.embedded_color_profile_present = std::nullopt;
        report.format_supports_transparency = true;
        report.transparency_present = std::nullopt;
        return true;
    case ImageFormatKind::unknown:
        return false;
    }
    return false;
}

struct BmffBox {
    std::string_view type;
    std::size_t start{};
    std::size_t payload{};
    std::size_t end{};
};

enum class BmffReadStatus { ok, limited, malformed };

[[nodiscard]] BmffReadStatus read_bmff_box(std::string_view bytes, std::size_t parent_end,
                                            std::size_t& cursor,
                                            ImageFormatCompatibilityReport& report,
                                            std::size_t maximum_chunks, BmffBox& box,
                                            std::string& error) {
    if (report.chunks_examined >= maximum_chunks) return BmffReadStatus::limited;
    if (cursor > parent_end || parent_end > bytes.size() || parent_end - cursor < 8U) {
        error = "An ISO base media box header is truncated or outside its parent.";
        return BmffReadStatus::malformed;
    }
    const auto start = cursor;
    const auto size32 = u32be(bytes, start);
    std::uint64_t box_size = size32;
    std::size_t header_size = 8U;
    if (size32 == 1U) {
        if (parent_end - start < 16U) {
            error = "An extended ISO base media box header is truncated.";
            return BmffReadStatus::malformed;
        }
        box_size = u64(bytes, start + 8U, false);
        header_size = 16U;
        if (box_size < header_size) {
            error = "An extended ISO base media box is smaller than its header.";
            return BmffReadStatus::malformed;
        }
    } else if (size32 == 0U) {
        box_size = static_cast<std::uint64_t>(parent_end - start);
    } else if (box_size < header_size) {
        error = "An ISO base media box is smaller than its header.";
        return BmffReadStatus::malformed;
    }
    const auto remaining = static_cast<std::uint64_t>(parent_end - start);
    if (box_size > remaining || box_size > std::numeric_limits<std::size_t>::max()) {
        error = "An ISO base media box extends beyond its parent or overflows the addressable input.";
        return BmffReadStatus::malformed;
    }
    const auto native_size = static_cast<std::size_t>(box_size);
    box = {bytes.substr(start + 4U, 4U), start, start + header_size, start + native_size};
    cursor = box.end;
    ++report.chunks_examined;
    return BmffReadStatus::ok;
}

struct BmffProperty {
    std::string_view type;
    std::size_t payload{};
    std::size_t end{};
};

struct BmffAssociation {
    std::uint32_t item_id{};
    std::vector<std::pair<std::uint16_t, bool>> properties;
};

struct BmffMeta {
    std::optional<std::uint32_t> primary_item_id;
    std::vector<BmffProperty> properties;
    std::vector<BmffAssociation> associations;
    bool has_ipco{};
    bool has_ipma{};
    bool has_iprp{};
};

enum class BmffParseStatus { complete, limited, malformed, cancelled };

[[nodiscard]] BmffParseStatus parse_ipco(std::string_view bytes, const BmffBox& box, BmffMeta& meta,
                                         ImageFormatCompatibilityReport& report, std::size_t maximum_chunks,
                                         std::stop_token cancellation, std::string& error) {
    if (meta.has_ipco) {
        error = "An item-properties box contains duplicate property containers.";
        return BmffParseStatus::malformed;
    }
    meta.has_ipco = true;
    std::size_t cursor = box.payload;
    while (cursor < box.end) {
        if (cancellation.stop_requested()) return BmffParseStatus::cancelled;
        BmffBox property_box;
        const auto status = read_bmff_box(bytes, box.end, cursor, report, maximum_chunks, property_box, error);
        if (status == BmffReadStatus::limited) return BmffParseStatus::limited;
        if (status == BmffReadStatus::malformed) return BmffParseStatus::malformed;
        if (meta.properties.size() >= maximum_chunks || meta.properties.size() >= 0x7FFFU) {
            return BmffParseStatus::limited;
        }
        meta.properties.push_back({property_box.type, property_box.payload, property_box.end});
    }
    return BmffParseStatus::complete;
}

[[nodiscard]] BmffParseStatus parse_ipma(std::string_view bytes, const BmffBox& box, BmffMeta& meta,
                                         ImageFormatCompatibilityReport& report, std::size_t maximum_chunks,
                                         std::stop_token cancellation, std::string& error) {
    if (meta.has_ipma) {
        error = "An item-properties box contains duplicate association tables.";
        return BmffParseStatus::malformed;
    }
    meta.has_ipma = true;
    if (box.end - box.payload < 8U) {
        error = "The item-property association box is truncated.";
        return BmffParseStatus::malformed;
    }
    const auto version = u8(bytes, box.payload);
    const auto flags = u24be(bytes, box.payload + 1U);
    if (version > 1U || (flags & ~1U) != 0U) {
        error = "The item-property association box uses an unsupported version or reserved flags.";
        return BmffParseStatus::malformed;
    }
    const bool wide_indices = (flags & 1U) != 0U;
    const auto entry_count = static_cast<std::size_t>(u32be(bytes, box.payload + 4U));
    if (entry_count > maximum_chunks) return BmffParseStatus::limited;
    const std::size_t item_id_size = version == 0U ? 2U : 4U;
    const auto minimum_entry_size = item_id_size + 1U;
    if (entry_count > (box.end - (box.payload + 8U)) / minimum_entry_size) {
        error = "The item-property association entry count exceeds the available bytes.";
        return BmffParseStatus::malformed;
    }
    std::size_t cursor = box.payload + 8U;
    std::size_t total_associations = 0U;
    for (std::size_t entry_index = 0U; entry_index < entry_count; ++entry_index) {
        if (cancellation.stop_requested()) return BmffParseStatus::cancelled;
        if (version == 0U) {
            if (box.end - cursor < 2U) {
                error = "An item-property association item ID is truncated.";
                return BmffParseStatus::malformed;
            }
        } else if (box.end - cursor < 4U) {
            error = "An item-property association item ID is truncated.";
            return BmffParseStatus::malformed;
        }
        const auto item_id = version == 0U ? static_cast<std::uint32_t>(u16be(bytes, cursor))
                                           : u32be(bytes, cursor);
        cursor += item_id_size;
        if (cursor >= box.end) {
            error = "An item-property association count is truncated.";
            return BmffParseStatus::malformed;
        }
        const auto association_count = static_cast<std::size_t>(u8(bytes, cursor++));
        if (association_count > maximum_chunks - std::min(maximum_chunks, total_associations)) {
            return BmffParseStatus::limited;
        }
        total_associations += association_count;
        const auto association_size = wide_indices ? 2U : 1U;
        if (association_count > (box.end - cursor) / association_size) {
            error = "An item-property association list is truncated.";
            return BmffParseStatus::malformed;
        }
        if (std::find_if(meta.associations.begin(), meta.associations.end(), [item_id](const auto& item) {
                return item.item_id == item_id;
            }) != meta.associations.end()) {
            error = "The item-property association table contains a duplicate item ID.";
            return BmffParseStatus::malformed;
        }
        BmffAssociation association;
        association.item_id = item_id;
        association.properties.reserve(association_count);
        for (std::size_t association_index = 0U; association_index < association_count; ++association_index) {
            if (cancellation.stop_requested()) return BmffParseStatus::cancelled;
            std::uint16_t encoded{};
            if (wide_indices) {
                encoded = u16be(bytes, cursor);
                cursor += 2U;
            } else {
                encoded = u8(bytes, cursor++);
            }
            const auto property_index = static_cast<std::uint16_t>(encoded & (wide_indices ? 0x7FFFU : 0x7FU));
            if (property_index == 0U) {
                error = "An item-property association uses the reserved zero property index.";
                return BmffParseStatus::malformed;
            }
            const auto essential = (encoded & (wide_indices ? 0x8000U : 0x80U)) != 0U;
            if (std::find_if(association.properties.begin(), association.properties.end(),
                             [property_index](const auto& item) { return item.first == property_index; }) !=
                association.properties.end()) {
                error = "An item-property association list repeats a property index.";
                return BmffParseStatus::malformed;
            }
            association.properties.emplace_back(property_index, essential);
        }
        meta.associations.push_back(std::move(association));
    }
    if (cursor != box.end) {
        error = "The item-property association box contains trailing bytes.";
        return BmffParseStatus::malformed;
    }
    return BmffParseStatus::complete;
}

[[nodiscard]] BmffParseStatus parse_iprp(std::string_view bytes, const BmffBox& box, BmffMeta& meta,
                                         ImageFormatCompatibilityReport& report, std::size_t maximum_chunks,
                                         std::stop_token cancellation, std::string& error) {
    if (meta.has_iprp) {
        error = "The image metadata box contains duplicate item-properties containers.";
        return BmffParseStatus::malformed;
    }
    meta.has_iprp = true;
    std::size_t cursor = box.payload;
    while (cursor < box.end) {
        if (cancellation.stop_requested()) return BmffParseStatus::cancelled;
        BmffBox child;
        const auto read_status = read_bmff_box(bytes, box.end, cursor, report, maximum_chunks, child, error);
        if (read_status == BmffReadStatus::limited) return BmffParseStatus::limited;
        if (read_status == BmffReadStatus::malformed) return BmffParseStatus::malformed;
        BmffParseStatus status = BmffParseStatus::complete;
        if (child.type == "ipco") {
            status = parse_ipco(bytes, child, meta, report, maximum_chunks, cancellation, error);
        } else if (child.type == "ipma") {
            status = parse_ipma(bytes, child, meta, report, maximum_chunks, cancellation, error);
        }
        if (status != BmffParseStatus::complete) return status;
    }
    return BmffParseStatus::complete;
}

[[nodiscard]] BmffParseStatus parse_meta(std::string_view bytes, const BmffBox& box, BmffMeta& meta,
                                         ImageFormatCompatibilityReport& report, std::size_t maximum_chunks,
                                         std::stop_token cancellation, std::string& error) {
    if (box.end - box.payload < 4U || u8(bytes, box.payload) != 0U ||
        u24be(bytes, box.payload + 1U) != 0U) {
        error = "The HEIF/AVIF metadata box has an unsupported full-box header.";
        return BmffParseStatus::malformed;
    }
    std::size_t cursor = box.payload + 4U;
    bool primary_found = false;
    while (cursor < box.end) {
        if (cancellation.stop_requested()) return BmffParseStatus::cancelled;
        BmffBox child;
        const auto read_status = read_bmff_box(bytes, box.end, cursor, report, maximum_chunks, child, error);
        if (read_status == BmffReadStatus::limited) return BmffParseStatus::limited;
        if (read_status == BmffReadStatus::malformed) return BmffParseStatus::malformed;
        if (child.type == "pitm") {
            if (primary_found || child.end - child.payload < 6U) {
                error = "The primary-item box is duplicated or truncated.";
                return BmffParseStatus::malformed;
            }
            const auto version = u8(bytes, child.payload);
            if (u24be(bytes, child.payload + 1U) != 0U || (version > 1U) ||
                child.end - child.payload != (version == 0U ? 6U : 8U)) {
                error = "The primary-item box uses unsupported flags, version, or length.";
                return BmffParseStatus::malformed;
            }
            meta.primary_item_id = version == 0U ? static_cast<std::uint32_t>(u16be(bytes, child.payload + 4U))
                                                 : u32be(bytes, child.payload + 4U);
            primary_found = true;
        } else if (child.type == "iprp") {
            const auto status = parse_iprp(bytes, child, meta, report, maximum_chunks, cancellation, error);
            if (status != BmffParseStatus::complete) return status;
        }
    }
    return BmffParseStatus::complete;
}

[[nodiscard]] bool parse_ispe(std::string_view bytes, const BmffProperty& property,
                              std::uint32_t& width, std::uint32_t& height) {
    if (property.end - property.payload != 12U || u8(bytes, property.payload) != 0U ||
        u24be(bytes, property.payload + 1U) != 0U) return false;
    width = u32be(bytes, property.payload + 4U);
    height = u32be(bytes, property.payload + 8U);
    return width != 0U && height != 0U;
}

struct PixiFacts {
    std::optional<std::uint16_t> uniform_depth;
    bool alpha_channel{};
    bool channel_depths_uniform{};
};

[[nodiscard]] bool parse_pixi(std::string_view bytes, const BmffProperty& property, PixiFacts& facts) {
    if (property.end - property.payload < 5U || u8(bytes, property.payload) != 0U) return false;
    const auto flags = u24be(bytes, property.payload + 1U);
    if ((flags & ~1U) != 0U) return false;
    const auto channel_count = static_cast<std::size_t>(u8(bytes, property.payload + 4U));
    if (channel_count == 0U || channel_count > property.end - (property.payload + 5U)) return false;
    std::size_t cursor = property.payload + 5U;
    std::optional<std::uint8_t> first_depth;
    bool uniform = true;
    for (std::size_t channel = 0U; channel < channel_count; ++channel) {
        const auto depth = u8(bytes, cursor++);
        if (depth == 0U) return false;
        if (!first_depth) first_depth = depth;
        else if (*first_depth != depth) uniform = false;
    }
    if ((flags & 1U) != 0U) {
        std::size_t alpha_count = 0U;
        for (std::size_t channel = 0U; channel < channel_count; ++channel) {
            if (cursor >= property.end) return false;
            const auto descriptor = u8(bytes, cursor++);
            const auto channel_idc = static_cast<std::uint8_t>(descriptor >> 5U);
            const bool subsampling = (descriptor & 0x02U) != 0U;
            const bool has_label = (descriptor & 0x01U) != 0U;
            if ((descriptor & 0x10U) != 0U || channel_idc > 7U) return false;
            if (channel_idc == 5U && ++alpha_count > 1U) return false;
            if (subsampling) {
                if (cursor >= property.end) return false;
                ++cursor;
            }
            if (has_label) {
                const auto end = bytes.find('\0', cursor);
                if (end == std::string_view::npos || end >= property.end) return false;
                cursor = end + 1U;
            }
        }
        facts.alpha_channel = alpha_count == 1U;
    }
    if (cursor != property.end) return false;
    facts.channel_depths_uniform = uniform;
    if (uniform && first_depth) facts.uniform_depth = *first_depth;
    return true;
}

enum class ColorPropertyResult { icc, non_icc, unknown, malformed };

[[nodiscard]] ColorPropertyResult parse_colr(std::string_view bytes, const BmffProperty& property) {
    const auto size = property.end - property.payload;
    if (size < 4U) return ColorPropertyResult::malformed;
    const auto type = bytes.substr(property.payload, 4U);
    if (type == "prof" || type == "rICC") return size > 4U ? ColorPropertyResult::icc : ColorPropertyResult::malformed;
    if (type == "nclx") return size == 11U ? ColorPropertyResult::non_icc : ColorPropertyResult::malformed;
    if (type == "nclc") return size == 10U ? ColorPropertyResult::non_icc : ColorPropertyResult::malformed;
    return ColorPropertyResult::unknown;
}

void mark_heif_incomplete(ImageFormatCompatibilityReport& report, std::string message) {
    report.metadata_scan_complete = false;
    finding(report, ImageCompatibilityFindingCode::item_properties_incomplete,
            std::move(message), ImageCompatibilitySeverity::warning);
}

[[nodiscard]] OperationResult<ImageFormatCompatibilityReport> parse_heif_family(
    std::string_view bytes, ImageFormatCompatibilityReport report, std::size_t maximum_chunks,
    std::stop_token cancellation) {
    std::string parse_error;
    BmffBox ftyp;
    std::size_t top_cursor = 0U;
    const auto ftyp_status = read_bmff_box(bytes, bytes.size(), top_cursor, report, maximum_chunks, ftyp, parse_error);
    if (ftyp_status == BmffReadStatus::limited) return invalid("The HEIF/AVIF file-type box exceeds the configured box limit.");
    if (ftyp_status == BmffReadStatus::malformed || ftyp.type != "ftyp" || ftyp.end - ftyp.payload < 8U ||
        (ftyp.end - ftyp.payload - 8U) % 4U != 0U) {
        return invalid(parse_error.empty() ? "The HEIF/AVIF file-type box has invalid bounds." : parse_error);
    }
    const auto major_brand = bytes.substr(ftyp.payload, 4U);
    bool avif = has_avif_brand(major_brand);
    bool heif = has_heif_brand(major_brand);
    const auto compatible_count = (ftyp.end - ftyp.payload - 8U) / 4U;
    const auto scanned_compatible = std::min(compatible_count, maximum_chunks);
    for (std::size_t index = 0U; index < scanned_compatible; ++index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto offset = ftyp.payload + 8U + index * 4U;
        const auto brand = bytes.substr(offset, 4U);
        avif = avif || has_avif_brand(brand);
        heif = heif || has_heif_brand(brand);
    }
    if (avif) report.container = ImageFormatKind::avif;
    else if (heif) report.container = ImageFormatKind::heif;
    else {
        // Not a HEIF/AVIF brand: leave the container unknown so the caller emits the
        // generic unrecognized-format finding instead of a structural error.
        report.metadata_scan_complete = false;
        return report;
    }
    report.format_supports_embedded_color_profiles = true;
    report.format_supports_transparency = true;
    report.embedded_color_profile_present = std::nullopt;
    report.transparency_present = std::nullopt;
    report.metadata_scan_complete = false;
    if (compatible_count > scanned_compatible) {
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "Compatible-brand inspection reached the configured count limit.", ImageCompatibilitySeverity::warning);
        finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
                "HEIF/AVIF coded image payloads were not decoded or validated.", ImageCompatibilitySeverity::information);
        return report;
    }

    BmffMeta meta;
    bool meta_found = false;
    bool limited = false;
    while (top_cursor < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        BmffBox top;
        const auto status = read_bmff_box(bytes, bytes.size(), top_cursor, report, maximum_chunks, top, parse_error);
        if (status == BmffReadStatus::limited) {
            limited = true;
            break;
        }
        if (status == BmffReadStatus::malformed) return invalid(parse_error);
        if (top.type == "meta") {
            if (meta_found) return invalid("The HEIF/AVIF file contains multiple metadata boxes.");
            meta_found = true;
            const auto meta_status = parse_meta(bytes, top, meta, report, maximum_chunks, cancellation, parse_error);
            if (meta_status == BmffParseStatus::malformed) return invalid(parse_error);
            if (meta_status == BmffParseStatus::cancelled) return cancelled();
            if (meta_status == BmffParseStatus::limited) {
                limited = true;
                break;
            }
        }
    }
    if (limited) {
        finding(report, ImageCompatibilityFindingCode::metadata_scan_limited,
                "HEIF/AVIF metadata inspection reached the configured box or item-count limit.",
                ImageCompatibilitySeverity::warning);
        finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
                "HEIF/AVIF coded image payloads were not decoded or validated.", ImageCompatibilitySeverity::information);
        return report;
    }
    if (!meta_found || !meta.primary_item_id || !meta.has_iprp || !meta.has_ipco || !meta.has_ipma) {
        mark_heif_incomplete(report,
            "HEIF/AVIF brands were identified, but complete primary-item properties were not available.");
        finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
                "HEIF/AVIF coded image payloads were not decoded or validated.", ImageCompatibilitySeverity::information);
        return report;
    }

    for (const auto& association : meta.associations) {
        if (cancellation.stop_requested()) return cancelled();
        for (const auto& [index, essential] : association.properties) {
            if (cancellation.stop_requested()) return cancelled();
            (void)essential;
            if (index > meta.properties.size()) return invalid("An item-property association references an unknown property index.");
        }
    }
    const auto primary = std::find_if(meta.associations.begin(), meta.associations.end(), [&](const auto& item) {
        return item.item_id == *meta.primary_item_id;
    });
    if (primary == meta.associations.end()) {
        mark_heif_incomplete(report, "The primary image item has no property-association entry.");
        finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
                "HEIF/AVIF coded image payloads were not decoded or validated.", ImageCompatibilitySeverity::information);
        return report;
    }
    std::vector<std::pair<std::string_view, std::size_t>> primary_types;
    bool essential_unknown = false;
    bool profile_found = false;
    bool profile_unknown = false;
    bool ispe_found = false;
    bool pixi_found = false;
    for (const auto& [index, essential] : primary->properties) {
        const auto& property = meta.properties[static_cast<std::size_t>(index) - 1U];
        if (property.type == "ispe" || property.type == "pixi" || property.type == "colr") {
            if (std::find_if(primary_types.begin(), primary_types.end(), [&](const auto& seen) {
                    return seen.first == property.type;
                }) != primary_types.end()) {
                return invalid("The primary image item has duplicate or conflicting " + std::string(property.type) + " properties.");
            }
            primary_types.emplace_back(property.type, static_cast<std::size_t>(index) - 1U);
            if (property.type == "ispe") {
                ispe_found = true;
                std::uint32_t width{};
                std::uint32_t height{};
                if (!parse_ispe(bytes, property, width, height)) return invalid("The primary image spatial-extent property is malformed.");
                report.width = width;
                report.height = height;
            } else if (property.type == "pixi") {
                pixi_found = true;
                PixiFacts facts;
                if (!parse_pixi(bytes, property, facts)) return invalid("The primary image pixel-information property is malformed.");
                report.bit_depth = facts.uniform_depth;
                if (facts.alpha_channel) report.transparency_present = true;
                if (!facts.channel_depths_uniform) essential_unknown = true;
            } else {
                const auto color = parse_colr(bytes, property);
                if (color == ColorPropertyResult::malformed) return invalid("The primary image color-information property is malformed.");
                if (color == ColorPropertyResult::icc) {
                    profile_found = true;
                } else if (color == ColorPropertyResult::unknown) {
                    profile_unknown = true;
                }
            }
        } else if (essential) {
            essential_unknown = true;
        }
    }
    const bool required_properties_missing = !ispe_found || !pixi_found;
    if (!profile_unknown) report.embedded_color_profile_present = profile_found;
    if (report.embedded_color_profile_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::embedded_color_profile,
                "An ICC color profile associated with the primary HEIF/AVIF image item was detected.");
    }
    if (report.transparency_present.value_or(false)) {
        finding(report, ImageCompatibilityFindingCode::transparency_present,
                "The primary HEIF/AVIF pixel-information property explicitly identifies an alpha channel.");
    }
    if (essential_unknown || profile_unknown || required_properties_missing) {
        mark_heif_incomplete(report, essential_unknown
            ? "The primary image has an essential property this inspector does not interpret, or its channel depths are not uniform."
            : (profile_unknown
                ? "The primary image has an unrecognized color-information property."
                : "The primary image is missing a spatial-extent or pixel-information property."));
    } else {
        report.metadata_scan_complete = true;
    }
    finding(report, ImageCompatibilityFindingCode::payload_not_decoded,
            "HEIF/AVIF item properties were inspected; coded image payloads were not decoded or validated.",
            ImageCompatibilitySeverity::information);
    return report;
}

void apply_engine(ImageFormatCompatibilityReport& report, const ImageFormatCompatibilityOptions& options) {
    report.engine.format = report.container;
    for (const auto& engine : options.engines) {
        if (engine.format == report.container) {
            report.engine = engine;
            break;
        }
    }
    report.engine.format = report.container;
    const bool optional = report.container == ImageFormatKind::heif || report.container == ImageFormatKind::avif;
    if (report.engine.decoder == ImageEngineStatus::unavailable) {
        finding(report, ImageCompatibilityFindingCode::decoder_unavailable,
                optional ? "No configured decoder can open this optional image format."
                         : "The configured image engine has no decoder for this format.",
                ImageCompatibilitySeverity::warning);
    } else if (report.engine.decoder == ImageEngineStatus::unknown) {
        finding(report, optional ? ImageCompatibilityFindingCode::optional_engine_status_unknown
                                 : ImageCompatibilityFindingCode::decoder_support_unknown,
                optional ? "Optional HEIF/AVIF decoder availability was not supplied by the integration."
                         : "Decoder availability was not supplied by the integration.",
                ImageCompatibilitySeverity::warning);
    }
    if (report.engine.encoder == ImageEngineStatus::unavailable) {
        finding(report, ImageCompatibilityFindingCode::encoder_unavailable,
                "The configured image engine has no encoder for this format.", ImageCompatibilitySeverity::warning);
    }
    if (report.embedded_color_profile_present.value_or(false) &&
        report.engine.decoder_preserves_color_profiles == false) {
        finding(report, ImageCompatibilityFindingCode::color_profile_may_be_lost,
                "The configured decoder does not preserve the detected embedded color profile.",
                ImageCompatibilitySeverity::warning);
    }
    if (report.transparency_present.value_or(false) &&
        report.engine.decoder_preserves_transparency == false) {
        finding(report, ImageCompatibilityFindingCode::transparency_may_be_lost,
                "The configured decoder does not preserve the detected transparency.", ImageCompatibilitySeverity::warning);
    }
    if (report.embedded_color_profile_present.value_or(false) &&
        report.engine.encoder_preserves_color_profiles == false) {
        finding(report, ImageCompatibilityFindingCode::color_profile_may_be_lost,
                "The configured encoder does not preserve the detected embedded color profile.",
                ImageCompatibilitySeverity::warning);
    }
    if (report.transparency_present.value_or(false) &&
        report.engine.encoder_preserves_transparency == false) {
        finding(report, ImageCompatibilityFindingCode::transparency_may_be_lost,
                "The configured encoder does not preserve the detected transparency.", ImageCompatibilitySeverity::warning);
    }
    const auto unsupported_depth = [depth = report.bit_depth](const std::vector<std::uint16_t>& supported) {
        return depth && !supported.empty() && std::find(supported.begin(), supported.end(), *depth) == supported.end();
    };
    if (report.bit_depth && unsupported_depth(report.engine.decoder_supported_bit_depths)) {
        finding(report, ImageCompatibilityFindingCode::unsupported_bit_depth,
                "The configured decoder does not list " + std::to_string(*report.bit_depth) +
                    " bits per sample among its supported depths.",
                ImageCompatibilitySeverity::warning);
    }
    if (report.bit_depth && unsupported_depth(report.engine.encoder_supported_bit_depths)) {
        finding(report, ImageCompatibilityFindingCode::unsupported_bit_depth,
                "The configured encoder does not list " + std::to_string(*report.bit_depth) +
                    " bits per sample among its supported depths.",
                ImageCompatibilitySeverity::warning);
    }
}

void validate_payload(ImageFormatCompatibilityReport& report, std::string_view bytes,
                      std::stop_token cancellation) {
    const auto remove_pending_finding = [&] {
        std::erase_if(report.findings, [](const ImageCompatibilityFinding& item) {
            return item.code == ImageCompatibilityFindingCode::payload_not_decoded;
        });
    };
    const auto unavailable = [&](std::string message) {
        remove_pending_finding();
        report.payload_decode_status = ImagePayloadDecodeStatus::unavailable;
        finding(report, ImageCompatibilityFindingCode::payload_decode_unavailable,
                std::move(message), ImageCompatibilitySeverity::warning);
    };
    const bool iso_bmff_still_image = report.container == ImageFormatKind::heif ||
                                      report.container == ImageFormatKind::avif;
    if (report.container != ImageFormatKind::jpeg && report.container != ImageFormatKind::png &&
        report.container != ImageFormatKind::webp && report.container != ImageFormatKind::tiff &&
        report.container != ImageFormatKind::gif && !iso_bmff_still_image) {
        unavailable("No safe first-frame raster decoder is configured for this container; SVG is never evaluated.");
        return;
    }
    RasterImageDecodeOptions decode_options;
    decode_options.maximum_input_bytes = std::min(bytes.size(), kRasterImageDecoderMaximumInputBytes);
    decode_options.validate_only = true;
    decode_options.allow_iso_bmff_still_image = iso_bmff_still_image;
    const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
    const auto decoded = decode_raster_image_bytes(
        std::span<const std::uint8_t>(data, bytes.size()), decode_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&decoded)) {
        if (error->code == OperationErrorCode::cancelled || cancellation.stop_requested()) return;
        remove_pending_finding();
        if (error->code == OperationErrorCode::unsupported) {
            unavailable("The linked FFmpeg build cannot decode this image container or codec; compressed pixels remain unvalidated.");
            return;
        }
        report.payload_decode_status = ImagePayloadDecodeStatus::failed;
        finding(report, ImageCompatibilityFindingCode::payload_decode_failed,
                "The bounded decoder could not decode the first image frame; compressed pixels remain unvalidated.",
                ImageCompatibilitySeverity::warning);
        return;
    }
    if (cancellation.stop_requested()) return;
    const auto& frame = std::get<DecodedRasterImage>(decoded);
    remove_pending_finding();
    report.payload_decode_status = ImagePayloadDecodeStatus::first_frame_decoded;
    report.payload_decoded = true;
    if (report.width && report.height) {
        report.decoded_dimensions_match = frame.width == *report.width && frame.height == *report.height;
    }
    finding(report, ImageCompatibilityFindingCode::payload_decoded,
            "The bounded software decoder produced the first image frame. Remaining animation frames or TIFF pages, when present, were not decoded.",
            ImageCompatibilitySeverity::information);
    if (report.decoded_dimensions_match == false) {
        finding(report, ImageCompatibilityFindingCode::payload_dimensions_mismatch,
                "Decoded frame dimensions differ from the dimensions reported by the container metadata parser.",
                ImageCompatibilitySeverity::warning);
    }
}

} // namespace

OperationResult<ImageFormatCompatibilityReport> inspect_image_format_compatibility(
    std::string_view bytes, const ImageFormatCompatibilityOptions& options, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kImageFormatCompatibilityMaximumInputBytes ||
        options.maximum_chunks == 0U || options.maximum_chunks > kImageFormatCompatibilityMaximumChunks ||
        options.maximum_svg_scan_bytes == 0U ||
        options.maximum_svg_scan_bytes > kImageFormatCompatibilityMaximumSvgScanBytes ||
        bytes.empty() || bytes.size() > options.maximum_input_bytes) {
        return invalid("The image input or configured parser limits are outside the supported bounds.");
    }
    if (options.engines.size() > 9U) return invalid("Engine availability exceeds the number of supported image formats.");
    for (std::size_t index = 0U; index < options.engines.size(); ++index) {
        const auto kind = options.engines[index].format;
        if (kind == ImageFormatKind::unknown) return invalid("Engine availability must name a known image format.");
        const auto valid_depth_list = [](const std::vector<std::uint16_t>& depths) {
            if (depths.size() > 16U) return false;
            for (std::size_t depth = 0U; depth < depths.size(); ++depth) {
                if (depths[depth] == 0U || depths[depth] > 64U) return false;
                if (std::find(depths.begin() + static_cast<std::ptrdiff_t>(depth + 1U), depths.end(),
                              depths[depth]) != depths.end()) return false;
            }
            return true;
        };
        if (!valid_depth_list(options.engines[index].decoder_supported_bit_depths) ||
            !valid_depth_list(options.engines[index].encoder_supported_bit_depths)) {
            return invalid("Engine bit-depth capability lists must contain unique values from 1 through 64.");
        }
        for (std::size_t other = index + 1U; other < options.engines.size(); ++other) {
            if (options.engines[other].format == kind) return invalid("Engine availability contains duplicate format entries.");
        }
    }

    ImageFormatCompatibilityReport report;
    report.input_bytes = bytes.size();
    if (bytes.size() >= 3U && at(bytes, 0U, "\xFF\xD8\xFF")) {
        report.container = ImageFormatKind::jpeg;
    } else if (at(bytes, 0U, "\x89PNG\r\n\x1A\n")) {
        report.container = ImageFormatKind::png;
    } else if (bytes.size() >= 12U && at(bytes, 0U, "RIFF") && at(bytes, 8U, "WEBP")) {
        report.container = ImageFormatKind::webp;
    } else if (at(bytes, 0U, std::string_view("II*\0", 4U)) ||
               at(bytes, 0U, std::string_view("MM\0*", 4U)) ||
               at(bytes, 0U, std::string_view("II+\0", 4U)) ||
               at(bytes, 0U, std::string_view("MM\0+", 4U))) {
        report.container = ImageFormatKind::tiff;
    } else if (at(bytes, 0U, "GIF87a") || at(bytes, 0U, "GIF89a")) {
        report.container = ImageFormatKind::gif;
    } else {
        std::size_t root{};
        std::size_t root_end{};
        bool declarations{};
        if (is_svg(bytes, options.maximum_svg_scan_bytes, root, root_end, declarations)) {
            report.container = ImageFormatKind::svg;
        } else if (bytes.size() >= 12U && at(bytes, 4U, "ftyp")) {
            auto heif_result = parse_heif_family(bytes, report, options.maximum_chunks, cancellation);
            if (std::holds_alternative<OperationError>(heif_result)) {
                return std::get<OperationError>(std::move(heif_result));
            }
            report = std::get<ImageFormatCompatibilityReport>(std::move(heif_result));
        }
    }

    if (report.container == ImageFormatKind::unknown) {
        report.metadata_scan_complete = false;
        report.engine.format = ImageFormatKind::unknown;
        finding(report, ImageCompatibilityFindingCode::unknown_format,
                "No supported image container signature was detected.", ImageCompatibilitySeverity::warning);
        return report;
    }
    (void)set_intrinsic_features(report);

    OperationResult<ImageFormatCompatibilityReport> parsed = report;
    switch (report.container) {
    case ImageFormatKind::jpeg: parsed = inspect_jpeg(bytes, std::move(report), options.maximum_chunks, cancellation); break;
    case ImageFormatKind::png: parsed = inspect_png(bytes, std::move(report), options.maximum_chunks, cancellation); break;
    case ImageFormatKind::webp: parsed = inspect_webp(bytes, std::move(report), options.maximum_chunks, cancellation); break;
    case ImageFormatKind::tiff: parsed = inspect_tiff(bytes, std::move(report), options.maximum_chunks, cancellation); break;
    case ImageFormatKind::gif: parsed = inspect_gif(bytes, std::move(report), options.maximum_chunks, cancellation); break;
    case ImageFormatKind::svg: parsed = inspect_svg(bytes, std::move(report), options); break;
    case ImageFormatKind::heif:
    case ImageFormatKind::avif: break;
    case ImageFormatKind::unknown: break;
    }
    if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(std::move(parsed));
    auto completed = std::get<ImageFormatCompatibilityReport>(std::move(parsed));
    apply_engine(completed, options);
    if (options.decode_payload) {
        validate_payload(completed, bytes, cancellation);
        if (cancellation.stop_requested()) return cancelled();
    }
    return completed;
}

std::string_view to_string(ImageFormatKind kind) noexcept {
    switch (kind) {
    case ImageFormatKind::unknown: return "unknown";
    case ImageFormatKind::jpeg: return "jpeg";
    case ImageFormatKind::png: return "png";
    case ImageFormatKind::webp: return "webp";
    case ImageFormatKind::tiff: return "tiff";
    case ImageFormatKind::gif: return "gif";
    case ImageFormatKind::svg: return "svg";
    case ImageFormatKind::heif: return "heif";
    case ImageFormatKind::avif: return "avif";
    }
    return "unknown";
}

std::string_view to_string(ImageEngineStatus status) noexcept {
    switch (status) {
    case ImageEngineStatus::available: return "available";
    case ImageEngineStatus::unavailable: return "unavailable";
    case ImageEngineStatus::unknown: return "unknown";
    case ImageEngineStatus::not_applicable: return "not_applicable";
    }
    return "unknown";
}

std::string_view to_string(ImageCompatibilitySeverity severity) noexcept {
    switch (severity) {
    case ImageCompatibilitySeverity::information: return "information";
    case ImageCompatibilitySeverity::warning: return "warning";
    case ImageCompatibilitySeverity::error: return "error";
    }
    return "warning";
}

std::string_view to_string(ImageCompatibilityFindingCode code) noexcept {
    switch (code) {
    case ImageCompatibilityFindingCode::decoder_unavailable: return "decoder_unavailable";
    case ImageCompatibilityFindingCode::encoder_unavailable: return "encoder_unavailable";
    case ImageCompatibilityFindingCode::decoder_support_unknown: return "decoder_support_unknown";
    case ImageCompatibilityFindingCode::unsupported_bit_depth: return "unsupported_bit_depth";
    case ImageCompatibilityFindingCode::color_profile_may_be_lost: return "color_profile_may_be_lost";
    case ImageCompatibilityFindingCode::transparency_may_be_lost: return "transparency_may_be_lost";
    case ImageCompatibilityFindingCode::embedded_color_profile: return "embedded_color_profile";
    case ImageCompatibilityFindingCode::transparency_present: return "transparency_present";
    case ImageCompatibilityFindingCode::metadata_scan_limited: return "metadata_scan_limited";
    case ImageCompatibilityFindingCode::item_properties_incomplete: return "item_properties_incomplete";
    case ImageCompatibilityFindingCode::svg_declarations_not_processed: return "svg_declarations_not_processed";
    case ImageCompatibilityFindingCode::optional_engine_status_unknown: return "optional_engine_status_unknown";
    case ImageCompatibilityFindingCode::payload_not_decoded: return "payload_not_decoded";
    case ImageCompatibilityFindingCode::payload_decoded: return "payload_decoded";
    case ImageCompatibilityFindingCode::payload_decode_unavailable: return "payload_decode_unavailable";
    case ImageCompatibilityFindingCode::payload_decode_failed: return "payload_decode_failed";
    case ImageCompatibilityFindingCode::payload_dimensions_mismatch: return "payload_dimensions_mismatch";
    case ImageCompatibilityFindingCode::unknown_format: return "unknown_format";
    }
    return "metadata_scan_limited";
}

std::string_view to_string(ImagePayloadDecodeStatus status) noexcept {
    switch (status) {
    case ImagePayloadDecodeStatus::not_requested: return "not_requested";
    case ImagePayloadDecodeStatus::first_frame_decoded: return "first_frame_decoded";
    case ImagePayloadDecodeStatus::unavailable: return "unavailable";
    case ImagePayloadDecodeStatus::failed: return "failed";
    }
    return "failed";
}

} // namespace nudglet::diagnostics
