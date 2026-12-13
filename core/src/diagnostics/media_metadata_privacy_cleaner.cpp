// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/media_metadata_privacy_cleaner.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <zlib.h>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint32_t kLocationMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::location);
constexpr std::uint32_t kDeviceMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::device);
constexpr std::uint32_t kSoftwareMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::recording_software);
constexpr std::uint32_t kTimestampMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::timestamps);
constexpr std::uint32_t kCommentMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::embedded_comments);
constexpr std::uint32_t kOtherMask = static_cast<std::uint32_t>(MetadataPrivacyCategory::other_metadata);
constexpr std::uint32_t kSensitiveMask = kLocationMask | kDeviceMask | kSoftwareMask | kTimestampMask | kCommentMask;
constexpr std::uint32_t kAllMetadataMask = kSensitiveMask | kOtherMask;
constexpr std::size_t kMaximumJpegMarkers = 65'536U;
constexpr std::size_t kMaximumPngChunks = 8'192U;
constexpr std::size_t kCancellationByteStride = 64U << 10U;

struct RemovalSpan {
    std::size_t start{};
    std::size_t end{};
};

struct ParseState {
    std::span<const std::byte> input;
    const MetadataRemovalSelection& selection;
    std::stop_token cancellation;
    MediaMetadataPrivacyCleanerReport& report;
    std::vector<RemovalSpan> removed_spans;
    std::size_t compressed_png_text_expanded_bytes{};
    bool has_selection{};
    bool selection_fully_applied{true};
};

[[nodiscard]] bool has_any_selection(const MetadataRemovalSelection& selection) noexcept {
    return selection.location || selection.device || selection.recording_software || selection.timestamps ||
           selection.embedded_comments || selection.other_metadata;
}

[[nodiscard]] std::uint32_t selected_category_mask(const MetadataRemovalSelection& selection) noexcept {
    std::uint32_t mask{};
    if (selection.location) {
        mask |= kLocationMask;
    }
    if (selection.device) {
        mask |= kDeviceMask;
    }
    if (selection.recording_software) {
        mask |= kSoftwareMask;
    }
    if (selection.timestamps) {
        mask |= kTimestampMask;
    }
    if (selection.embedded_comments) {
        mask |= kCommentMask;
    }
    return mask;
}

[[nodiscard]] bool is_selected(const ParseState& state, std::uint32_t possible_mask) noexcept {
    return state.selection.other_metadata ||
           (possible_mask & selected_category_mask(state.selection)) != 0U;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "Media metadata inspection was cancelled."};
}

[[nodiscard]] std::uint8_t byte_at(std::span<const std::byte> input, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(input[offset]);
}

[[nodiscard]] std::uint16_t read_u16_be(std::span<const std::byte> input, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(byte_at(input, offset)) << 8U) |
                                      static_cast<std::uint16_t>(byte_at(input, offset + 1U)));
}

[[nodiscard]] std::uint32_t read_u32_be(std::span<const std::byte> input, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(byte_at(input, offset)) << 24U) |
           (static_cast<std::uint32_t>(byte_at(input, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(input, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(byte_at(input, offset + 3U));
}

[[nodiscard]] bool equals_bytes(std::span<const std::byte> input, std::size_t offset,
                                std::string_view text) noexcept {
    if (offset > input.size() || text.size() > input.size() - offset) {
        return false;
    }
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if (byte_at(input, offset + index) != static_cast<std::uint8_t>(text[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool equals_ascii_case_insensitive(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < left.size(); ++index) {
        auto a = static_cast<unsigned char>(left[index]);
        auto b = static_cast<unsigned char>(right[index]);
        if (a >= static_cast<unsigned char>('A') && a <= static_cast<unsigned char>('Z')) {
            a = static_cast<unsigned char>(a + static_cast<unsigned char>('a' - 'A'));
        }
        if (b >= static_cast<unsigned char>('A') && b <= static_cast<unsigned char>('Z')) {
            b = static_cast<unsigned char>(b + static_cast<unsigned char>('a' - 'A'));
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool add_finding(ParseState& state, std::string_view block_type, std::size_t start,
                               std::size_t end, std::uint32_t possible_mask, bool may_remove) {
    if (state.report.findings.size() >= kMediaMetadataPrivacyCleanerMaximumFindings) {
        return false;
    }
    const bool remove = may_remove && is_selected(state, possible_mask);
    state.report.findings.push_back({block_type, static_cast<std::uint64_t>(start),
                                     static_cast<std::uint64_t>(end - start), possible_mask, remove});
    if (remove) {
        state.removed_spans.push_back({start, end});
        ++state.report.removed_block_count;
        state.report.removed_byte_count += static_cast<std::uint64_t>(end - start);
    } else if (!may_remove) {
        ++state.report.unclassified_metadata_retained_count;
        if (state.has_selection) {
            state.selection_fully_applied = false;
        }
    } else if (state.has_selection && is_selected(state, possible_mask)) {
        state.selection_fully_applied = false;
    }
    return true;
}

struct PngTextChunk {
    std::string_view keyword;
    std::span<const std::byte> compressed_text;
    bool is_compressed{};
};

[[nodiscard]] std::optional<PngTextChunk> png_text_chunk(std::span<const std::byte> input,
                                                          std::string_view chunk_type,
                                                          std::size_t data_offset,
                                                          std::size_t data_length,
                                                          std::stop_token cancellation,
                                                          bool& was_cancelled) noexcept {
    if (data_length == 0U) {
        return std::nullopt;
    }
    std::size_t null_offset = 0U;
    while (null_offset < data_length && byte_at(input, data_offset + null_offset) != 0U) {
        ++null_offset;
        if (null_offset % kCancellationByteStride == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return std::nullopt;
        }
    }
    if (null_offset == 0U || null_offset > 79U || null_offset >= data_length) {
        return std::nullopt;
    }
    const std::string_view keyword(reinterpret_cast<const char*>(input.data() + data_offset), null_offset);
    if (chunk_type == "tEXt") {
        return PngTextChunk{keyword, {}, false};
    }
    std::size_t cursor = null_offset + 1U;
    if (chunk_type == "zTXt") {
        if (cursor >= data_length || byte_at(input, data_offset + cursor) != 0U) {
            return std::nullopt;
        }
        const auto text_offset = data_offset + cursor + 1U;
        const auto text_length = data_length - cursor - 1U;
        return PngTextChunk{keyword, input.subspan(text_offset, text_length), true};
    }
    if (chunk_type != "iTXt" || cursor + 2U > data_length) {
        return std::nullopt;
    }
    const auto compression_flag = byte_at(input, data_offset + cursor);
    const auto compression_method = byte_at(input, data_offset + cursor + 1U);
    if (compression_flag > 1U || compression_method != 0U) {
        return std::nullopt;
    }
    cursor += 2U;
    while (cursor < data_length && byte_at(input, data_offset + cursor) != 0U) {
        ++cursor;
        if (cursor % kCancellationByteStride == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return std::nullopt;
        }
    }
    if (cursor >= data_length) {
        return std::nullopt;
    }
    ++cursor;
    while (cursor < data_length && byte_at(input, data_offset + cursor) != 0U) {
        ++cursor;
        if (cursor % kCancellationByteStride == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return std::nullopt;
        }
    }
    if (cursor >= data_length) {
        return std::nullopt;
    }
    const bool is_compressed = compression_flag == 1U;
    const auto text_offset = data_offset + cursor + 1U;
    const auto text_length = data_length - cursor - 1U;
    return PngTextChunk{keyword,
                        is_compressed ? input.subspan(text_offset, text_length) : std::span<const std::byte>{},
                        is_compressed};
}

[[nodiscard]] bool validate_png_deflate_stream(std::span<const std::byte> compressed,
                                               std::size_t already_expanded,
                                               std::size_t& expanded_bytes,
                                               std::stop_token cancellation,
                                               bool& was_cancelled) noexcept {
    if (compressed.empty() || compressed.size() > std::numeric_limits<uInt>::max() ||
        already_expanded > kMediaMetadataPrivacyCleanerMaximumExpandedTextBytes) {
        return false;
    }

    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) {
        return false;
    }
    struct InflateEnd final {
        z_stream& stream;
        ~InflateEnd() { inflateEnd(&stream); }
    } inflate_end{stream};
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(compressed.data()));
    stream.avail_in = static_cast<uInt>(compressed.size());

    constexpr std::size_t kOutputBufferBytes = 16U << 10U;
    std::array<std::byte, kOutputBufferBytes> output{};
    const std::size_t total_remaining = kMediaMetadataPrivacyCleanerMaximumExpandedTextBytes - already_expanded;
    const std::size_t output_limit = std::min(kMediaMetadataPrivacyCleanerMaximumExpandedTextStreamBytes,
                                              total_remaining);
    std::size_t stream_expanded{};
    for (;;) {
        if (cancellation.stop_requested()) {
            was_cancelled = true;
            return false;
        }
        const std::size_t remaining = output_limit - stream_expanded;
        const std::size_t buffer_size = std::min(output.size(), remaining + (remaining < output.size() ? 1U : 0U));
        stream.next_out = reinterpret_cast<Bytef*>(output.data());
        stream.avail_out = static_cast<uInt>(buffer_size);
        const uInt input_before = stream.avail_in;
        const int result = inflate(&stream, Z_NO_FLUSH);
        const std::size_t produced = buffer_size - stream.avail_out;
        if (produced > remaining) {
            return false;
        }
        stream_expanded += produced;
        if (result == Z_STREAM_END) {
            if (stream.avail_in != 0U) {
                return false;
            }
            expanded_bytes = stream_expanded;
            return true;
        }
        if (result != Z_OK || (stream.avail_in == 0U && produced == 0U) ||
            (stream.avail_out != 0U && stream.avail_in == 0U) ||
            (produced == 0U && stream.avail_in == input_before)) {
            return false;
        }
    }
}

[[nodiscard]] std::uint32_t classify_text_keyword(std::string_view keyword) noexcept {
    if (equals_ascii_case_insensitive(keyword, "location") ||
        equals_ascii_case_insensitive(keyword, "gps") ||
        equals_ascii_case_insensitive(keyword, "latitude") ||
        equals_ascii_case_insensitive(keyword, "longitude") ||
        equals_ascii_case_insensitive(keyword, "city") ||
        equals_ascii_case_insensitive(keyword, "country") ||
        equals_ascii_case_insensitive(keyword, "address")) {
        return kLocationMask;
    }
    if (equals_ascii_case_insensitive(keyword, "software") ||
        equals_ascii_case_insensitive(keyword, "creator tool") ||
        equals_ascii_case_insensitive(keyword, "processing software") ||
        equals_ascii_case_insensitive(keyword, "encoder") ||
        equals_ascii_case_insensitive(keyword, "writer")) {
        return kSoftwareMask;
    }
    if (equals_ascii_case_insensitive(keyword, "host computer") ||
        equals_ascii_case_insensitive(keyword, "device") ||
        equals_ascii_case_insensitive(keyword, "camera model")) {
        return kDeviceMask;
    }
    if (equals_ascii_case_insensitive(keyword, "creation time") ||
        equals_ascii_case_insensitive(keyword, "date created") ||
        equals_ascii_case_insensitive(keyword, "timestamp") ||
        equals_ascii_case_insensitive(keyword, "datetime") ||
        equals_ascii_case_insensitive(keyword, "date")) {
        return kTimestampMask;
    }
    if (equals_ascii_case_insensitive(keyword, "comment") ||
        equals_ascii_case_insensitive(keyword, "description") ||
        equals_ascii_case_insensitive(keyword, "title") ||
        equals_ascii_case_insensitive(keyword, "author") ||
        equals_ascii_case_insensitive(keyword, "copyright") ||
        equals_ascii_case_insensitive(keyword, "warning") ||
        equals_ascii_case_insensitive(keyword, "disclaimer") ||
        equals_ascii_case_insensitive(keyword, "source")) {
        return kCommentMask;
    }
    return kAllMetadataMask;
}

[[nodiscard]] bool has_png_signature(std::span<const std::byte> input) noexcept {
    constexpr std::array<std::uint8_t, 8U> signature{0x89U, 0x50U, 0x4EU, 0x47U,
                                                      0x0DU, 0x0AU, 0x1AU, 0x0AU};
    if (input.size() < signature.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < signature.size(); ++index) {
        if (byte_at(input, index) != signature[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] const std::array<std::uint32_t, 256U>& png_crc_table() noexcept {
    static const auto table = [] {
        std::array<std::uint32_t, 256U> values{};
        for (std::uint32_t index = 0U; index < 256U; ++index) {
            std::uint32_t crc = index;
            for (unsigned int bit = 0U; bit < 8U; ++bit) {
                crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
            }
            values[index] = crc;
        }
        return values;
    }();
    return table;
}

[[nodiscard]] std::optional<OperationError> crc32_png_chunk(std::span<const std::byte> input,
                                                            std::size_t type_offset,
                                                            std::size_t type_and_data_length,
                                                            std::stop_token cancellation,
                                                            std::uint32_t& result) noexcept {
    const auto& table = png_crc_table();
    std::uint32_t crc = 0xFFFF'FFFFU;
    for (std::size_t index = 0U; index < type_and_data_length; ++index) {
        if (index != 0U && index % kCancellationByteStride == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto table_index = static_cast<std::uint8_t>(crc ^ byte_at(input, type_offset + index));
        crc = table[table_index] ^ (crc >> 8U);
    }
    result = crc ^ 0xFFFF'FFFFU;
    return std::nullopt;
}

[[nodiscard]] bool is_png_known_preserved_chunk(std::string_view name) noexcept {
    return name == "PLTE" || name == "bKGD" || name == "hIST" || name == "tRNS" ||
           name == "acTL" || name == "fcTL" || name == "fdAT";
}

[[nodiscard]] bool is_png_known_display_metadata(std::string_view name) noexcept {
    return name == "pHYs" || name == "gAMA" || name == "cHRM" || name == "sRGB" ||
           name == "sBIT" || name == "sPLT" || name == "cICP" || name == "mDCv" ||
           name == "cLLi" || name == "oFFs" || name == "sCAL" || name == "pCAL";
}

[[nodiscard]] std::optional<OperationError> parse_png(ParseState& state) {
    if (!has_png_signature(state.input)) {
        return invalid_input("The PNG signature is malformed.");
    }
    std::size_t offset = 8U;
    std::size_t chunks{};
    bool saw_ihdr{};
    bool saw_idat{};
    bool idat_ended{};
    bool saw_iend{};
    while (offset < state.input.size()) {
        if (state.cancellation.stop_requested()) {
            return cancelled_error();
        }
        if (++chunks > kMaximumPngChunks || state.input.size() - offset < 12U) {
            return invalid_input("The PNG chunk count or framing is outside the supported bounds.");
        }
        const auto data_length_u32 = read_u32_be(state.input, offset);
        const auto data_length = static_cast<std::size_t>(data_length_u32);
        if (data_length > state.input.size() - offset - 12U) {
            return invalid_input("A PNG chunk extends beyond the supplied bytes.");
        }
        const auto type_offset = offset + 4U;
        const std::string_view name(reinterpret_cast<const char*>(state.input.data() + type_offset), 4U);
        for (const char character : name) {
            const auto value = static_cast<unsigned char>(character);
            if (!((value >= static_cast<unsigned char>('A') && value <= static_cast<unsigned char>('Z')) ||
                  (value >= static_cast<unsigned char>('a') && value <= static_cast<unsigned char>('z')))) {
                return invalid_input("A PNG chunk type contains an invalid character.");
            }
        }
        if (name[2] >= 'a' && name[2] <= 'z') {
            return invalid_input("A PNG chunk uses a reserved chunk-name bit.");
        }
        const auto data_offset = offset + 8U;
        const auto crc_offset = data_offset + data_length;
        const auto chunk_end = crc_offset + 4U;
        std::uint32_t computed_crc{};
        if (auto error = crc32_png_chunk(state.input, type_offset, 4U + data_length,
                                         state.cancellation, computed_crc)) {
            return *error;
        }
        if (computed_crc != read_u32_be(state.input, crc_offset)) {
            return invalid_input("A PNG chunk checksum is invalid.");
        }

        if (chunks == 1U && name != "IHDR") {
            return invalid_input("PNG image header is missing or out of order.");
        }
        if (name == "IHDR") {
            if (saw_ihdr || chunks != 1U || data_length != 13U || read_u32_be(state.input, data_offset) == 0U ||
                read_u32_be(state.input, data_offset + 4U) == 0U) {
                return invalid_input("The PNG image header is invalid.");
            }
            saw_ihdr = true;
        } else if (name == "IDAT") {
            if (!saw_ihdr || idat_ended) {
                return invalid_input("PNG image-data chunks are out of order.");
            }
            saw_idat = true;
        } else {
            if (saw_idat && !saw_iend) {
                idat_ended = true;
            }
        }

        if (name == "IEND") {
            if (data_length != 0U || !saw_ihdr || !saw_idat) {
                return invalid_input("The PNG end chunk is invalid or image data is missing.");
            }
            saw_iend = true;
            offset = chunk_end;
            if (offset != state.input.size()) {
                return invalid_input("Bytes follow the PNG end chunk and cannot be safely classified.");
            }
            break;
        }

        if (name == "eXIf") {
            if (!add_finding(state, "PNG eXIf metadata", offset, chunk_end, kAllMetadataMask, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else if (name == "tIME") {
            if (data_length != 7U) {
                return invalid_input("The PNG modification-time chunk has an invalid length.");
            }
            if (!add_finding(state, "PNG modification time", offset, chunk_end, kTimestampMask, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else if (name == "tEXt" || name == "zTXt" || name == "iTXt") {
            bool text_cancelled{};
            const auto text_chunk = png_text_chunk(state.input, name, data_offset, data_length,
                                                   state.cancellation, text_cancelled);
            if (text_cancelled) {
                return cancelled_error();
            }
            if (!text_chunk.has_value()) {
                return invalid_input("A PNG text chunk has malformed framing.");
            }
            if (text_chunk->is_compressed) {
                std::size_t expanded_bytes{};
                bool inflate_cancelled{};
                if (!validate_png_deflate_stream(text_chunk->compressed_text,
                                                 state.compressed_png_text_expanded_bytes,
                                                 expanded_bytes, state.cancellation, inflate_cancelled)) {
                    if (inflate_cancelled) {
                        return cancelled_error();
                    }
                    return invalid_input("A compressed PNG text value is malformed or exceeds the bounded inspection limit.");
                }
                state.compressed_png_text_expanded_bytes += expanded_bytes;
                ++state.report.compressed_png_text_streams_validated;
            }
            const auto categories = classify_text_keyword(text_chunk->keyword);
            std::string_view label = "PNG text metadata";
            if (name == "zTXt") {
                label = "PNG compressed text metadata";
            } else if (name == "iTXt") {
                label = "PNG international text metadata";
            }
            if (!add_finding(state, label, offset, chunk_end, categories, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else if (name == "iCCP") {
            if (!add_finding(state, "PNG embedded color profile", offset, chunk_end, kOtherMask, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else if (is_png_known_display_metadata(name)) {
            if (!add_finding(state, "PNG display and resolution metadata", offset, chunk_end, kOtherMask, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else if (name == "IHDR" || name == "IDAT" || name == "IEND" || is_png_known_preserved_chunk(name)) {
            // These chunks carry image coding, display, animation, or color characteristics rather
            // than the personal metadata categories handled by this cleaner.
        } else if ((static_cast<unsigned char>(name[0]) & 0x20U) != 0U) {
            if (!add_finding(state, "Unknown PNG ancillary metadata", offset, chunk_end,
                             kAllMetadataMask, true)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        } else {
            if (!add_finding(state, "Unclassified PNG critical chunk", offset, chunk_end,
                             kAllMetadataMask, false)) {
                return invalid_input("The PNG metadata block count exceeds the supported limit.");
            }
        }
        offset = chunk_end;
    }
    if (!saw_ihdr || !saw_idat || !saw_iend || offset != state.input.size()) {
        return invalid_input("The PNG chunk stream is incomplete.");
    }
    return std::nullopt;
}

[[nodiscard]] bool is_jpeg_sof_marker(std::uint8_t marker) noexcept {
    return (marker >= 0xC0U && marker <= 0xC3U) || (marker >= 0xC5U && marker <= 0xC7U) ||
           (marker >= 0xC9U && marker <= 0xCBU) || (marker >= 0xCDU && marker <= 0xCFU);
}

[[nodiscard]] bool is_jpeg_standalone_marker(std::uint8_t marker) noexcept {
    return marker == 0x01U || marker == 0xD8U || marker == 0xD9U ||
           (marker >= 0xD0U && marker <= 0xD7U);
}

struct JpegMetadataDescription {
    std::string_view label;
    std::uint32_t categories{};
};

[[nodiscard]] std::optional<JpegMetadataDescription> classify_jpeg_app(std::span<const std::byte> input,
                                                                       std::uint8_t marker,
                                                                       std::size_t payload_offset,
                                                                       std::size_t payload_length) noexcept {
    if (marker == 0xFEU) {
        return JpegMetadataDescription{"JPEG comment", kAllMetadataMask};
    }
    if (marker < 0xE0U || marker > 0xEFU) {
        return std::nullopt;
    }
    constexpr std::string_view exif_prefix{"Exif\0\0", 6U};
    if (marker == 0xE1U && payload_length >= exif_prefix.size() &&
        equals_bytes(input, payload_offset, exif_prefix)) {
        return JpegMetadataDescription{"JPEG EXIF block", kAllMetadataMask};
    }
    constexpr std::string_view xmp_prefix{"http://ns.adobe.com/xap/1.0/\0", 29U};
    if (marker == 0xE1U && payload_length >= xmp_prefix.size() &&
        equals_bytes(input, payload_offset, xmp_prefix)) {
        return JpegMetadataDescription{"JPEG XMP block", kAllMetadataMask};
    }
    constexpr std::string_view extended_xmp_prefix{"http://ns.adobe.com/xmp/extension/\0", 35U};
    if (marker == 0xE1U && payload_length >= extended_xmp_prefix.size() &&
        equals_bytes(input, payload_offset, extended_xmp_prefix)) {
        return JpegMetadataDescription{"JPEG extended XMP block", kAllMetadataMask};
    }
    constexpr std::string_view icc_prefix{"ICC_PROFILE\0", 12U};
    if (marker == 0xE2U && payload_length >= icc_prefix.size() && equals_bytes(input, payload_offset, icc_prefix)) {
        return JpegMetadataDescription{"JPEG ICC color profile", kOtherMask};
    }
    constexpr std::string_view photoshop_prefix{"Photoshop 3.0\0", 14U};
    if (marker == 0xEDU && ((payload_length >= photoshop_prefix.size() &&
                             equals_bytes(input, payload_offset, photoshop_prefix)) ||
                            (payload_length >= 19U && equals_bytes(input, payload_offset, "Adobe_Photoshop2.5:")))) {
        return JpegMetadataDescription{"JPEG Photoshop/IPTC block", kAllMetadataMask};
    }
    if (marker == 0xE0U) {
        return JpegMetadataDescription{"JPEG APP0/JFIF metadata", kOtherMask};
    }
    return JpegMetadataDescription{"JPEG application metadata", kAllMetadataMask};
}

[[nodiscard]] std::optional<OperationError> scan_jpeg_entropy(ParseState& state, std::size_t& offset) {
    std::size_t bytes_since_check{};
    while (offset < state.input.size()) {
        if (byte_at(state.input, offset) != 0xFFU) {
            ++offset;
            if (++bytes_since_check >= kCancellationByteStride) {
                bytes_since_check = 0U;
                if (state.cancellation.stop_requested()) {
                    return cancelled_error();
                }
            }
            continue;
        }
        const auto marker_start = offset;
        auto code_offset = offset + 1U;
        while (code_offset < state.input.size() && byte_at(state.input, code_offset) == 0xFFU) {
            ++code_offset;
            if ((code_offset - marker_start) % kCancellationByteStride == 0U &&
                state.cancellation.stop_requested()) {
                return cancelled_error();
            }
        }
        if (code_offset >= state.input.size()) {
            return invalid_input("A JPEG scan ends with an incomplete marker.");
        }
        const auto marker = byte_at(state.input, code_offset);
        if (marker == 0x00U || (marker >= 0xD0U && marker <= 0xD7U)) {
            offset = code_offset + 1U;
            bytes_since_check += offset - marker_start;
            if (bytes_since_check >= kCancellationByteStride) {
                bytes_since_check = 0U;
                if (state.cancellation.stop_requested()) {
                    return cancelled_error();
                }
            }
            continue;
        }
        offset = marker_start;
        return std::nullopt;
    }
    return invalid_input("A JPEG scan is truncated before its following marker.");
}

[[nodiscard]] std::optional<OperationError> parse_jpeg(ParseState& state) {
    if (state.input.size() < 4U || byte_at(state.input, 0U) != 0xFFU || byte_at(state.input, 1U) != 0xD8U) {
        return invalid_input("The JPEG start marker is malformed.");
    }
    std::size_t offset = 2U;
    std::size_t marker_count{};
    bool saw_frame{};
    bool saw_scan{};
    bool saw_eoi{};
    while (offset < state.input.size()) {
        if (state.cancellation.stop_requested()) {
            return cancelled_error();
        }
        if (++marker_count > kMaximumJpegMarkers || byte_at(state.input, offset) != 0xFFU) {
            return invalid_input("The JPEG marker stream is malformed or exceeds its supported bounds.");
        }
        const auto marker_start = offset;
        while (offset < state.input.size() && byte_at(state.input, offset) == 0xFFU) {
            ++offset;
            if ((offset - marker_start) % kCancellationByteStride == 0U &&
                state.cancellation.stop_requested()) {
                return cancelled_error();
            }
        }
        if (offset >= state.input.size()) {
            return invalid_input("The JPEG marker stream is truncated.");
        }
        const auto marker = byte_at(state.input, offset++);
        if (marker == 0x00U) {
            return invalid_input("A stuffed JPEG byte appears outside an entropy-coded scan.");
        }
        if (marker == 0xD9U) {
            saw_eoi = true;
            if (!saw_frame || !saw_scan || offset != state.input.size()) {
                return invalid_input("The JPEG end marker is misplaced or trailing bytes are present.");
            }
            break;
        }
        if (marker == 0xD8U || (marker >= 0xD0U && marker <= 0xD7U)) {
            return invalid_input("A JPEG standalone marker is misplaced.");
        }
        if (marker == 0x01U) {
            continue;
        }
        if (offset + 2U > state.input.size()) {
            return invalid_input("A JPEG segment length is truncated.");
        }
        const auto segment_length = static_cast<std::size_t>(read_u16_be(state.input, offset));
        if (segment_length < 2U || segment_length > state.input.size() - offset) {
            return invalid_input("A JPEG segment extends beyond the supplied bytes.");
        }
        const auto payload_offset = offset + 2U;
        const auto payload_length = segment_length - 2U;
        const auto segment_end = offset + segment_length;
        if (is_jpeg_sof_marker(marker)) {
            saw_frame = true;
        }
        if (marker == 0xDAU) {
            if (!saw_frame) {
                return invalid_input("A JPEG scan precedes its frame header.");
            }
            saw_scan = true;
        }
        if (const auto description = classify_jpeg_app(state.input, marker, payload_offset, payload_length)) {
            if (!add_finding(state, description->label, marker_start, segment_end,
                             description->categories, true)) {
                return invalid_input("The JPEG metadata block count exceeds the supported limit.");
            }
        }
        offset = segment_end;
        if (marker == 0xDAU) {
            if (auto error = scan_jpeg_entropy(state, offset)) {
                return *error;
            }
        }
    }
    if (!saw_frame || !saw_scan || !saw_eoi || offset != state.input.size()) {
        return invalid_input("The JPEG marker stream is incomplete.");
    }
    return std::nullopt;
}

void assemble_output(ParseState& state) {
    auto& report = state.report;
    report.cleaned_bytes.reserve(state.input.size() - static_cast<std::size_t>(report.removed_byte_count));
    std::size_t cursor{};
    for (const auto& span : state.removed_spans) {
        report.cleaned_bytes.insert(report.cleaned_bytes.end(), state.input.begin() + static_cast<std::ptrdiff_t>(cursor),
                                   state.input.begin() + static_cast<std::ptrdiff_t>(span.start));
        cursor = span.end;
    }
    report.cleaned_bytes.insert(report.cleaned_bytes.end(), state.input.begin() + static_cast<std::ptrdiff_t>(cursor),
                               state.input.end());
    report.output_bytes = report.cleaned_bytes.size();
    report.changed = report.output_bytes != report.input_bytes;
    report.selection_fully_applied = state.selection_fully_applied;
    report.embedded_image_payloads_inspected = false;
}

} // namespace

OperationResult<MediaMetadataPrivacyCleanerReport>
inspect_and_clean_media_metadata(std::span<const std::byte> input,
                                 const MetadataRemovalSelection& selection,
                                 const MediaMetadataPrivacyCleanerOptions& options,
                                 std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    const auto byte_limit = std::min(options.maximum_input_bytes,
                                     kMediaMetadataPrivacyCleanerMaximumInputBytes);
    if (byte_limit == 0U || input.empty() || input.size() > byte_limit) {
        return invalid_input("Media data is empty or exceeds the configured analysis limit.");
    }

    MediaMetadataPrivacyCleanerReport report;
    report.input_bytes = input.size();
    report.findings.reserve(std::min(input.size() / 8U, kMediaMetadataPrivacyCleanerMaximumFindings));
    ParseState state{input, selection, cancellation, report, {}, has_any_selection(selection), true};

    if (has_png_signature(input)) {
        report.format = MetadataMediaFormat::png;
        if (auto error = parse_png(state)) {
            return *error;
        }
    } else if (input.size() >= 2U && byte_at(input, 0U) == 0xFFU && byte_at(input, 1U) == 0xD8U) {
        report.format = MetadataMediaFormat::jpeg;
        if (auto error = parse_jpeg(state)) {
            return *error;
        }
    } else {
        return OperationError{OperationErrorCode::unsupported,
                              "Only complete JPEG and PNG images are supported."};
    }

    assemble_output(state);
    return report;
}

std::string_view to_string(MetadataMediaFormat format) noexcept {
    switch (format) {
    case MetadataMediaFormat::jpeg:
        return "jpeg";
    case MetadataMediaFormat::png:
        return "png";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
