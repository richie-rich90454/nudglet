// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_metadata_privacy_auditor.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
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

constexpr std::uint32_t kLocation = static_cast<std::uint32_t>(ImagePrivacyCategory::location);
constexpr std::uint32_t kDevice = static_cast<std::uint32_t>(ImagePrivacyCategory::device_identifier);
constexpr std::uint32_t kTimestamp = static_cast<std::uint32_t>(ImagePrivacyCategory::timestamp);
constexpr std::uint32_t kSoftware = static_cast<std::uint32_t>(ImagePrivacyCategory::editing_software);
constexpr std::uint32_t kComments = static_cast<std::uint32_t>(ImagePrivacyCategory::comments_and_authorship);
constexpr std::uint32_t kOpaque = static_cast<std::uint32_t>(ImagePrivacyCategory::opaque_metadata);
constexpr std::uint32_t kSensitive = kLocation | kDevice | kTimestamp | kSoftware | kComments;
constexpr std::size_t kMaximumJpegMarkers = 65'536U;
constexpr std::size_t kMaximumPngChunks = 8'192U;
constexpr std::size_t kMaximumTiffDirectories = 64U;
constexpr std::size_t kMaximumTiffEntries = 8'192U;
constexpr std::size_t kMaximumIptcDatasets = 8'192U;
constexpr std::size_t kCancellationStride = 64U << 10U;
constexpr std::size_t kMaximumXmpPacketBytes = 1U << 20U;
constexpr std::size_t kMaximumJpegExtendedXmpChunks = 4'096U;
constexpr std::size_t kMaximumJpegExtendedXmpGroups = 16U;
constexpr std::size_t kMaximumJpegExtendedXmpAggregateBytes = 4U << 20U;

struct FindingDraft {
    ImageMetadataField field{ImageMetadataField::opaque_metadata};
    std::string_view source;
    std::size_t offset{};
    std::size_t count{};
    std::uint32_t categories{};
    std::size_t tiff_entry_index{std::numeric_limits<std::size_t>::max()};
};

struct RemovalSpan {
    std::size_t begin{};
    std::size_t end{};
};

struct PngTimePatch {
    std::size_t chunk_begin{};
    std::size_t data_offset{};
    std::size_t crc_offset{};
    PngModificationTime value{};
};

struct WebpHeaderPatch {
    std::size_t flags_offset{};
    std::uint8_t clear_flags{};
};

struct TiffEntryEdit {
    std::size_t entry_offset{};
    std::size_t value_offset{};
    std::size_t value_bytes{};
    std::uint16_t tag{};
    std::uint16_t type{};
    std::uint32_t count{};
    std::uint32_t categories{};
    bool metadata{};
    bool selected{};
    bool removed{};
};

struct TiffDirectoryEdit {
    std::size_t offset{};
    std::size_t original_size{};
    std::vector<std::size_t> entry_indices;
    std::uint32_t next_ifd{};
    std::uint32_t original_next_ifd{};
    bool thumbnail{};
};

struct AuditState {
    std::span<const std::byte> input;
    const ImageMetadataPrivacyAuditorOptions& options;
    std::stop_token cancellation;
    ImageMetadataPrivacyAuditorReport& report;
    std::vector<RemovalSpan> removals;
    std::vector<PngTimePatch> png_time_patches;
    std::optional<WebpHeaderPatch> webp_header_patch;
    std::vector<TiffEntryEdit> tiff_entries;
    std::vector<TiffDirectoryEdit> tiff_directories;
    std::vector<RemovalSpan> tiff_zero_ranges;
    std::uint32_t selected_categories{};
    bool has_selection{};
    bool all_selected_applied{true};
    bool standalone_tiff{};
};

struct XmpSourceRange {
    std::size_t packet_offset{};
    std::size_t packet_length{};
    std::size_t source_offset{};
    std::size_t byte_count{};
    bool whole_source_block{};
};

[[nodiscard]] bool parse_tiff_metadata(AuditState& state, std::size_t base, std::size_t length,
                                       std::vector<FindingDraft>& findings);
[[nodiscard]] bool scan_xmp(AuditState& state, std::string_view xml, std::size_t absolute_offset,
                            std::vector<FindingDraft>& findings,
                            std::vector<std::string>* extended_xmp_references = nullptr,
                            std::span<const XmpSourceRange> source_ranges = {});
[[nodiscard]] bool mark_xmp_uninspected(AuditState& state, std::vector<FindingDraft>& findings,
                                        std::size_t absolute_offset, std::size_t byte_count,
                                        std::string_view limitation);

struct ExtendedXmpChunk {
    std::string guid;
    std::uint32_t full_length{};
    std::uint32_t packet_offset{};
    std::size_t data_offset{};
    std::size_t data_length{};
    std::size_t marker_begin{};
    std::size_t segment_end{};
};

class SensitiveString final {
public:
    ~SensitiveString() {
        volatile char* const bytes = value.data();
        for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = '\0';
    }

    SensitiveString() = default;
    SensitiveString(const SensitiveString&) = delete;
    SensitiveString& operator=(const SensitiveString&) = delete;

    std::string value;
};

enum class TiffDirectoryKind { primary, exif, gps, interoperability, thumbnail, sub_ifd };

struct TiffDirectory {
    std::uint32_t offset{};
    TiffDirectoryKind kind{TiffDirectoryKind::primary};
};

struct TiffContext {
    AuditState& state;
    std::size_t base{};
    std::size_t length{};
    bool little_endian{};
    std::vector<FindingDraft>& findings;
    std::vector<TiffDirectory> queued_directories;
    std::vector<TiffDirectory> visited_directories;
    std::size_t entries_seen{};
    bool has_maker_note{};
    bool has_unknown_tags{};
    bool has_thumbnail{};
    bool standalone{};
    bool has_conflicting_roles{};
    std::vector<TiffEntryEdit> entry_edits;
    std::vector<TiffDirectoryEdit> directory_edits;
};

[[nodiscard]] std::uint8_t byte_at(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] bool range_fits(std::size_t total, std::size_t offset, std::size_t count) noexcept {
    return offset <= total && count <= total - offset;
}

[[nodiscard]] std::uint16_t read_u16_be(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(byte_at(bytes, offset)) << 8U) |
                                      static_cast<std::uint16_t>(byte_at(bytes, offset + 1U)));
}

[[nodiscard]] std::uint32_t read_u32_be(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(byte_at(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(byte_at(bytes, offset + 3U));
}

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(byte_at(bytes, offset)) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint16_t read_u16(std::span<const std::byte> bytes, std::size_t offset,
                                     bool little_endian) noexcept {
    const auto first = byte_at(bytes, offset);
    const auto second = byte_at(bytes, offset + 1U);
    return little_endian
               ? static_cast<std::uint16_t>(first | (static_cast<std::uint16_t>(second) << 8U))
               : static_cast<std::uint16_t>((static_cast<std::uint16_t>(first) << 8U) | second);
}

[[nodiscard]] std::uint32_t read_u32(std::span<const std::byte> bytes, std::size_t offset,
                                     bool little_endian) noexcept {
    const auto a = static_cast<std::uint32_t>(byte_at(bytes, offset));
    const auto b = static_cast<std::uint32_t>(byte_at(bytes, offset + 1U));
    const auto c = static_cast<std::uint32_t>(byte_at(bytes, offset + 2U));
    const auto d = static_cast<std::uint32_t>(byte_at(bytes, offset + 3U));
    return little_endian ? (a | (b << 8U) | (c << 16U) | (d << 24U))
                         : ((a << 24U) | (b << 16U) | (c << 8U) | d);
}

[[nodiscard]] bool bytes_equal(std::span<const std::byte> bytes, std::size_t offset,
                               std::string_view text) noexcept {
    if (!range_fits(bytes.size(), offset, text.size())) {
        return false;
    }
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if (byte_at(bytes, offset + index) != static_cast<std::uint8_t>(text[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ascii_equal_fold(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < left.size(); ++index) {
        auto a = static_cast<unsigned char>(left[index]);
        auto b = static_cast<unsigned char>(right[index]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "Image metadata inspection was cancelled."};
}

void add_limitation(ImageMetadataPrivacyAuditorReport& report, std::string_view limitation) {
    if (std::find(report.limitations.begin(), report.limitations.end(), limitation) == report.limitations.end()) {
        report.limitations.push_back(limitation);
    }
}

[[nodiscard]] bool append_draft(std::vector<FindingDraft>& findings, ImageMetadataField field,
                                std::string_view source, std::size_t offset, std::size_t count,
                                std::uint32_t categories) {
    if (findings.size() >= kImageMetadataPrivacyAuditorMaximumFindings) return false;
    findings.push_back({field, source, offset, count, categories});
    return true;
}

[[nodiscard]] bool selected(const AuditState& state, std::uint32_t categories) noexcept {
    return state.options.removal.all_supported_metadata || (categories & state.selected_categories) != 0U;
}

void count_finding(ImageMetadataPrivacyAuditorReport& report, ImageMetadataField field) noexcept {
    switch (field) {
    case ImageMetadataField::gps_coordinates:
        ++report.gps_item_count;
        break;
    case ImageMetadataField::camera_serial_number:
    case ImageMetadataField::device_identifier:
        ++report.device_identifier_item_count;
        break;
    case ImageMetadataField::capture_timestamp:
    case ImageMetadataField::modification_timestamp:
    case ImageMetadataField::png_modification_time:
        ++report.timestamp_item_count;
        break;
    case ImageMetadataField::editing_software:
        ++report.editing_software_item_count;
        break;
    case ImageMetadataField::comments_and_authorship:
        ++report.comment_item_count;
        break;
    case ImageMetadataField::embedded_thumbnail:
        ++report.embedded_thumbnail_count;
        break;
    case ImageMetadataField::opaque_metadata:
        break;
    }
}

[[nodiscard]] bool add_metadata_block(AuditState& state, std::size_t begin, std::size_t end,
                                      std::vector<FindingDraft> findings, bool removable,
                                      std::uint32_t fallback_categories = kSensitive | kOpaque) {
    if (findings.empty()) {
        findings.push_back({ImageMetadataField::opaque_metadata, "Unclassified image metadata",
                            begin, end - begin, fallback_categories});
    }
    if (findings.size() > kImageMetadataPrivacyAuditorMaximumFindings - state.report.findings.size()) {
        return false;
    }
    std::uint32_t block_categories{};
    bool block_has_opaque_metadata{};
    for (const auto& item : findings) {
        block_categories |= item.categories;
        block_has_opaque_metadata = block_has_opaque_metadata || item.field == ImageMetadataField::opaque_metadata;
    }
    const bool remove_block = removable && selected(state, block_categories);
    const auto original_finding_count = state.report.findings.size();
    for (const auto& item : findings) {
        const bool item_selected = selected(state, item.categories);
        state.report.findings.push_back({item.field, item.source, static_cast<std::uint64_t>(item.offset),
                                         static_cast<std::uint64_t>(item.count), item.categories,
                                         removable, item_selected, remove_block});
        count_finding(state.report, item.field);
    }
    if (block_has_opaque_metadata) ++state.report.opaque_metadata_block_count;
    if (remove_block) {
        state.removals.push_back({begin, end});
        state.report.preview_bytes -= (end - begin);
        const auto item_categories = block_categories;
        if ((item_categories & ~state.selected_categories) != 0U || state.options.removal.all_supported_metadata) {
            state.report.block_level_removal_may_remove_unselected_metadata = true;
        }
    } else if (state.has_selection) {
        for (const auto& item : findings) {
            if (selected(state, item.categories)) state.all_selected_applied = false;
        }
    }
    if (state.report.findings.size() != original_finding_count && !remove_block) {
        for (std::size_t index = original_finding_count; index < state.report.findings.size(); ++index) {
            const auto& finding = state.report.findings[index];
            if ((finding.possible_category_mask & kSensitive) != 0U) {
                state.report.potentially_sensitive_metadata_remains = true;
            }
            if (finding.field == ImageMetadataField::opaque_metadata &&
                (finding.possible_category_mask & kSensitive) != 0U) {
                state.report.retained_unknown_metadata_may_contain_private_data = true;
            }
        }
    }
    return true;
}

[[nodiscard]] std::uint32_t png_keyword_categories(std::string_view keyword,
                                                   ImageMetadataField& field) noexcept {
    if (ascii_equal_fold(keyword, "gps") || ascii_equal_fold(keyword, "location") ||
        ascii_equal_fold(keyword, "latitude") || ascii_equal_fold(keyword, "longitude") ||
        ascii_equal_fold(keyword, "city") || ascii_equal_fold(keyword, "country") ||
        ascii_equal_fold(keyword, "address")) {
        field = ImageMetadataField::gps_coordinates;
        return kLocation;
    }
    if (ascii_equal_fold(keyword, "software") || ascii_equal_fold(keyword, "creator tool") ||
        ascii_equal_fold(keyword, "processing software") || ascii_equal_fold(keyword, "encoder") ||
        ascii_equal_fold(keyword, "writer")) {
        field = ImageMetadataField::editing_software;
        return kSoftware;
    }
    if (ascii_equal_fold(keyword, "host computer") || ascii_equal_fold(keyword, "device") ||
        ascii_equal_fold(keyword, "camera model") || ascii_equal_fold(keyword, "serial number")) {
        field = ImageMetadataField::device_identifier;
        return kDevice;
    }
    if (ascii_equal_fold(keyword, "creation time") || ascii_equal_fold(keyword, "date created") ||
        ascii_equal_fold(keyword, "timestamp") || ascii_equal_fold(keyword, "datetime") ||
        ascii_equal_fold(keyword, "date")) {
        field = ImageMetadataField::capture_timestamp;
        return kTimestamp;
    }
    if (ascii_equal_fold(keyword, "comment") || ascii_equal_fold(keyword, "description") ||
        ascii_equal_fold(keyword, "title") || ascii_equal_fold(keyword, "author") ||
        ascii_equal_fold(keyword, "copyright") || ascii_equal_fold(keyword, "source") ||
        ascii_equal_fold(keyword, "disclaimer")) {
        field = ImageMetadataField::comments_and_authorship;
        return kComments;
    }
    field = ImageMetadataField::opaque_metadata;
    return kSensitive | kOpaque;
}

[[nodiscard]] bool png_keyword(std::span<const std::byte> input, std::size_t offset, std::size_t length,
                               std::string_view type, std::string_view& keyword,
                               std::size_t& text_offset, bool& compressed,
                               std::stop_token cancellation, bool& was_cancelled) noexcept {
    if (length == 0U) return false;
    std::size_t end = offset;
    while (end < offset + length && byte_at(input, end) != 0U) {
        ++end;
        if ((end - offset) % kCancellationStride == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return false;
        }
    }
    if (end == offset || end >= offset + length || end - offset > 79U) return false;
    keyword = std::string_view(reinterpret_cast<const char*>(input.data() + offset), end - offset);
    auto cursor = end + 1U;
    compressed = false;
    if (type == "tEXt") {
        text_offset = cursor;
        return true;
    }
    if (type == "zTXt") {
        if (cursor + 1U >= offset + length || byte_at(input, cursor) != 0U) return false;
        compressed = true;
        text_offset = cursor + 2U;
        return true;
    }
    if (type != "iTXt" || cursor + 2U > offset + length) return false;
    const auto compression_flag = byte_at(input, cursor);
    const auto compression_method = byte_at(input, cursor + 1U);
    if (compression_flag > 1U || compression_method != 0U) return false;
    compressed = compression_flag == 1U;
    cursor += 2U;
    for (unsigned int field = 0U; field < 2U; ++field) {
        while (cursor < offset + length && byte_at(input, cursor) != 0U) {
            ++cursor;
            if ((cursor - offset) % kCancellationStride == 0U && cancellation.stop_requested()) {
                was_cancelled = true;
                return false;
            }
        }
        if (cursor >= offset + length) return false;
        ++cursor;
    }
    text_offset = cursor;
    return true;
}

enum class XmpInflateResult { complete, malformed, over_limit, cancelled };

[[nodiscard]] XmpInflateResult inflate_xmp_text(std::span<const std::byte> compressed,
                                                std::stop_token cancellation,
                                                SensitiveString& output) {
    if (compressed.empty()) return XmpInflateResult::malformed;
    if (compressed.size() > kMaximumXmpPacketBytes) return XmpInflateResult::over_limit;
    output.value.reserve(kMaximumXmpPacketBytes);
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) return XmpInflateResult::malformed;
    struct Inflater final {
        z_stream& stream;
        ~Inflater() { inflateEnd(&stream); }
    } inflater{stream};

    stream.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(compressed.data()));
    stream.avail_in = static_cast<uInt>(compressed.size());
    std::array<char, 16U << 10U> buffer{};
    while (true) {
        if (cancellation.stop_requested()) return XmpInflateResult::cancelled;
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        const auto result = inflate(&stream, Z_NO_FLUSH);
        const auto produced = buffer.size() - static_cast<std::size_t>(stream.avail_out);
        if (produced > kMaximumXmpPacketBytes - output.value.size()) return XmpInflateResult::over_limit;
        output.value.append(buffer.data(), produced);
        if (result == Z_STREAM_END) {
            return stream.avail_in == 0U && stream.total_in == compressed.size()
                       ? XmpInflateResult::complete
                       : XmpInflateResult::malformed;
        }
        if (result != Z_OK || (produced == 0U && stream.avail_in == 0U)) {
            return XmpInflateResult::malformed;
        }
    }
}

[[nodiscard]] std::uint32_t png_crc(std::span<const std::byte> input, std::size_t offset,
                                    std::size_t count, std::stop_token cancellation,
                                    bool& was_cancelled) noexcept {
    std::uint32_t crc = 0xFFFF'FFFFU;
    for (std::size_t index = 0U; index < count; ++index) {
        if (index != 0U && index % kCancellationStride == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return 0U;
        }
        crc ^= byte_at(input, offset + index);
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    }
    return crc ^ 0xFFFF'FFFFU;
}

[[nodiscard]] bool valid_png_time(const PngModificationTime& time) noexcept {
    if (time.year == 0U || time.month == 0U || time.month > 12U || time.hour > 23U ||
        time.minute > 59U || time.second > 60U) return false;
    constexpr std::array<std::uint8_t, 12U> days{31U, 28U, 31U, 30U, 31U, 30U,
                                                31U, 31U, 30U, 31U, 30U, 31U};
    auto maximum_day = days[time.month - 1U];
    if (time.month == 2U && (time.year % 400U == 0U ||
                             (time.year % 4U == 0U && time.year % 100U != 0U))) ++maximum_day;
    return time.day >= 1U && time.day <= maximum_day;
}

[[nodiscard]] bool is_png_known_preserved(std::string_view type) noexcept {
    return type == "PLTE" || type == "bKGD" || type == "hIST" || type == "tRNS" ||
           type == "acTL" || type == "fcTL" || type == "fdAT";
}

[[nodiscard]] bool is_png_display_metadata(std::string_view type) noexcept {
    return type == "pHYs" || type == "gAMA" || type == "cHRM" || type == "sRGB" ||
           type == "sBIT" || type == "sPLT" || type == "cICP" || type == "mDCv" ||
           type == "cLLi" || type == "oFFs" || type == "sCAL" || type == "pCAL";
}

[[nodiscard]] bool parse_png(AuditState& state) {
    constexpr std::array<std::uint8_t, 8U> signature{0x89U, 0x50U, 0x4EU, 0x47U,
                                                     0x0DU, 0x0AU, 0x1AU, 0x0AU};
    if (state.input.size() < signature.size()) return false;
    for (std::size_t index = 0U; index < signature.size(); ++index) {
        if (byte_at(state.input, index) != signature[index]) return false;
    }
    std::size_t offset = 8U;
    std::size_t chunk_count{};
    bool saw_header{};
    bool saw_image_data{};
    bool image_data_ended{};
    bool saw_end{};
    while (offset < state.input.size()) {
        if (state.cancellation.stop_requested()) return false;
        if (++chunk_count > kMaximumPngChunks || !range_fits(state.input.size(), offset, 12U)) return false;
        const auto data_length = static_cast<std::size_t>(read_u32_be(state.input, offset));
        if (data_length > state.input.size() - offset - 12U) return false;
        const auto type_offset = offset + 4U;
        const std::string_view type(reinterpret_cast<const char*>(state.input.data() + type_offset), 4U);
        for (const char value : type) {
            if (!((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z'))) return false;
        }
        if (type[2] >= 'a' && type[2] <= 'z') return false;
        const auto data_offset = offset + 8U;
        const auto crc_offset = data_offset + data_length;
        const auto end = crc_offset + 4U;
        bool crc_cancelled{};
        const auto computed_crc = png_crc(state.input, type_offset, 4U + data_length,
                                          state.cancellation, crc_cancelled);
        if (crc_cancelled) return false;
        if (computed_crc != read_u32_be(state.input, crc_offset)) return false;
        if (chunk_count == 1U && type != "IHDR") return false;
        if (type == "IHDR") {
            if (saw_header || chunk_count != 1U || data_length != 13U ||
                read_u32_be(state.input, data_offset) == 0U || read_u32_be(state.input, data_offset + 4U) == 0U) {
                return false;
            }
            saw_header = true;
        } else if (type == "IDAT") {
            if (!saw_header || image_data_ended) return false;
            saw_image_data = true;
        } else if (saw_image_data && type != "IEND") {
            image_data_ended = true;
        }

        if (type == "IEND") {
            if (data_length != 0U || !saw_header || !saw_image_data || end != state.input.size()) return false;
            saw_end = true;
        } else if (type == "eXIf") {
            std::vector<FindingDraft> findings;
            if (!parse_tiff_metadata(state, data_offset, data_length, findings)) return false;
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
        } else if (type == "tIME") {
            if (data_length != 7U) return false;
            const PngModificationTime current{read_u16_be(state.input, data_offset),
                                               byte_at(state.input, data_offset + 2U),
                                               byte_at(state.input, data_offset + 3U),
                                               byte_at(state.input, data_offset + 4U),
                                               byte_at(state.input, data_offset + 5U),
                                               byte_at(state.input, data_offset + 6U)};
            if (!valid_png_time(current)) return false;
            std::vector<FindingDraft> findings{{ImageMetadataField::png_modification_time,
                                                 "PNG modification time", offset, end - offset, kTimestamp}};
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
            if (!state.options.removal.timestamps && !state.options.removal.all_supported_metadata &&
                state.options.correct_png_modification_time) {
                if (!valid_png_time(state.options.png_modification_time)) return false;
                state.png_time_patches.push_back({offset, data_offset, crc_offset,
                                                  state.options.png_modification_time});
                state.report.correction_applied = true;
            }
        } else if (type == "tEXt" || type == "zTXt" || type == "iTXt") {
            std::string_view keyword;
            std::size_t text_offset{};
            bool compressed{};
            bool keyword_cancelled{};
            if (!png_keyword(state.input, data_offset, data_length, type, keyword, text_offset, compressed,
                             state.cancellation, keyword_cancelled)) {
                if (keyword_cancelled) return false;
                return false;
            }
            ImageMetadataField field{};
            const auto categories = png_keyword_categories(keyword, field);
            std::vector<FindingDraft> findings;
            const auto source = field == ImageMetadataField::opaque_metadata ? "PNG unclassified text metadata"
                                                                             : "PNG text metadata";
            if (!append_draft(findings, field, source, data_offset, data_length, categories)) return false;
            const bool is_xmp = ascii_equal_fold(keyword, "XML:com.adobe.xmp") && type == "iTXt";
            const auto text_end = end - 4U;
            if (is_xmp && !compressed) {
                const auto xmp = std::string_view(reinterpret_cast<const char*>(state.input.data() + text_offset),
                                                  text_end - text_offset);
                if (!scan_xmp(state, xmp, text_offset, findings)) return false;
            } else if (is_xmp && compressed) {
                const auto compressed_text = state.input.subspan(text_offset, text_end - text_offset);
                SensitiveString decoded;
                const auto inflate_result = inflate_xmp_text(compressed_text, state.cancellation, decoded);
                if (inflate_result == XmpInflateResult::cancelled) return false;
                if (inflate_result == XmpInflateResult::malformed) return false;
                if (inflate_result == XmpInflateResult::over_limit) {
                    if (!mark_xmp_uninspected(state, findings, text_offset, compressed_text.size(),
                                              "Compressed PNG XMP exceeds the 1 MiB bounded inspection limit.")) return false;
                } else {
                    const XmpSourceRange compressed_source{0U, decoded.value.size(), text_offset,
                                                           compressed_text.size(), true};
                    if (!scan_xmp(state, decoded.value, text_offset, findings, nullptr,
                                  std::span<const XmpSourceRange>(&compressed_source, 1U))) return false;
                }
            } else if (compressed) {
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "Compressed PNG zTXt and iTXt text is classified by keyword but not decompressed or inspected.");
            }
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
        } else if (type == "iCCP" || is_png_display_metadata(type)) {
            std::vector<FindingDraft> findings{{ImageMetadataField::opaque_metadata,
                                                 type == "iCCP" ? "PNG embedded color profile"
                                                                 : "PNG color or resolution metadata",
                                                 offset, end - offset, kOpaque}};
            if (!add_metadata_block(state, offset, end, std::move(findings), true, kOpaque)) return false;
        } else if (type == "IHDR" || type == "IDAT" || is_png_known_preserved(type)) {
            // Coding, palette, transparency, and animation data are preserved as image content.
        } else if ((static_cast<unsigned char>(type[0]) & 0x20U) != 0U) {
            std::vector<FindingDraft> findings{{ImageMetadataField::opaque_metadata,
                                                 "Unknown PNG ancillary metadata", offset, end - offset,
                                                 kSensitive | kOpaque}};
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "Unknown PNG ancillary chunks are retained unless a matching privacy selection removes them.");
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
        } else if (type != "IEND") {
            std::vector<FindingDraft> findings{{ImageMetadataField::opaque_metadata,
                                                 "Unclassified PNG critical chunk", offset, end - offset,
                                                 kSensitive | kOpaque}};
            state.report.metadata_scan_complete = false;
            if (!add_metadata_block(state, offset, end, std::move(findings), false)) return false;
        }
        offset = end;
        if (saw_end) break;
    }
    return saw_header && saw_image_data && saw_end && offset == state.input.size();
}

[[nodiscard]] bool scan_xmp(AuditState& state, std::string_view xml, std::size_t absolute_offset,
                            std::vector<FindingDraft>& findings,
                            std::vector<std::string>* extended_xmp_references,
                            std::span<const XmpSourceRange> source_ranges);

[[nodiscard]] bool parse_iptc_iim(AuditState& state, std::span<const std::byte> input,
                                  std::size_t begin, std::size_t end,
                                  std::vector<FindingDraft>& findings);

[[nodiscard]] std::optional<std::size_t> tiff_type_size(std::uint16_t type) noexcept {
    constexpr std::array<std::uint8_t, 14U> sizes{0U, 1U, 1U, 2U, 4U, 8U, 1U,
                                                  1U, 2U, 4U, 8U, 4U, 8U, 4U};
    if (type == 0U || type >= sizes.size()) return std::nullopt;
    return sizes[type];
}

[[nodiscard]] bool add_tiff_tag_finding(TiffContext& context, ImageMetadataField field,
                                        std::string_view source, std::size_t value_offset,
                                        std::size_t value_count, std::uint32_t categories,
                                        std::size_t entry_index = std::numeric_limits<std::size_t>::max()) {
    const auto absolute = context.base + value_offset;
    if (context.standalone && entry_index < context.entry_edits.size()) {
        auto& entry = context.entry_edits[entry_index];
        entry.metadata = true;
        entry.categories |= categories;
    }
    if (!append_draft(context.findings, field, source, absolute, value_count, categories)) return false;
    if (context.standalone && entry_index < context.entry_edits.size()) {
        context.findings.back().tiff_entry_index = entry_index;
    }
    return true;
}

[[nodiscard]] bool tiff_tag_scalar(const TiffContext& context, std::size_t entry_offset,
                                   std::uint16_t type, std::uint32_t count,
                                   std::uint32_t& value) noexcept {
    if (count != 1U || (type != 4U && type != 13U)) return false;
    value = read_u32(context.state.input, entry_offset + 8U, context.little_endian);
    return true;
}

[[nodiscard]] bool tiff_tag_is_image_structure(std::uint16_t tag) noexcept {
    switch (tag) {
    case 0x00FEU: // NewSubfileType
    case 0x00FFU: // SubfileType
    case 0x0100U: // ImageWidth
    case 0x0101U: // ImageLength
    case 0x0102U: // BitsPerSample
    case 0x0103U: // Compression
    case 0x0106U: // PhotometricInterpretation
    case 0x010AU: // FillOrder
    case 0x0111U: // StripOffsets
    case 0x0115U: // SamplesPerPixel
    case 0x0116U: // RowsPerStrip
    case 0x0117U: // StripByteCounts
    case 0x0118U: // MinSampleValue
    case 0x0119U: // MaxSampleValue
    case 0x011CU: // PlanarConfiguration
    case 0x012DU: // TransferFunction
    case 0x013EU: // WhitePoint
    case 0x013FU: // PrimaryChromaticities
    case 0x0140U: // ColorMap
    case 0x0141U: // HalftoneHints
    case 0x0142U: // TileWidth
    case 0x0143U: // TileLength
    case 0x0144U: // TileOffsets
    case 0x0145U: // TileByteCounts
    case 0x0146U: // BadFaxLines
    case 0x0147U: // CleanFaxData
    case 0x0148U: // ConsecutiveBadFaxLines
    case 0x0152U: // ExtraSamples
    case 0x0153U: // SampleFormat
    case 0x0156U: // TransferRange
    case 0x0200U: // JPEGProc
    case 0x0201U: // JPEGInterchangeFormat
    case 0x0202U: // JPEGInterchangeFormatLength
    case 0x0203U: // JPEGRestartInterval
    case 0x0205U: // JPEGLosslessPredictors
    case 0x0206U: // JPEGPointTransforms
    case 0x0207U: // JPEGQTables
    case 0x0208U: // JPEGDCTables
    case 0x0209U: // JPEGACTables
    case 0x0211U: // YCbCrCoefficients
    case 0x0212U: // YCbCrSubSampling
    case 0x0213U: // YCbCrPositioning
    case 0x0214U: // ReferenceBlackWhite
    case 0x828DU: // CFARepeatPatternDim
    case 0x828EU: // CFAPattern
    case 0x828FU: // BatteryLevel
    case 0x8769U: // EXIF IFD pointer
    case 0x8825U: // GPS IFD pointer
    case 0xA005U: // Interoperability IFD pointer
    case 0x014AU: // SubIFD pointers
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool parse_tiff_metadata(AuditState& state, std::size_t base, std::size_t length,
                                        std::vector<FindingDraft>& findings) {
    if (length < 8U || !range_fits(state.input.size(), base, length)) return false;
    const auto order_a = byte_at(state.input, base);
    const auto order_b = byte_at(state.input, base + 1U);
    if (!((order_a == 'I' && order_b == 'I') || (order_a == 'M' && order_b == 'M'))) return false;
    const bool little = order_a == 'I';
    if (read_u16(state.input, base + 2U, little) != 42U) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "BigTIFF and non-classic TIFF EXIF structures are reported as opaque metadata.");
        return append_draft(findings, ImageMetadataField::opaque_metadata, "Unsupported EXIF structure",
                            base, length, kSensitive | kOpaque);
    }
    const auto first_ifd = read_u32(state.input, base + 4U, little);
    if (first_ifd < 8U || first_ifd > length - 2U) return false;
    TiffContext context{state, base, length, little, findings,
                       {{first_ifd, TiffDirectoryKind::primary}}, {}, 0U, false, false, false};
    context.standalone = state.standalone_tiff;
    while (!context.queued_directories.empty()) {
        if (state.cancellation.stop_requested()) return false;
        const auto directory = context.queued_directories.back();
        context.queued_directories.pop_back();
        const auto already_visited = std::find_if(context.visited_directories.begin(), context.visited_directories.end(),
                                                  [&directory](const TiffDirectory& visited) {
                                                      return visited.offset == directory.offset;
                                                  });
        if (already_visited != context.visited_directories.end()) {
            if (already_visited->kind != directory.kind) {
                context.has_unknown_tags = true;
                context.has_conflicting_roles = true;
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "An EXIF directory is referenced with conflicting roles and is treated conservatively.");
            }
            continue;
        }
        if (context.visited_directories.size() >= kMaximumTiffDirectories) return false;
        context.visited_directories.push_back(directory);
        if (directory.kind == TiffDirectoryKind::thumbnail && !context.standalone) context.has_thumbnail = true;
        const auto directory_offset = directory.offset;
        if (directory_offset > length - 2U) return false;
        const auto absolute = base + directory_offset;
        const auto entry_count = static_cast<std::size_t>(read_u16(state.input, absolute, little));
        if (entry_count > kMaximumTiffEntries - context.entries_seen) return false;
        context.entries_seen += entry_count;
        if (entry_count > (length - directory_offset - 2U) / 12U) return false;
        const auto entries_offset = absolute + 2U;
        std::vector<std::size_t> directory_entry_indices;
        directory_entry_indices.reserve(entry_count);
        std::uint32_t thumbnail_data_offset{};
        std::uint32_t thumbnail_data_length{};
        bool saw_thumbnail_offset{};
        bool saw_thumbnail_length{};
        bool saw_thumbnail_strips{};
        for (std::size_t index = 0U; index < entry_count; ++index) {
            if ((index % 256U) == 0U && state.cancellation.stop_requested()) return false;
            const auto entry_offset = entries_offset + index * 12U;
            const auto tag = read_u16(state.input, entry_offset, little);
            const auto type = read_u16(state.input, entry_offset + 2U, little);
            const auto count = read_u32(state.input, entry_offset + 4U, little);
            if (count == 0U) return false;
            const auto size = tiff_type_size(type);
            if (!size.has_value()) return false;
            const auto value_bytes64 = static_cast<std::uint64_t>(*size) * count;
            if (value_bytes64 > length) return false;
            const auto value_bytes = static_cast<std::size_t>(value_bytes64);
            std::size_t value_offset = entry_offset + 8U - base;
            if (value_bytes > 4U) {
                const auto relative_offset = static_cast<std::size_t>(read_u32(state.input, entry_offset + 8U, little));
                if (!range_fits(length, relative_offset, value_bytes)) return false;
                value_offset = relative_offset;
            }
            std::size_t edit_index = std::numeric_limits<std::size_t>::max();
            if (context.standalone) {
                edit_index = context.entry_edits.size();
                context.entry_edits.push_back({entry_offset, base + value_offset, value_bytes,
                                               tag, type, count, 0U, false, false, false});
                directory_entry_indices.push_back(edit_index);
            }
            if (tag == 0x014AU) {
                if (type != 4U) return false;
                if (count == 1U) {
                    std::uint32_t sub_ifd{};
                    if (!tiff_tag_scalar(context, entry_offset, type, count, sub_ifd)) return false;
                    if (sub_ifd != 0U) {
                        if (context.queued_directories.size() + context.visited_directories.size() >= kMaximumTiffDirectories) return false;
                        context.queued_directories.push_back({sub_ifd, TiffDirectoryKind::sub_ifd});
                    }
                } else {
                    const auto array_offset = static_cast<std::size_t>(read_u32(state.input, entry_offset + 8U, little));
                    const auto pointer_count = std::min<std::uint32_t>(count, 16U);
                    for (std::uint32_t pointer_index = 0U; pointer_index < pointer_count; ++pointer_index) {
                        const auto element_offset = static_cast<std::uint64_t>(array_offset) +
                                                    static_cast<std::uint64_t>(pointer_index) * 4U;
                        if (element_offset > length || 4U > length - static_cast<std::size_t>(element_offset)) return false;
                        const auto sub_ifd = read_u32(state.input, base + static_cast<std::size_t>(element_offset), little);
                        if (sub_ifd != 0U) {
                            if (context.queued_directories.size() + context.visited_directories.size() >= kMaximumTiffDirectories) return false;
                            context.queued_directories.push_back({sub_ifd, TiffDirectoryKind::sub_ifd});
                        }
                    }
                    if (count > pointer_count) {
                        context.has_unknown_tags = true;
                        state.report.metadata_scan_complete = false;
                        add_limitation(state.report, "Only the first sixteen EXIF SubIFD pointers are followed.");
                        if (context.standalone) return false;
                    }
                }
            } else if (tag == 0x8769U || tag == 0x8825U || tag == 0xA005U) {
                std::uint32_t pointer{};
                if (!tiff_tag_scalar(context, entry_offset, type, count, pointer)) return false;
                if (pointer != 0U) {
                    const auto kind = tag == 0x8769U ? TiffDirectoryKind::exif
                                    : tag == 0x8825U ? TiffDirectoryKind::gps
                                                     : TiffDirectoryKind::interoperability;
                    if (context.queued_directories.size() + context.visited_directories.size() >= kMaximumTiffDirectories) return false;
                    context.queued_directories.push_back({pointer, kind});
                }
            }
            if (directory.kind == TiffDirectoryKind::gps) {
                if (tag > 0x001FU) {
                    context.has_unknown_tags = true;
                    if (context.standalone &&
                        !add_tiff_tag_finding(context, ImageMetadataField::opaque_metadata,
                                              "Unclassified TIFF GPS metadata", value_offset, value_bytes,
                                              kSensitive | kOpaque, edit_index)) return false;
                    continue;
                }
                ImageMetadataField field = ImageMetadataField::gps_coordinates;
                std::uint32_t category = kLocation;
                if (tag == 0x0007U || tag == 0x001DU) {
                    field = ImageMetadataField::capture_timestamp;
                    category |= kTimestamp;
                }
                const auto label = (tag == 0x0002U || tag == 0x0004U || tag == 0x0013U || tag == 0x0015U)
                                       ? "EXIF GPS coordinates"
                                       : "EXIF GPS location metadata";
                if (!add_tiff_tag_finding(context, field, label, value_offset, value_bytes, category,
                                          edit_index)) return false;
                continue;
            }
            if (tag == 0x927CU) {
                context.has_maker_note = true;
                context.has_unknown_tags = true;
                if (!add_tiff_tag_finding(context, ImageMetadataField::opaque_metadata,
                                          "Undecoded EXIF MakerNote", value_offset, value_bytes,
                                          kSensitive | kOpaque, edit_index)) return false;
            } else if (tag == 0x010FU || tag == 0x0110U || tag == 0x013CU) {
                if (!add_tiff_tag_finding(context, ImageMetadataField::device_identifier,
                                          "EXIF camera or host identifier", value_offset, value_bytes,
                                          kDevice, edit_index)) return false;
            } else if (tag == 0xA431U || tag == 0xA435U) {
                if (!add_tiff_tag_finding(context, ImageMetadataField::camera_serial_number,
                                          "EXIF camera or lens serial number", value_offset, value_bytes,
                                          kDevice, edit_index)) return false;
            } else if (tag == 0xA420U) {
                if (!add_tiff_tag_finding(context, ImageMetadataField::device_identifier,
                                          "EXIF image unique identifier", value_offset, value_bytes,
                                          kDevice, edit_index)) return false;
            } else if (tag == 0x0132U || tag == 0x9003U || tag == 0x9004U ||
                       tag == 0x9010U || tag == 0x9011U || tag == 0x9290U ||
                       tag == 0x9291U || tag == 0x9292U) {
                const auto field = (tag == 0x0132U) ? ImageMetadataField::modification_timestamp
                                                   : ImageMetadataField::capture_timestamp;
                if (!add_tiff_tag_finding(context, field, "EXIF original or modification timestamp",
                                          value_offset, value_bytes, kTimestamp, edit_index)) return false;
            } else if (tag == 0x0131U || tag == 0xC4A5U) {
                if (!add_tiff_tag_finding(context, ImageMetadataField::editing_software,
                                          "EXIF editing software", value_offset, value_bytes,
                                          kSoftware, edit_index)) return false;
            } else if (tag == 0x010EU || tag == 0x013BU || tag == 0x8298U ||
                       tag == 0x9286U || (tag >= 0x9C9BU && tag <= 0x9C9FU) || tag == 0xA430U) {
                if (!add_tiff_tag_finding(context, ImageMetadataField::comments_and_authorship,
                                          "EXIF comment or authorship field", value_offset, value_bytes,
                                          kComments | (tag == 0xA430U ? kDevice : 0U), edit_index)) return false;
            } else if (context.standalone && tag == 0x83BBU) {
                if (type != 1U && type != 7U) {
                    context.has_unknown_tags = true;
                    if (!add_tiff_tag_finding(context, ImageMetadataField::opaque_metadata,
                                              "Unclassified TIFF IPTC metadata", value_offset, value_bytes,
                                              kSensitive | kOpaque, edit_index)) return false;
                } else {
                    const auto finding_start = findings.size();
                    const auto absolute_value = base + value_offset;
                    if (!parse_iptc_iim(state, state.input, absolute_value,
                                        absolute_value + value_bytes, findings)) return false;
                    for (std::size_t finding_index = finding_start; finding_index < findings.size(); ++finding_index) {
                        findings[finding_index].tiff_entry_index = edit_index;
                        context.entry_edits[edit_index].metadata = true;
                        context.entry_edits[edit_index].categories |= findings[finding_index].categories;
                    }
                }
            } else if (context.standalone && tag == 0x02BCU) {
                if ((type != 1U && type != 7U) || value_bytes > kMaximumXmpPacketBytes) {
                    context.has_unknown_tags = true;
                    state.report.metadata_scan_complete = false;
                    add_limitation(state.report, "Oversized or non-byte TIFF XMP packets remain opaque metadata.");
                    if (!add_tiff_tag_finding(context, ImageMetadataField::opaque_metadata,
                                              "Uninspected TIFF XMP metadata", value_offset, value_bytes,
                                              kSensitive | kOpaque, edit_index)) return false;
                } else {
                    const auto finding_start = findings.size();
                    const auto absolute_value = base + value_offset;
                    const auto xml = std::string_view(
                        reinterpret_cast<const char*>(state.input.data() + absolute_value), value_bytes);
                    if (!scan_xmp(state, xml, absolute_value, findings, nullptr,
                                  std::span<const XmpSourceRange>{})) return false;
                    for (std::size_t finding_index = finding_start; finding_index < findings.size(); ++finding_index) {
                        findings[finding_index].tiff_entry_index = edit_index;
                        context.entry_edits[edit_index].metadata = true;
                        context.entry_edits[edit_index].categories |= findings[finding_index].categories;
                    }
                }
            } else if ((tag == 0x0201U || tag == 0x0202U || tag == 0x0111U || tag == 0x0117U) &&
                       directory.kind == TiffDirectoryKind::thumbnail) {
                if (tag == 0x0201U) {
                    context.has_thumbnail = true;
                    if (!tiff_tag_scalar(context, entry_offset, type, count, thumbnail_data_offset)) return false;
                    saw_thumbnail_offset = true;
                } else if (tag == 0x0202U) {
                    context.has_thumbnail = true;
                    if (!tiff_tag_scalar(context, entry_offset, type, count, thumbnail_data_length)) return false;
                    saw_thumbnail_length = true;
                } else {
                    saw_thumbnail_strips = true;
                }
            } else if (tag == 0x0201U || tag == 0x0202U || tag == 0x0111U || tag == 0x0117U) {
                // Main-image strip/tile offsets are pixel storage, not embedded thumbnails.
            } else if (tag != 0x8769U && tag != 0x8825U && tag != 0xA005U && tag != 0x014AU) {
                if (!tiff_tag_is_image_structure(tag)) {
                    context.has_unknown_tags = true;
                    if (context.standalone &&
                        !add_tiff_tag_finding(context, ImageMetadataField::opaque_metadata,
                                              "Unclassified TIFF metadata tag", value_offset, value_bytes,
                                              kSensitive | kOpaque, edit_index)) return false;
                }
            }
        }
        if (directory.kind == TiffDirectoryKind::thumbnail && (saw_thumbnail_offset || saw_thumbnail_length)) {
            if (!saw_thumbnail_offset || !saw_thumbnail_length || thumbnail_data_length == 0U ||
                !range_fits(length, thumbnail_data_offset, thumbnail_data_length)) return false;
        }
        if (directory.kind == TiffDirectoryKind::thumbnail && saw_thumbnail_strips) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, context.standalone
                                           ? "Strip-based TIFF thumbnail pixel offsets are not decoded or safely removed."
                                           : "Strip-based EXIF thumbnail pixel offsets are not decoded or verified.");
        }
        const auto next_offset_at = entries_offset + entry_count * 12U;
        if (!range_fits(length, next_offset_at - base, 4U)) return false;
        const auto next_ifd = read_u32(state.input, next_offset_at, little);
        if (context.standalone) {
            bool is_thumbnail_directory = directory.kind == TiffDirectoryKind::thumbnail;
            if (is_thumbnail_directory && !saw_thumbnail_offset && !saw_thumbnail_length) {
                is_thumbnail_directory = false;
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "TIFF IFD chains without JPEG thumbnail offsets are preserved because page and thumbnail roles are ambiguous.");
            }
            context.directory_edits.push_back({absolute, 2U + entry_count * 12U + 4U,
                                               std::move(directory_entry_indices), next_ifd, next_ifd,
                                               is_thumbnail_directory});
        }
        if (next_ifd != 0U) {
            const auto next_kind = directory.kind == TiffDirectoryKind::primary
                                       ? TiffDirectoryKind::thumbnail
                                       : TiffDirectoryKind::sub_ifd;
            if (directory.kind != TiffDirectoryKind::primary) context.has_unknown_tags = true;
            if (context.queued_directories.size() + context.visited_directories.size() >= kMaximumTiffDirectories) return false;
            context.queued_directories.push_back({next_ifd, next_kind});
        }
    }
    if (context.has_thumbnail) {
        if (!append_draft(findings, ImageMetadataField::embedded_thumbnail,
                          context.standalone ? "TIFF embedded thumbnail directory"
                                             : "EXIF embedded thumbnail directory",
                          base, length, context.standalone ? kOpaque : (kSensitive | kOpaque))) return false;
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "Embedded thumbnail pixels and their nested metadata are not separately decoded.");
    }
    if (context.has_maker_note) {
        state.report.exif_maker_notes_decoded = false;
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "EXIF MakerNote payloads are detected but not decoded.");
    }
    if (context.has_unknown_tags) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, context.standalone
                                       ? "Unrecognized TIFF tags remain opaque; selected removals preserve unclassified image structure conservatively."
                                       : "Unrecognized EXIF tags are retained only inside their original metadata block and are not interpreted.");
    }
    if (context.has_unknown_tags && !context.standalone) {
        if (!append_draft(findings, ImageMetadataField::opaque_metadata,
                          "Unclassified EXIF fields", base, length, kSensitive | kOpaque)) return false;
    }
    if (context.standalone) {
        if (context.has_conflicting_roles) return false;
        state.tiff_entries = std::move(context.entry_edits);
        state.tiff_directories = std::move(context.directory_edits);
    }
    return true;
}

[[nodiscard]] bool read_tiff_unsigned_values(std::span<const std::byte> input,
                                             const TiffEntryEdit& entry, bool little,
                                             std::vector<std::uint32_t>& values) {
    if (entry.count > kMaximumTiffEntries || (entry.type != 3U && entry.type != 4U && entry.type != 13U)) {
        return false;
    }
    const auto width = entry.type == 3U ? 2U : 4U;
    const auto byte_count = static_cast<std::size_t>(entry.count) * width;
    if (byte_count != entry.value_bytes || !range_fits(input.size(), entry.value_offset, byte_count)) return false;
    values.clear();
    values.reserve(entry.count);
    for (std::size_t index = 0U; index < entry.count; ++index) {
        const auto offset = entry.value_offset + index * width;
        values.push_back(width == 2U ? read_u16(input, offset, little) : read_u32(input, offset, little));
    }
    return true;
}

[[nodiscard]] bool ranges_overlap(const RemovalSpan& left, const RemovalSpan& right) noexcept {
    return left.begin < right.end && right.begin < left.end;
}

[[nodiscard]] bool prepare_standalone_tiff_edits(AuditState& state,
                                                  std::vector<FindingDraft>& findings) {
    const bool little = byte_at(state.input, 0U) == 'I';
    std::vector<RemovalSpan> protected_ranges{{0U, 8U}};
    std::vector<RemovalSpan> primary_pixels;
    std::vector<RemovalSpan> thumbnail_pixels;
    for (const auto& directory : state.tiff_directories) {
        if (!range_fits(state.input.size(), directory.offset, directory.original_size)) return false;
        protected_ranges.push_back({directory.offset, directory.offset + directory.original_size});
        const auto find_tag = [&state, &directory](std::uint16_t tag) -> const TiffEntryEdit* {
            const auto found = std::find_if(directory.entry_indices.begin(), directory.entry_indices.end(),
                                            [&state, tag](std::size_t index) {
                                                return index < state.tiff_entries.size() &&
                                                       state.tiff_entries[index].tag == tag;
                                            });
            return found == directory.entry_indices.end() ? nullptr : &state.tiff_entries[*found];
        };
        constexpr std::array<std::pair<std::uint16_t, std::uint16_t>, 3U> pixel_pairs{{
            {0x0111U, 0x0117U}, {0x0144U, 0x0145U}, {0x0201U, 0x0202U}}};
        for (const auto& [offset_tag, length_tag] : pixel_pairs) {
            const auto* offsets_entry = find_tag(offset_tag);
            const auto* lengths_entry = find_tag(length_tag);
            if (offsets_entry == nullptr && lengths_entry == nullptr) continue;
            if (offsets_entry == nullptr || lengths_entry == nullptr ||
                offsets_entry->count != lengths_entry->count) return false;
            std::vector<std::uint32_t> offsets;
            std::vector<std::uint32_t> lengths;
            if (!read_tiff_unsigned_values(state.input, *offsets_entry, little, offsets) ||
                !read_tiff_unsigned_values(state.input, *lengths_entry, little, lengths)) return false;
            auto& ranges = directory.thumbnail ? thumbnail_pixels : primary_pixels;
            for (std::size_t index = 0U; index < offsets.size(); ++index) {
                if (lengths[index] == 0U ||
                    !range_fits(state.input.size(), static_cast<std::size_t>(offsets[index]),
                                static_cast<std::size_t>(lengths[index]))) return false;
                ranges.push_back({offsets[index], static_cast<std::size_t>(offsets[index]) + lengths[index]});
            }
        }
    }
    for (std::size_t left = 0U; left < state.tiff_directories.size(); ++left) {
        const RemovalSpan left_ifd{state.tiff_directories[left].offset,
                                   state.tiff_directories[left].offset + state.tiff_directories[left].original_size};
        for (std::size_t right = left + 1U; right < state.tiff_directories.size(); ++right) {
            const RemovalSpan right_ifd{state.tiff_directories[right].offset,
                                        state.tiff_directories[right].offset + state.tiff_directories[right].original_size};
            if (ranges_overlap(left_ifd, right_ifd)) return false;
        }
        const auto overlaps_range = [&left_ifd](const RemovalSpan& range) {
            return ranges_overlap(left_ifd, range);
        };
        if (std::any_of(primary_pixels.begin(), primary_pixels.end(), overlaps_range) ||
            std::any_of(thumbnail_pixels.begin(), thumbnail_pixels.end(), overlaps_range)) return false;
    }
    for (const auto& entry : state.tiff_entries) {
        if (entry.value_bytes <= 4U) continue;
        const RemovalSpan value_range{entry.value_offset, entry.value_offset + entry.value_bytes};
        if (std::any_of(state.tiff_directories.begin(), state.tiff_directories.end(),
                        [&value_range](const TiffDirectoryEdit& directory) {
                            return ranges_overlap(value_range,
                                                  {directory.offset, directory.offset + directory.original_size});
                        })) return false;
    }
    protected_ranges.insert(protected_ranges.end(), primary_pixels.begin(), primary_pixels.end());
    std::vector<bool> remove_entry(state.tiff_entries.size(), false);
    for (std::size_t index = 0U; index < state.tiff_entries.size(); ++index) {
        const auto& entry = state.tiff_entries[index];
        remove_entry[index] = entry.metadata && selected(state, entry.categories);
        if (!remove_entry[index] && entry.value_bytes > 4U) {
            if (!range_fits(state.input.size(), entry.value_offset, entry.value_bytes)) return false;
            protected_ranges.push_back({entry.value_offset, entry.value_offset + entry.value_bytes});
        }
    }
    for (std::size_t index = 0U; index < state.tiff_entries.size(); ++index) {
        const auto& entry = state.tiff_entries[index];
        if (!remove_entry[index]) continue;
        if (entry.value_bytes > 4U) {
            const RemovalSpan data_range{entry.value_offset, entry.value_offset + entry.value_bytes};
            const bool conflicts = std::any_of(protected_ranges.begin(), protected_ranges.end(),
                                               [&data_range](const RemovalSpan& protected_range) {
                                                   return ranges_overlap(data_range, protected_range);
                                               });
            if (conflicts) {
                remove_entry[index] = false;
                state.all_selected_applied = false;
                add_limitation(state.report, "A selected TIFF value shares bytes with retained image or directory data and was preserved.");
            } else {
                state.tiff_zero_ranges.push_back(data_range);
            }
        }
        state.tiff_entries[index].selected = true;
        state.tiff_entries[index].removed = remove_entry[index];
    }
    const bool thumbnail_payload_safe = std::none_of(thumbnail_pixels.begin(), thumbnail_pixels.end(),
        [&primary_pixels](const RemovalSpan& thumbnail_range) {
            return std::any_of(primary_pixels.begin(), primary_pixels.end(),
                               [&thumbnail_range](const RemovalSpan& primary_range) {
                                   return ranges_overlap(thumbnail_range, primary_range);
                               });
        });
    for (auto& directory : state.tiff_directories) {
        if (directory.thumbnail && state.options.removal.all_supported_metadata) {
            if (!thumbnail_payload_safe) {
                state.all_selected_applied = false;
                add_limitation(state.report, "An embedded thumbnail shares bytes with primary image pixels and was preserved.");
                continue;
            }
            directory.next_ifd = 0U;
            state.tiff_zero_ranges.push_back({directory.offset, directory.offset + directory.original_size});
            state.tiff_zero_ranges.insert(state.tiff_zero_ranges.end(), thumbnail_pixels.begin(),
                                          thumbnail_pixels.end());
            for (const auto index : directory.entry_indices) {
                if (index < state.tiff_entries.size()) {
                    state.tiff_entries[index].selected = true;
                    state.tiff_entries[index].removed = true;
                }
            }
            for (auto& parent : state.tiff_directories) {
                if (!parent.thumbnail && parent.next_ifd == directory.offset) parent.next_ifd = 0U;
            }
        }
    }
    const auto thumbnail_removed = state.options.removal.all_supported_metadata && thumbnail_payload_safe &&
        std::any_of(state.tiff_directories.begin(), state.tiff_directories.end(),
                    [](const TiffDirectoryEdit& directory) { return directory.thumbnail; });
    for (auto& finding : findings) {
        if (finding.tiff_entry_index < state.tiff_entries.size()) {
            const auto& entry = state.tiff_entries[finding.tiff_entry_index];
            if (selected(state, finding.categories) && !entry.removed) state.all_selected_applied = false;
        } else if (finding.field == ImageMetadataField::embedded_thumbnail && thumbnail_removed) {
            finding.tiff_entry_index = std::numeric_limits<std::size_t>::max() - 1U;
        }
    }
    return true;
}

void append_standalone_tiff_report(AuditState& state, const std::vector<FindingDraft>& findings) {
    constexpr auto kRemovedThumbnailMarker = std::numeric_limits<std::size_t>::max() - 1U;
    for (const auto& item : findings) {
        bool removable{};
        bool removed{};
        if (item.tiff_entry_index < state.tiff_entries.size()) {
            const auto& entry = state.tiff_entries[item.tiff_entry_index];
            removable = entry.metadata;
            removed = entry.removed;
        } else if (item.tiff_entry_index == kRemovedThumbnailMarker) {
            removable = true;
            removed = true;
        }
        const bool item_selected = selected(state, item.categories);
        state.report.findings.push_back({item.field, item.source,
                                         static_cast<std::uint64_t>(item.offset),
                                         static_cast<std::uint64_t>(item.count), item.categories,
                                         removable, item_selected, removed});
        count_finding(state.report, item.field);
        if (item.field == ImageMetadataField::opaque_metadata) ++state.report.opaque_metadata_block_count;
        if (item_selected && !removed) state.all_selected_applied = false;
        if (!removed && (item.categories & kSensitive) != 0U) {
            state.report.potentially_sensitive_metadata_remains = true;
            if (item.field == ImageMetadataField::opaque_metadata) {
                state.report.retained_unknown_metadata_may_contain_private_data = true;
            }
        }
        if (removed && (item.categories & ~state.selected_categories) != 0U) {
            state.report.block_level_removal_may_remove_unselected_metadata = true;
        }
    }
    if (state.options.removal.all_supported_metadata && !findings.empty()) {
        state.report.block_level_removal_may_remove_unselected_metadata = true;
    }
    state.report.selected_removals_fully_applied = state.all_selected_applied;
}

[[nodiscard]] bool parse_standalone_tiff(AuditState& state) {
    state.standalone_tiff = true;
    std::vector<FindingDraft> findings;
    const auto fallback_to_opaque = [&state, &findings](std::string_view limitation) {
        findings.clear();
        state.tiff_entries.clear();
        state.tiff_directories.clear();
        state.tiff_zero_ranges.clear();
        state.report.metadata_scan_complete = false;
        state.report.selected_removals_fully_applied = !state.has_selection;
        state.all_selected_applied = !state.has_selection;
        state.report.potentially_sensitive_metadata_remains = true;
        state.report.retained_unknown_metadata_may_contain_private_data = true;
        add_limitation(state.report, limitation);
        findings.push_back({ImageMetadataField::opaque_metadata, "Opaque or malformed TIFF container",
                            0U, state.input.size(), kSensitive | kOpaque});
        append_standalone_tiff_report(state, findings);
        return true;
    };
    if (state.input.size() < 8U) {
        return fallback_to_opaque("Truncated TIFF headers remain opaque and are not traversed.");
    }
    const auto order_a = byte_at(state.input, 0U);
    const auto order_b = byte_at(state.input, 1U);
    if (!((order_a == 'I' && order_b == 'I') || (order_a == 'M' && order_b == 'M'))) {
        return fallback_to_opaque("Invalid TIFF byte-order markers remain opaque and are not traversed.");
    }
    const bool little = order_a == 'I';
    const auto version = read_u16(state.input, 2U, little);
    if (version == 43U) {
        return fallback_to_opaque("BigTIFF uses 64-bit offsets and remains opaque; no directories are traversed.");
    }
    if (version != 42U) {
        return fallback_to_opaque("Non-classic TIFF structures remain opaque and are not traversed.");
    }
    if (!parse_tiff_metadata(state, 0U, state.input.size(), findings)) {
        return fallback_to_opaque("Malformed or over-limit TIFF directories remain opaque and are not modified.");
    }
    if (!prepare_standalone_tiff_edits(state, findings)) {
        return fallback_to_opaque("TIFF payload ranges are ambiguous or malformed; the source is preserved unchanged.");
    }
    append_standalone_tiff_report(state, findings);
    add_limitation(state.report, "Classic TIFF metadata entries are removed in the preview while primary strip and tile payload ranges are preserved.");
    add_limitation(state.report, "Unrecognized TIFF tags are conservatively classified as potentially sensitive metadata; shared or ambiguous values remain unchanged.");
    return true;
}

[[nodiscard]] bool xml_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

[[nodiscard]] bool xml_name_char(char value) noexcept {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
           (value >= '0' && value <= '9') || value == '_' || value == ':' || value == '-' || value == '.';
}

[[nodiscard]] bool xml_entity_is_predefined_or_numeric(std::string_view entity) noexcept {
    if (entity == "amp" || entity == "lt" || entity == "gt" || entity == "quot" || entity == "apos") return true;
    if (entity.size() < 2U || entity[0] != '#') return false;
    std::size_t index = 1U;
    const bool hexadecimal = index < entity.size() && (entity[index] == 'x' || entity[index] == 'X');
    if (hexadecimal) ++index;
    if (index == entity.size()) return false;
    for (; index < entity.size(); ++index) {
        const char value = entity[index];
        const bool digit = value >= '0' && value <= '9';
        const bool hex_digit = (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F');
        if (!digit && !(hexadecimal && hex_digit)) return false;
    }
    return true;
}

[[nodiscard]] bool xmp_source_location(std::size_t packet_offset, std::size_t requested_count,
                                       std::size_t default_absolute_offset,
                                       std::span<const XmpSourceRange> source_ranges,
                                       std::size_t& source_offset, std::size_t& source_count) noexcept {
    for (const auto& range : source_ranges) {
        if (packet_offset < range.packet_offset || packet_offset - range.packet_offset >= range.packet_length) continue;
        if (range.whole_source_block) {
            source_offset = range.source_offset;
            source_count = range.byte_count;
            return true;
        }
        const auto delta = packet_offset - range.packet_offset;
        if (delta >= range.byte_count) return false;
        source_offset = range.source_offset + delta;
        source_count = std::min(requested_count, range.byte_count - delta);
        return source_count != 0U;
    }
    source_offset = default_absolute_offset + packet_offset;
    source_count = requested_count;
    return true;
}

[[nodiscard]] bool mark_xmp_uninspected(AuditState& state, std::vector<FindingDraft>& findings,
                                        std::size_t absolute_offset, std::size_t byte_count,
                                        std::string_view limitation) {
    state.report.metadata_scan_complete = false;
    add_limitation(state.report, limitation);
    return append_draft(findings, ImageMetadataField::opaque_metadata, "XMP metadata not fully inspected",
                        absolute_offset, byte_count, kSensitive | kOpaque);
}

[[nodiscard]] bool scan_xmp(AuditState& state, std::string_view xml, std::size_t absolute_offset,
                            std::vector<FindingDraft>& findings,
                            std::vector<std::string>* extended_xmp_references,
                            std::span<const XmpSourceRange> source_ranges) {
    struct Property {
        std::string_view name;
        ImageMetadataField field;
        std::string_view source;
        std::uint32_t categories;
    };
    constexpr std::array<Property, 24U> properties{{
        {"GPSLatitude", ImageMetadataField::gps_coordinates, "XMP GPS latitude", kLocation},
        {"GPSLongitude", ImageMetadataField::gps_coordinates, "XMP GPS longitude", kLocation},
        {"GPSAltitude", ImageMetadataField::gps_coordinates, "XMP GPS altitude", kLocation},
        {"GPSPosition", ImageMetadataField::gps_coordinates, "XMP GPS position", kLocation},
        {"BodySerialNumber", ImageMetadataField::camera_serial_number, "XMP camera serial number", kDevice},
        {"LensSerialNumber", ImageMetadataField::camera_serial_number, "XMP lens serial number", kDevice},
        {"SerialNumber", ImageMetadataField::device_identifier, "XMP device serial identifier", kDevice},
        {"ImageUniqueID", ImageMetadataField::device_identifier, "XMP image unique identifier", kDevice},
        {"CameraOwnerName", ImageMetadataField::comments_and_authorship, "XMP camera owner field", kDevice | kComments},
        {"DateTimeOriginal", ImageMetadataField::capture_timestamp, "XMP original capture timestamp", kTimestamp},
        {"DateTimeDigitized", ImageMetadataField::capture_timestamp, "XMP digitization timestamp", kTimestamp},
        {"CreateDate", ImageMetadataField::capture_timestamp, "XMP creation timestamp", kTimestamp},
        {"DateCreated", ImageMetadataField::capture_timestamp, "XMP creation timestamp", kTimestamp},
        {"ModifyDate", ImageMetadataField::modification_timestamp, "XMP modification timestamp", kTimestamp},
        {"MetadataDate", ImageMetadataField::modification_timestamp, "XMP metadata timestamp", kTimestamp},
        {"CreatorTool", ImageMetadataField::editing_software, "XMP editing software", kSoftware},
        {"ProcessingSoftware", ImageMetadataField::editing_software, "XMP processing software", kSoftware},
        {"Software", ImageMetadataField::editing_software, "XMP software field", kSoftware},
        {"History", ImageMetadataField::editing_software, "XMP editing history", kSoftware},
        {"description", ImageMetadataField::comments_and_authorship, "XMP description or comment", kComments},
        {"creator", ImageMetadataField::comments_and_authorship, "XMP creator or author", kComments},
        {"rights", ImageMetadataField::comments_and_authorship, "XMP rights or copyright", kComments},
        {"Instructions", ImageMetadataField::comments_and_authorship, "XMP editing instructions", kComments},
        {"HostComputer", ImageMetadataField::device_identifier, "XMP host computer identifier", kDevice}
    }};
    const auto opaque_offset = source_ranges.empty() ? absolute_offset : source_ranges.front().source_offset;
    const auto opaque_count = source_ranges.empty() ? xml.size() : source_ranges.front().byte_count;
    const auto mark_opaque = [&state, &findings, opaque_offset, opaque_count](std::string_view limitation) {
        return mark_xmp_uninspected(state, findings, opaque_offset, opaque_count, limitation);
    };
    if (xml.size() > kMaximumXmpPacketBytes) {
        return mark_opaque("XMP packets above the 1 MiB inspection limit remain opaque metadata.");
    }

    // Reject constructs that can define or reference caller-controlled entities. This scanner never
    // resolves entities, loads external identifiers, or attempts general-purpose XML parsing.
    for (std::size_t index = 0U; index < xml.size(); ++index) {
        if (index != 0U && index % kCancellationStride == 0U && state.cancellation.stop_requested()) return false;
        if (xml[index] == '\0') {
            return mark_opaque("XMP containing invalid XML bytes or entity constructs remains opaque metadata.");
        }
        if (xml[index] == '<' &&
            ((index + 9U <= xml.size() && ascii_equal_fold(xml.substr(index, 9U), "<!DOCTYPE")) ||
             (index + 8U <= xml.size() && ascii_equal_fold(xml.substr(index, 8U), "<!ENTITY")))) {
            return mark_opaque("XMP containing DTD or entity declarations remains opaque; no entities are resolved.");
        }
        if (xml[index] == '&') {
            const auto semicolon = xml.find(';', index + 1U);
            if (semicolon == std::string_view::npos || semicolon - index > 64U ||
                !xml_entity_is_predefined_or_numeric(xml.substr(index + 1U, semicolon - index - 1U))) {
                return mark_opaque("XMP containing DTD or entity declarations remains opaque; no entities are resolved.");
            }
            index = semicolon;
        }
    }

    std::array<bool, properties.size()> property_seen{};
    std::array<std::string_view, 128U> element_stack{};
    std::size_t element_depth{};
    std::size_t root_count{};
    bool any_property{};
    bool malformed_markup{};
    bool excessive_references{};
    const auto classify_name = [&](std::string_view local_name, std::size_t name_offset) -> bool {
        for (std::size_t property_index = 0U; property_index < properties.size(); ++property_index) {
            const auto& property = properties[property_index];
            if (property_seen[property_index] || !ascii_equal_fold(local_name, property.name)) continue;
            std::size_t source_offset{};
            std::size_t source_count{};
            if (!xmp_source_location(name_offset, property.name.size(), absolute_offset, source_ranges,
                                     source_offset, source_count)) {
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "XMP property offsets cross a chunk boundary and are reported at the containing metadata block.");
                source_offset = source_ranges.empty() ? absolute_offset + name_offset : source_ranges.front().source_offset;
                source_count = source_ranges.empty() ? property.name.size() : source_ranges.front().byte_count;
            }
            if (!append_draft(findings, property.field, property.source, source_offset, source_count,
                              property.categories)) return false;
            property_seen[property_index] = true;
            any_property = true;
            break;
        }
        return true;
    };

    std::size_t index{};
    while (index < xml.size()) {
        if (index != 0U && index % kCancellationStride == 0U && state.cancellation.stop_requested()) return false;
        if (xml[index] != '<') {
            if (element_depth == 0U && !xml_space(xml[index])) { malformed_markup = true; break; }
            ++index;
            continue;
        }
        if (xml.substr(index, 4U) == "<!--") {
            const auto end = xml.find("-->", index + 4U);
            if (end == std::string_view::npos) { malformed_markup = true; break; }
            index = end + 3U;
            continue;
        }
        if (xml.substr(index, 9U) == "<![CDATA[") {
            const auto end = xml.find("]]>", index + 9U);
            if (end == std::string_view::npos || element_depth == 0U) { malformed_markup = true; break; }
            index = end + 3U;
            continue;
        }
        if (xml.substr(index, 2U) == "<?") {
            const auto end = xml.find("?>", index + 2U);
            if (end == std::string_view::npos) { malformed_markup = true; break; }
            index = end + 2U;
            continue;
        }
        if (xml.substr(index, 2U) == "<!") { malformed_markup = true; break; }

        ++index;
        const bool closing_tag = index < xml.size() && xml[index] == '/';
        if (closing_tag) ++index;
        const auto name_begin = index;
        while (index < xml.size() && xml_name_char(xml[index])) ++index;
        if (name_begin == index || xml[name_begin] == ':' || xml[name_begin] == '-' || xml[name_begin] == '.') {
            malformed_markup = true;
            break;
        }
        const auto full_name = xml.substr(name_begin, index - name_begin);
        const auto colon = full_name.rfind(':');
        const auto prefix = colon == std::string_view::npos ? std::string_view{} : full_name.substr(0U, colon);
        const auto local_name = colon == std::string_view::npos ? full_name : full_name.substr(colon + 1U);
        if (local_name.empty()) { malformed_markup = true; break; }
        if (closing_tag) {
            if (element_depth == 0U || element_stack[element_depth - 1U] != full_name) {
                malformed_markup = true;
                break;
            }
            --element_depth;
        } else if (element_depth == 0U && ++root_count > 1U) {
            malformed_markup = true;
            break;
        }
        if (!closing_tag && !(ascii_equal_fold(prefix, "rdf") && ascii_equal_fold(local_name, "Description")) &&
            !classify_name(local_name, name_begin)) return false;
        if (closing_tag) {
            while (index < xml.size() && xml_space(xml[index])) ++index;
            if (index >= xml.size() || xml[index] != '>') { malformed_markup = true; break; }
            ++index;
            continue;
        }

        bool tag_closed{};
        bool self_closing{};
        while (index < xml.size()) {
            while (index < xml.size() && xml_space(xml[index])) ++index;
            if (index < xml.size() && xml[index] == '>') { ++index; tag_closed = true; break; }
            if (index + 1U < xml.size() && xml[index] == '/' && xml[index + 1U] == '>') {
                index += 2U;
                tag_closed = true;
                self_closing = true;
                break;
            }
            const auto attribute_begin = index;
            while (index < xml.size() && xml_name_char(xml[index])) ++index;
            if (attribute_begin == index || xml[attribute_begin] == ':' || xml[attribute_begin] == '-' ||
                xml[attribute_begin] == '.') { malformed_markup = true; break; }
            const auto attribute_name = xml.substr(attribute_begin, index - attribute_begin);
            const auto attribute_colon = attribute_name.rfind(':');
            const auto attribute_prefix = attribute_colon == std::string_view::npos
                                              ? std::string_view{}
                                              : attribute_name.substr(0U, attribute_colon);
            const auto attribute_local = attribute_colon == std::string_view::npos
                                             ? attribute_name
                                             : attribute_name.substr(attribute_colon + 1U);
            if (attribute_local.empty() || !classify_name(attribute_local, attribute_begin)) return false;
            while (index < xml.size() && xml_space(xml[index])) ++index;
            if (index >= xml.size() || xml[index] != '=') { malformed_markup = true; break; }
            ++index;
            while (index < xml.size() && xml_space(xml[index])) ++index;
            if (index >= xml.size() || (xml[index] != '\'' && xml[index] != '"')) { malformed_markup = true; break; }
            const char quote = xml[index++];
            const auto value_begin = index;
            while (index < xml.size() && xml[index] != quote) ++index;
            if (index >= xml.size()) { malformed_markup = true; break; }
            const auto value = xml.substr(value_begin, index - value_begin);
            if (value.find('<') != std::string_view::npos) { malformed_markup = true; break; }
            if (ascii_equal_fold(attribute_prefix, "xmpNote") &&
                ascii_equal_fold(attribute_local, "HasExtendedXMP") && extended_xmp_references != nullptr) {
                if (value.size() != 32U) {
                    excessive_references = true;
                } else {
                    std::string guid;
                    guid.reserve(32U);
                    for (const char digit : value) {
                        if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f') ||
                              (digit >= 'A' && digit <= 'F'))) {
                            malformed_markup = true;
                            break;
                        }
                        guid.push_back(digit >= 'a' && digit <= 'f'
                                           ? static_cast<char>(digit - ('a' - 'A'))
                                           : digit);
                    }
                    if (malformed_markup) break;
                    if (std::find(extended_xmp_references->begin(), extended_xmp_references->end(), guid) ==
                        extended_xmp_references->end()) {
                        if (extended_xmp_references->size() >= kMaximumJpegExtendedXmpGroups) {
                            excessive_references = true;
                        } else {
                            extended_xmp_references->push_back(std::move(guid));
                        }
                    }
                }
            }
            ++index;
        }
        if (malformed_markup || !tag_closed) { malformed_markup = true; break; }
        if (!self_closing) {
            if (element_depth >= element_stack.size()) { malformed_markup = true; break; }
            element_stack[element_depth++] = full_name;
        }
    }

    if (malformed_markup || excessive_references || element_depth != 0U || root_count != 1U) {
        return mark_opaque("Malformed or over-limit XMP markup remains opaque metadata.");
    }
    if (!append_draft(findings, ImageMetadataField::opaque_metadata,
                      any_property ? "Unclassified XMP properties" : "Unclassified XMP metadata",
                      opaque_offset, opaque_count, kSensitive | kOpaque)) return false;
    if (!state.options.xmp_values_inspected_by_caller) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "XMP values are not exposed; common property names are scanned, while unrecognized XML properties remain opaque.");
    }
    return true;
}

[[nodiscard]] bool parse_webp(AuditState& state) {
    constexpr std::size_t kWebpHeaderBytes = 12U;
    constexpr std::uint8_t kWebpIccFlag = 0x20U;
    constexpr std::uint8_t kWebpExifFlag = 0x08U;
    constexpr std::uint8_t kWebpXmpFlag = 0x04U;
    constexpr std::uint8_t kWebpReservedFlags = 0xC1U;
    if (state.input.size() < kWebpHeaderBytes || !bytes_equal(state.input, 0U, "RIFF") ||
        !bytes_equal(state.input, 8U, "WEBP")) return false;
    const auto riff_size = static_cast<std::size_t>(read_u32_le(state.input, 4U));
    if (riff_size < 4U || riff_size != state.input.size() - 8U) return false;

    std::size_t offset = kWebpHeaderBytes;
    std::size_t chunk_count{};
    bool saw_vp8x{};
    bool saw_image_payload{};
    bool saw_iccp{};
    bool saw_exif{};
    bool saw_xmp{};
    std::uint8_t declared_flags{};
    std::uint8_t flags_to_clear{};
    std::size_t flags_offset{};

    while (offset < state.input.size()) {
        if (state.cancellation.stop_requested() || ++chunk_count > kMaximumPngChunks ||
            !range_fits(state.input.size(), offset, 8U)) return false;
        const std::string_view type(reinterpret_cast<const char*>(state.input.data() + offset), 4U);
        const auto chunk_length = static_cast<std::size_t>(read_u32_le(state.input, offset + 4U));
        const auto payload = offset + 8U;
        const auto padding = chunk_length & 1U;
        if (chunk_length > std::numeric_limits<std::size_t>::max() - padding) return false;
        const auto padded_length = chunk_length + padding;
        if (!range_fits(state.input.size(), payload, padded_length)) return false;
        const auto end = payload + padded_length;

        if (type == "VP8X") {
            if (saw_vp8x || offset != kWebpHeaderBytes || chunk_length != 10U) return false;
            saw_vp8x = true;
            declared_flags = byte_at(state.input, payload);
            if ((declared_flags & kWebpReservedFlags) != 0U) return false;
            flags_offset = payload;
        } else if (type == "VP8 " || type == "VP8L" || type == "ANMF") {
            if (chunk_length == 0U) return false;
            saw_image_payload = true;
        } else if (type == "ICCP") {
            if (saw_iccp || chunk_length == 0U) return false;
            saw_iccp = true;
            std::vector<FindingDraft> findings{{ImageMetadataField::opaque_metadata,
                "WebP embedded color profile", offset, end - offset, kOpaque}};
            const auto removals_before = state.removals.size();
            if (!add_metadata_block(state, offset, end, std::move(findings), true, kOpaque)) return false;
            if (state.removals.size() != removals_before) flags_to_clear |= kWebpIccFlag;
        } else if (type == "EXIF") {
            if (saw_exif || chunk_length == 0U) return false;
            saw_exif = true;
            std::size_t tiff_offset = payload;
            std::size_t tiff_length = chunk_length;
            if (bytes_equal(state.input, payload, std::string_view("Exif\0\0", 6U))) {
                tiff_offset += 6U;
                tiff_length -= 6U;
            }
            std::vector<FindingDraft> findings;
            if (!parse_tiff_metadata(state, tiff_offset, tiff_length, findings)) return false;
            const auto removals_before = state.removals.size();
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
            if (state.removals.size() != removals_before) flags_to_clear |= kWebpExifFlag;
        } else if (type == "XMP ") {
            if (saw_xmp || chunk_length == 0U) return false;
            saw_xmp = true;
            std::vector<FindingDraft> findings;
            const auto xmp = std::string_view(reinterpret_cast<const char*>(state.input.data() + payload), chunk_length);
            if (!scan_xmp(state, xmp, payload, findings)) return false;
            const auto removals_before = state.removals.size();
            if (!add_metadata_block(state, offset, end, std::move(findings), true)) return false;
            if (state.removals.size() != removals_before) flags_to_clear |= kWebpXmpFlag;
        } else if (type != "VP8 " && type != "VP8L" && type != "ALPH" && type != "ANIM" &&
                   type != "ANMF" && type != "VP8X") {
            std::vector<FindingDraft> findings{{ImageMetadataField::opaque_metadata,
                "Unclassified WebP RIFF chunk", offset, end - offset, kSensitive | kOpaque}};
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "Unrecognized WebP RIFF chunks are retained as potentially sensitive opaque data.");
            if (!add_metadata_block(state, offset, end, std::move(findings), false)) return false;
        }
        offset = end;
    }
    if (offset != state.input.size() || !saw_image_payload) return false;
    const auto has_extended_metadata = saw_iccp || saw_exif || saw_xmp;
    if (has_extended_metadata && !saw_vp8x) return false;
    if (saw_vp8x) {
        if (((declared_flags & kWebpIccFlag) != 0U) != saw_iccp ||
            ((declared_flags & kWebpExifFlag) != 0U) != saw_exif ||
            ((declared_flags & kWebpXmpFlag) != 0U) != saw_xmp) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "WebP VP8X metadata flags disagree with the chunks present; container consistency is incomplete.");
        }
        if (flags_to_clear != 0U) state.webp_header_patch = WebpHeaderPatch{flags_offset, flags_to_clear};
    }
    add_limitation(state.report, "WebP metadata chunks are inspected without decoding or validating image bitstreams or animation frame payloads.");
    return true;
}

[[nodiscard]] bool parse_iptc_iim(AuditState& state, std::span<const std::byte> input,
                                  std::size_t begin, std::size_t end,
                                  std::vector<FindingDraft>& findings) {
    std::size_t cursor = begin;
    std::size_t datasets{};
    bool recognized{};
    bool unclassified{};
    while (cursor < end) {
        if (state.cancellation.stop_requested()) return false;
        if (byte_at(input, cursor) == 0U) {
            const auto padding_start = cursor;
            while (cursor < end && byte_at(input, cursor) == 0U) {
                ++cursor;
                if ((cursor - padding_start) % kCancellationStride == 0U && state.cancellation.stop_requested()) return false;
            }
            if (cursor == end) break;
        }
        if (byte_at(input, cursor) != 0x1CU) return false;
        if (++datasets > kMaximumIptcDatasets || !range_fits(end, cursor, 5U)) return false;
        const auto record = byte_at(input, cursor + 1U);
        const auto dataset = byte_at(input, cursor + 2U);
        const auto raw_length = read_u16_be(input, cursor + 3U);
        std::size_t header_length = 5U;
        std::size_t data_length = raw_length;
        if ((raw_length & 0x8000U) != 0U) {
            const auto length_bytes = static_cast<std::size_t>(raw_length & 0x7FFFU);
            if (length_bytes == 0U || length_bytes > 4U || !range_fits(end, cursor + 5U, length_bytes)) return false;
            data_length = 0U;
            for (std::size_t index = 0U; index < length_bytes; ++index) {
                if (data_length > (std::numeric_limits<std::size_t>::max() >> 8U)) return false;
                data_length = (data_length << 8U) | byte_at(input, cursor + 5U + index);
            }
            header_length += length_bytes;
        }
        if (!range_fits(end, cursor + header_length, data_length)) return false;
        ImageMetadataField field = ImageMetadataField::opaque_metadata;
        std::uint32_t categories{};
        std::string_view label = "IPTC unclassified dataset";
        if (record == 2U) {
            if (dataset == 55U || dataset == 60U) {
                field = ImageMetadataField::capture_timestamp;
                categories = kTimestamp;
                label = "IPTC original creation date or time";
            } else if (dataset == 65U || dataset == 70U) {
                field = ImageMetadataField::editing_software;
                categories = kSoftware;
                label = "IPTC origin software";
            } else if (dataset == 90U || dataset == 95U || dataset == 100U || dataset == 101U ||
                       dataset == 92U || dataset == 93U) {
                field = ImageMetadataField::gps_coordinates;
                categories = kLocation;
                label = "IPTC location field";
            } else if (dataset == 80U || dataset == 85U || dataset == 105U || dataset == 110U ||
                       dataset == 115U || dataset == 116U || dataset == 120U || dataset == 122U ||
                       dataset == 5U || dataset == 3U) {
                field = ImageMetadataField::comments_and_authorship;
                categories = kComments;
                label = "IPTC comment or authorship field";
            }
        }
        if (categories != 0U) {
            if (!append_draft(findings, field, label, cursor + header_length, data_length, categories)) return false;
            recognized = true;
        } else {
            unclassified = true;
        }
        cursor += header_length + data_length;
    }
    if (!recognized || unclassified) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "Unrecognized IPTC datasets are treated as opaque metadata.");
        return append_draft(findings, ImageMetadataField::opaque_metadata, "Unclassified IPTC metadata",
                            begin, end - begin, kSensitive | kOpaque);
    }
    return true;
}

[[nodiscard]] bool scan_photoshop_resources(AuditState& state, std::size_t payload_offset,
                                            std::size_t payload_length,
                                            std::vector<FindingDraft>& findings) {
    const auto end = payload_offset + payload_length;
    if (!bytes_equal(state.input, payload_offset, std::string_view("Photoshop 3.0\0", 14U))) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "Non-Photoshop-3.0 JPEG APP13 payloads are preserved as opaque metadata.");
        return append_draft(findings, ImageMetadataField::opaque_metadata, "Unclassified JPEG APP13 metadata",
                            payload_offset, payload_length, kSensitive | kOpaque);
    }
    std::size_t cursor = payload_offset + 14U;
    std::size_t resource_count{};
    bool saw_iptc{};
    while (cursor < end) {
        if (state.cancellation.stop_requested()) return false;
        if (++resource_count > kMaximumIptcDatasets) return false;
        if (!range_fits(end, cursor, 7U) || !bytes_equal(state.input, cursor, "8BIM")) return false;
        const auto resource_id = read_u16_be(state.input, cursor + 4U);
        cursor += 6U;
        const auto name_length = static_cast<std::size_t>(byte_at(state.input, cursor));
        ++cursor;
        // Pascal name field after the length byte: the name plus a pad byte when
        // the length byte and name together are odd.
        const auto padded_name_length = name_length + ((name_length + 1U) & 1U);
        if (!range_fits(end, cursor, padded_name_length + 4U)) return false;
        cursor += padded_name_length;
        const auto resource_length = static_cast<std::size_t>(read_u32_be(state.input, cursor));
        cursor += 4U;
        if (!range_fits(end, cursor, resource_length)) return false;
        const auto resource_end = cursor + resource_length;
        if (resource_id == 0x0404U) {
            saw_iptc = true;
            if (!parse_iptc_iim(state, state.input, cursor, resource_end, findings)) return false;
        }
        cursor = resource_end + (resource_length & 1U);
        if (cursor > end) return false;
    }
    if (!saw_iptc) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "JPEG Photoshop resources other than IPTC are not decoded.");
        return append_draft(findings, ImageMetadataField::opaque_metadata, "Unclassified Photoshop resources",
                            payload_offset, payload_length, kSensitive | kOpaque);
    }
    // Other resources in this APP13 block can contain authorship or device metadata.
    state.report.metadata_scan_complete = false;
    add_limitation(state.report, "Other Photoshop image resources in an IPTC block remain opaque.");
    if (!append_draft(findings, ImageMetadataField::opaque_metadata, "Other Photoshop image resources",
                      payload_offset, payload_length, kSensitive | kOpaque)) return false;
    return true;
}

[[nodiscard]] bool jpeg_is_frame(std::uint8_t marker) noexcept {
    return (marker >= 0xC0U && marker <= 0xC3U) || (marker >= 0xC5U && marker <= 0xC7U) ||
           (marker >= 0xC9U && marker <= 0xCBU) || (marker >= 0xCDU && marker <= 0xCFU);
}

[[nodiscard]] bool scan_jpeg_entropy(AuditState& state, std::size_t& offset) noexcept {
    std::size_t bytes_since_check{};
    while (offset < state.input.size()) {
        if (byte_at(state.input, offset) != 0xFFU) {
            ++offset;
            if (++bytes_since_check >= kCancellationStride) {
                bytes_since_check = 0U;
                if (state.cancellation.stop_requested()) return false;
            }
            continue;
        }
        const auto marker_start = offset;
        auto marker_offset = offset + 1U;
        while (marker_offset < state.input.size() && byte_at(state.input, marker_offset) == 0xFFU) {
            ++marker_offset;
            if ((marker_offset - marker_start) % kCancellationStride == 0U && state.cancellation.stop_requested()) return false;
        }
        if (marker_offset >= state.input.size()) return false;
        const auto marker = byte_at(state.input, marker_offset);
        if (marker == 0x00U || (marker >= 0xD0U && marker <= 0xD7U)) {
            offset = marker_offset + 1U;
            bytes_since_check += offset - marker_start;
            if (bytes_since_check >= kCancellationStride) {
                bytes_since_check = 0U;
                if (state.cancellation.stop_requested()) return false;
            }
            continue;
        }
        offset = marker_start;
        return true;
    }
    return false;
}

[[nodiscard]] bool add_extended_xmp_opaque_chunk(AuditState& state, const ExtendedXmpChunk& chunk,
                                                 std::string_view source) {
    std::vector<FindingDraft> findings;
    if (!append_draft(findings, ImageMetadataField::opaque_metadata, source, chunk.data_offset,
                      chunk.data_length, kSensitive | kOpaque)) return false;
    return add_metadata_block(state, chunk.marker_begin, chunk.segment_end, std::move(findings), true);
}

[[nodiscard]] bool finish_jpeg_extended_xmp(AuditState& state,
                                            const std::vector<ExtendedXmpChunk>& chunks,
                                            const std::vector<std::string>& references,
                                            bool over_limit_chunks_seen) {
    struct Group {
        std::string guid;
        std::uint32_t full_length{};
        std::vector<const ExtendedXmpChunk*> chunks;
        bool inconsistent_length{};
    };
    std::vector<Group> groups;
    groups.reserve(std::min(chunks.size(), kMaximumJpegExtendedXmpGroups + 1U));
    for (const auto& chunk : chunks) {
        auto group = std::find_if(groups.begin(), groups.end(), [&chunk](const Group& candidate) {
            return candidate.guid == chunk.guid;
        });
        if (group == groups.end()) {
            groups.push_back({chunk.guid, chunk.full_length, {}, false});
            group = std::prev(groups.end());
        } else if (group->full_length != chunk.full_length) {
            group->inconsistent_length = true;
        }
        group->chunks.push_back(&chunk);
    }

    if (over_limit_chunks_seen) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "JPEG extended XMP exceeds the bounded chunk or packet limit; excess chunks remain opaque.");
    }
    std::size_t aggregate_bytes{};
    for (auto& group : groups) {
        if (state.cancellation.stop_requested()) return false;
        const bool referenced = std::find(references.begin(), references.end(), group.guid) != references.end();
        bool complete = referenced && !group.inconsistent_length && group.full_length != 0U &&
                        group.full_length <= kMaximumXmpPacketBytes &&
                        groups.size() <= kMaximumJpegExtendedXmpGroups;
        if (group.full_length > kMaximumJpegExtendedXmpAggregateBytes -
                                    std::min(aggregate_bytes, kMaximumJpegExtendedXmpAggregateBytes)) {
            complete = false;
        } else {
            aggregate_bytes += group.full_length;
        }
        if (!referenced) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "JPEG extended XMP without a matching standard-packet GUID reference remains opaque.");
        }
        if (groups.size() > kMaximumJpegExtendedXmpGroups) complete = false;

        auto ordered = group.chunks;
        std::sort(ordered.begin(), ordered.end(), [](const auto* left, const auto* right) {
            if (left->packet_offset != right->packet_offset) return left->packet_offset < right->packet_offset;
            if (left->data_length != right->data_length) return left->data_length < right->data_length;
            return left->data_offset < right->data_offset;
        });
        SensitiveString packet;
        std::vector<XmpSourceRange> source_ranges;
        if (complete) {
            packet.value.reserve(group.full_length);
            source_ranges.reserve(ordered.size());
            std::size_t cursor{};
            const ExtendedXmpChunk* previous_unique{};
            for (const auto* chunk : ordered) {
                if (state.cancellation.stop_requested()) return false;
                const auto chunk_end = static_cast<std::size_t>(chunk->packet_offset) + chunk->data_length;
                if (previous_unique != nullptr && chunk->packet_offset == previous_unique->packet_offset &&
                    chunk->data_length == previous_unique->data_length) {
                    bool same_bytes{true};
                    for (std::size_t index = 0U; index < chunk->data_length; ++index) {
                        if (index != 0U && index % kCancellationStride == 0U &&
                            state.cancellation.stop_requested()) return false;
                        if (state.input[chunk->data_offset + index] !=
                            state.input[previous_unique->data_offset + index]) {
                            same_bytes = false;
                            break;
                        }
                    }
                    if (state.cancellation.stop_requested()) return false;
                    if (same_bytes) continue;
                    complete = false;
                    break;
                }
                if (chunk->packet_offset != cursor || chunk_end > group.full_length) {
                    complete = false;
                    break;
                }
                std::size_t copied{};
                while (copied < chunk->data_length) {
                    if (state.cancellation.stop_requested()) return false;
                    const auto count = std::min(kCancellationStride, chunk->data_length - copied);
                    packet.value.append(reinterpret_cast<const char*>(state.input.data() + chunk->data_offset + copied),
                                        count);
                    copied += count;
                }
                source_ranges.push_back({chunk->packet_offset, chunk->data_length, chunk->data_offset,
                                         chunk->data_length, false});
                cursor = chunk_end;
                previous_unique = chunk;
            }
            if (cursor != group.full_length || packet.value.size() != group.full_length) complete = false;
        }

        std::vector<FindingDraft> semantic_findings;
        if (complete && !ordered.empty()) {
            if (!scan_xmp(state, packet.value, ordered.front()->data_offset, semantic_findings,
                          nullptr, source_ranges)) return false;
        } else {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "JPEG extended XMP has missing, overlapping, conflicting, oversized, or unreferenced chunks and remains opaque.");
        }

        bool first_chunk{true};
        for (const auto* chunk : group.chunks) {
            if (state.cancellation.stop_requested()) return false;
            if (first_chunk && complete) {
                if (!add_metadata_block(state, chunk->marker_begin, chunk->segment_end,
                                        std::move(semantic_findings), true)) return false;
                first_chunk = false;
            } else {
                if (!add_extended_xmp_opaque_chunk(state, *chunk,
                                                   complete ? "Extended XMP continuation chunk"
                                                            : "Incomplete extended XMP metadata")) return false;
                first_chunk = false;
            }
        }
    }

    for (const auto& reference : references) {
        const auto found = std::find_if(groups.begin(), groups.end(), [&reference](const Group& group) {
            return group.guid == reference;
        });
        if (found == groups.end()) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "A standard XMP packet references a missing extended packet; XMP coverage is incomplete.");
        }
    }
    std::sort(state.removals.begin(), state.removals.end(), [](const RemovalSpan& left, const RemovalSpan& right) {
        return left.begin < right.begin;
    });
    return true;
}

[[nodiscard]] bool parse_jpeg(AuditState& state) {
    if (state.input.size() < 4U || byte_at(state.input, 0U) != 0xFFU || byte_at(state.input, 1U) != 0xD8U) return false;
    std::size_t offset = 2U;
    std::size_t marker_count{};
    std::vector<ExtendedXmpChunk> extended_xmp_chunks;
    std::vector<std::string> extended_xmp_references;
    bool extended_xmp_over_limit{};
    bool saw_frame{};
    bool saw_scan{};
    bool saw_eoi{};
    while (offset < state.input.size()) {
        if (state.cancellation.stop_requested()) return false;
        if (++marker_count > kMaximumJpegMarkers || byte_at(state.input, offset) != 0xFFU) return false;
        const auto marker_begin = offset;
        while (offset < state.input.size() && byte_at(state.input, offset) == 0xFFU) {
            ++offset;
            if ((offset - marker_begin) % kCancellationStride == 0U && state.cancellation.stop_requested()) return false;
        }
        if (offset >= state.input.size()) return false;
        const auto marker = byte_at(state.input, offset++);
        if (marker == 0x00U) return false;
        if (marker == 0xD9U) {
            saw_eoi = true;
            return saw_frame && saw_scan && offset == state.input.size() &&
                   finish_jpeg_extended_xmp(state, extended_xmp_chunks, extended_xmp_references,
                                            extended_xmp_over_limit);
        }
        if (marker == 0xD8U || (marker >= 0xD0U && marker <= 0xD7U)) return false;
        if (marker == 0x01U) continue;
        if (!range_fits(state.input.size(), offset, 2U)) return false;
        const auto segment_length = static_cast<std::size_t>(read_u16_be(state.input, offset));
        if (segment_length < 2U || !range_fits(state.input.size(), offset, segment_length)) return false;
        const auto payload_offset = offset + 2U;
        const auto payload_length = segment_length - 2U;
        const auto segment_end = offset + segment_length;
        if (jpeg_is_frame(marker)) {
            if (payload_length < 6U) return false;
            saw_frame = true;
        }
        if (marker == 0xDAU) {
            if (!saw_frame || payload_length < 4U) return false;
            saw_scan = true;
        }
        std::vector<FindingDraft> findings;
        bool metadata_block{};
        if (marker == 0xFEU) {
            metadata_block = true;
            if (!append_draft(findings, ImageMetadataField::comments_and_authorship, "JPEG comment",
                              payload_offset, payload_length, kComments)) return false;
        } else if (marker >= 0xE0U && marker <= 0xEFU) {
            if (marker == 0xE1U && bytes_equal(state.input, payload_offset, std::string_view("Exif\0\0", 6U))) {
                metadata_block = true;
                if (!parse_tiff_metadata(state, payload_offset + 6U, payload_length - 6U, findings)) return false;
            } else if (marker == 0xE1U && bytes_equal(state.input, payload_offset,
                                                     std::string_view("http://ns.adobe.com/xap/1.0/\0", 29U))) {
                metadata_block = true;
                const auto xmp_offset = payload_offset + 29U;
                const auto xmp_length = payload_length - 29U;
                const auto xml = std::string_view(reinterpret_cast<const char*>(state.input.data() + xmp_offset), xmp_length);
                if (!scan_xmp(state, xml, xmp_offset, findings, &extended_xmp_references)) return false;
            } else if (marker == 0xE1U && bytes_equal(state.input, payload_offset,
                                                     std::string_view("http://ns.adobe.com/xmp/extension/\0", 35U))) {
                constexpr std::size_t kExtendedXmpHeaderBytes = 75U;
                if (payload_length < kExtendedXmpHeaderBytes) return false;
                std::string guid;
                guid.reserve(32U);
                for (std::size_t guid_index = 0U; guid_index < 32U; ++guid_index) {
                    const auto digit = static_cast<char>(byte_at(state.input, payload_offset + 35U + guid_index));
                    if (!((digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f') ||
                          (digit >= 'A' && digit <= 'F'))) return false;
                    guid.push_back(digit >= 'a' && digit <= 'f'
                                       ? static_cast<char>(digit - ('a' - 'A'))
                                       : digit);
                }
                const auto full_length = read_u32_be(state.input, payload_offset + 67U);
                const auto packet_offset = read_u32_be(state.input, payload_offset + 71U);
                const auto data_offset = payload_offset + kExtendedXmpHeaderBytes;
                const auto data_length = payload_length - kExtendedXmpHeaderBytes;
                if (full_length == 0U || data_length == 0U || packet_offset > full_length ||
                    data_length > static_cast<std::size_t>(full_length - packet_offset)) return false;
                const ExtendedXmpChunk chunk{std::move(guid), full_length, packet_offset, data_offset,
                                             data_length, marker_begin, segment_end};
                metadata_block = false;
                if (full_length > kMaximumXmpPacketBytes ||
                    extended_xmp_chunks.size() >= kMaximumJpegExtendedXmpChunks) {
                    extended_xmp_over_limit = true;
                    state.report.metadata_scan_complete = false;
                    if (!add_extended_xmp_opaque_chunk(state, chunk, "Extended XMP beyond inspection limit")) return false;
                } else {
                    extended_xmp_chunks.push_back(chunk);
                }
            } else if (marker == 0xEDU && (bytes_equal(state.input, payload_offset, std::string_view("Photoshop 3.0\0", 14U)) ||
                                          bytes_equal(state.input, payload_offset, "Adobe_Photoshop2.5:"))) {
                metadata_block = true;
                if (!scan_photoshop_resources(state, payload_offset, payload_length, findings)) return false;
            } else if (marker == 0xE2U && bytes_equal(state.input, payload_offset, std::string_view("ICC_PROFILE\0", 12U))) {
                metadata_block = true;
                if (!append_draft(findings, ImageMetadataField::opaque_metadata, "JPEG ICC color profile",
                                  payload_offset, payload_length, kOpaque)) return false;
            } else if (marker == 0xE0U && bytes_equal(state.input, payload_offset, std::string_view("JFXX\0", 5U))) {
                metadata_block = true;
                if (payload_length < 6U) return false;
                if (!append_draft(findings, ImageMetadataField::embedded_thumbnail,
                                  "JPEG JFXX embedded thumbnail", payload_offset + 6U,
                                  payload_length - 6U, kSensitive | kOpaque)) return false;
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "JPEG JFXX thumbnail pixels are detected but not decoded or inspected.");
            } else if (marker == 0xE0U && bytes_equal(state.input, payload_offset, std::string_view("JFIF\0", 5U))) {
                metadata_block = true;
                if (!append_draft(findings, ImageMetadataField::opaque_metadata, "JPEG JFIF metadata",
                                  payload_offset, payload_length, kOpaque)) return false;
            } else {
                metadata_block = true;
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "Unrecognized JPEG application segments remain opaque metadata.");
                if (!append_draft(findings, ImageMetadataField::opaque_metadata, "Unclassified JPEG application metadata",
                                  payload_offset, payload_length, kSensitive | kOpaque)) return false;
            }
        }
        if (metadata_block && !add_metadata_block(state, marker_begin, segment_end, std::move(findings), true)) return false;
        offset = segment_end;
        if (marker == 0xDAU && !scan_jpeg_entropy(state, offset)) return false;
    }
    return saw_frame && saw_scan && saw_eoi;
}

[[nodiscard]] std::optional<std::vector<std::byte>> make_preview(AuditState& state) {
    std::vector<std::byte> corrected;
    corrected.reserve(state.input.size());
    for (std::size_t offset = 0U; offset < state.input.size();) {
        if (state.cancellation.stop_requested()) return std::nullopt;
        const auto count = std::min(kCancellationStride, state.input.size() - offset);
        corrected.insert(corrected.end(), state.input.begin() + static_cast<std::ptrdiff_t>(offset),
                         state.input.begin() + static_cast<std::ptrdiff_t>(offset + count));
        offset += count;
    }
    for (const auto& patch : state.png_time_patches) {
        if (state.cancellation.stop_requested()) return std::nullopt;
        corrected[patch.data_offset] = static_cast<std::byte>((patch.value.year >> 8U) & 0xFFU);
        corrected[patch.data_offset + 1U] = static_cast<std::byte>(patch.value.year & 0xFFU);
        corrected[patch.data_offset + 2U] = static_cast<std::byte>(patch.value.month);
        corrected[patch.data_offset + 3U] = static_cast<std::byte>(patch.value.day);
        corrected[patch.data_offset + 4U] = static_cast<std::byte>(patch.value.hour);
        corrected[patch.data_offset + 5U] = static_cast<std::byte>(patch.value.minute);
        corrected[patch.data_offset + 6U] = static_cast<std::byte>(patch.value.second);
        std::uint32_t crc = 0xFFFF'FFFFU;
        const auto type_offset = patch.chunk_begin + 4U;
        for (std::size_t index = 0U; index < 11U; ++index) {
            crc ^= std::to_integer<std::uint8_t>(corrected[type_offset + index]);
            for (unsigned int bit = 0U; bit < 8U; ++bit) {
                crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
            }
        }
        crc ^= 0xFFFF'FFFFU;
        corrected[patch.crc_offset] = static_cast<std::byte>((crc >> 24U) & 0xFFU);
        corrected[patch.crc_offset + 1U] = static_cast<std::byte>((crc >> 16U) & 0xFFU);
        corrected[patch.crc_offset + 2U] = static_cast<std::byte>((crc >> 8U) & 0xFFU);
        corrected[patch.crc_offset + 3U] = static_cast<std::byte>(crc & 0xFFU);
    }
    if (state.standalone_tiff) {
        const bool little = byte_at(state.input, 0U) == 'I';
        for (const auto& directory : state.tiff_directories) {
            if (state.cancellation.stop_requested()) return std::nullopt;
            if (directory.thumbnail && state.options.removal.all_supported_metadata) continue;
            std::size_t retained_count{};
            for (std::size_t index_position = 0U; index_position < directory.entry_indices.size(); ++index_position) {
                if ((index_position % 256U) == 0U && state.cancellation.stop_requested()) return std::nullopt;
                const auto index = directory.entry_indices[index_position];
                if (index < state.tiff_entries.size() && !state.tiff_entries[index].removed) ++retained_count;
            }
            const bool entries_changed = retained_count != directory.entry_indices.size();
            if (!entries_changed && directory.next_ifd == directory.original_next_ifd) continue;
            auto write_u16 = [&corrected, little](std::size_t offset, std::uint16_t value) {
                corrected[offset] = static_cast<std::byte>(little ? (value & 0xFFU) : ((value >> 8U) & 0xFFU));
                corrected[offset + 1U] = static_cast<std::byte>(little ? ((value >> 8U) & 0xFFU) : (value & 0xFFU));
            };
            auto write_u32 = [&corrected, little](std::size_t offset, std::uint32_t value) {
                for (std::size_t index = 0U; index < 4U; ++index) {
                    const auto shift = little ? index * 8U : (3U - index) * 8U;
                    corrected[offset + index] = static_cast<std::byte>((value >> shift) & 0xFFU);
                }
            };
            write_u16(directory.offset, static_cast<std::uint16_t>(retained_count));
            std::size_t output_entry = directory.offset + 2U;
            for (std::size_t index_position = 0U; index_position < directory.entry_indices.size(); ++index_position) {
                if ((index_position % 256U) == 0U && state.cancellation.stop_requested()) return std::nullopt;
                const auto index = directory.entry_indices[index_position];
                if (index >= state.tiff_entries.size() || state.tiff_entries[index].removed) continue;
                const auto input_entry = state.tiff_entries[index].entry_offset;
                std::copy_n(state.input.begin() + static_cast<std::ptrdiff_t>(input_entry), 12U,
                            corrected.begin() + static_cast<std::ptrdiff_t>(output_entry));
                output_entry += 12U;
            }
            write_u32(output_entry, directory.next_ifd);
            const auto directory_end = directory.offset + directory.original_size;
            std::fill(corrected.begin() + static_cast<std::ptrdiff_t>(output_entry + 4U),
                      corrected.begin() + static_cast<std::ptrdiff_t>(directory_end), std::byte{0});
        }
        for (const auto& range : state.tiff_zero_ranges) {
            if (state.cancellation.stop_requested()) return std::nullopt;
            if (!range_fits(corrected.size(), range.begin, range.end - range.begin)) return std::nullopt;
            std::fill(corrected.begin() + static_cast<std::ptrdiff_t>(range.begin),
                      corrected.begin() + static_cast<std::ptrdiff_t>(range.end), std::byte{0});
        }
    }
    std::vector<std::byte> output;
    output.reserve(state.report.preview_bytes);
    std::size_t cursor{};
    const auto append_range = [&state, &corrected, &output](std::size_t begin, std::size_t end) {
        while (begin < end) {
            if (state.cancellation.stop_requested()) return false;
            const auto count = std::min(kCancellationStride, end - begin);
            output.insert(output.end(), corrected.begin() + static_cast<std::ptrdiff_t>(begin),
                          corrected.begin() + static_cast<std::ptrdiff_t>(begin + count));
            begin += count;
        }
        return true;
    };
    for (const auto& span : state.removals) {
        if (!append_range(cursor, span.begin)) return std::nullopt;
        cursor = span.end;
    }
    if (!append_range(cursor, corrected.size())) return std::nullopt;
    if (state.report.format == AuditedImageMetadataFormat::webp) {
        if (output.size() < 12U || output.size() - 8U > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        const auto riff_size = static_cast<std::uint32_t>(output.size() - 8U);
        output[4U] = static_cast<std::byte>(riff_size & 0xFFU);
        output[5U] = static_cast<std::byte>((riff_size >> 8U) & 0xFFU);
        output[6U] = static_cast<std::byte>((riff_size >> 16U) & 0xFFU);
        output[7U] = static_cast<std::byte>((riff_size >> 24U) & 0xFFU);
        if (state.webp_header_patch.has_value()) {
            const auto& patch = *state.webp_header_patch;
            auto output_offset = patch.flags_offset;
            for (const auto& span : state.removals) {
                if (span.end <= patch.flags_offset) {
                    output_offset -= span.end - span.begin;
                } else if (span.begin <= patch.flags_offset && patch.flags_offset < span.end) {
                    return std::nullopt;
                }
            }
            if (output_offset >= output.size()) return std::nullopt;
            auto flags = std::to_integer<std::uint8_t>(output[output_offset]);
            flags = static_cast<std::uint8_t>(flags & static_cast<std::uint8_t>(~patch.clear_flags));
            output[output_offset] = static_cast<std::byte>(flags);
        }
    }
    return output;
}

} // namespace

OperationResult<ImageMetadataPrivacyAuditorReport>
audit_image_metadata_privacy(std::span<const std::byte> input,
                              const ImageMetadataPrivacyAuditorOptions& options,
                              std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled_error();
    const auto byte_limit = std::min(options.maximum_input_bytes,
                                     kImageMetadataPrivacyAuditorMaximumInputBytes);
    if (input.empty() || byte_limit == 0U || input.size() > byte_limit) {
        return invalid_input("Image data is empty or exceeds the configured analysis bound.");
    }
    const bool looks_like_png = input.size() >= 8U && byte_at(input, 0U) == 0x89U &&
                                byte_at(input, 1U) == 'P' && byte_at(input, 2U) == 'N' && byte_at(input, 3U) == 'G';
    const bool looks_like_jpeg = input.size() >= 2U && byte_at(input, 0U) == 0xFFU && byte_at(input, 1U) == 0xD8U;
    const bool looks_like_webp = input.size() >= 12U && bytes_equal(input, 0U, "RIFF") &&
                                 bytes_equal(input, 8U, "WEBP");
    const bool looks_like_tiff = input.size() >= 2U &&
        ((byte_at(input, 0U) == 'I' && byte_at(input, 1U) == 'I') ||
         (byte_at(input, 0U) == 'M' && byte_at(input, 1U) == 'M'));
    if (options.correct_png_modification_time && (looks_like_jpeg || looks_like_webp || looks_like_tiff)) {
        return OperationError{OperationErrorCode::unsupported,
                              "Modification-time correction is supported only for PNG images."};
    }
    if (options.correct_png_modification_time && looks_like_png && !options.removal.timestamps &&
        !options.removal.all_supported_metadata && !valid_png_time(options.png_modification_time)) {
        return invalid_input("The requested PNG modification time is not a valid calendar value.");
    }
    ImageMetadataPrivacyAuditorReport report;
    report.input_bytes = input.size();
    report.preview_bytes = input.size();
    report.metadata_scan_complete = true;
    report.selected_removals_fully_applied = true;
    report.image_payload_bytes_preserved = true;
    report.metadata_values_exposed = false;
    report.embedded_thumbnail_pixels_inspected = false;
    report.exif_maker_notes_decoded = false;
    report.findings.reserve(std::min(input.size() / 16U, kImageMetadataPrivacyAuditorMaximumFindings));
    std::uint32_t selected_categories{};
    const auto& selection = options.removal;
    if (selection.location) selected_categories |= kLocation;
    if (selection.device_identifiers) selected_categories |= kDevice;
    if (selection.timestamps) selected_categories |= kTimestamp;
    if (selection.editing_software) selected_categories |= kSoftware;
    if (selection.comments_and_authorship) selected_categories |= kComments;
    AuditState state{input,     options,   cancellation, report, {}, {}, std::nullopt, {},
                     {},        {},        selected_categories,
                     selected_categories != 0U || selection.all_supported_metadata};

    bool parsed{};
    if (input.size() >= 8U && byte_at(input, 0U) == 0x89U && byte_at(input, 1U) == 'P' &&
        byte_at(input, 2U) == 'N' && byte_at(input, 3U) == 'G') {
        report.format = AuditedImageMetadataFormat::png;
        parsed = parse_png(state);
    } else if (input.size() >= 2U && byte_at(input, 0U) == 0xFFU && byte_at(input, 1U) == 0xD8U) {
        report.format = AuditedImageMetadataFormat::jpeg;
        parsed = parse_jpeg(state);
    } else if (input.size() >= 12U && bytes_equal(input, 0U, "RIFF") && bytes_equal(input, 8U, "WEBP")) {
        report.format = AuditedImageMetadataFormat::webp;
        parsed = parse_webp(state);
    } else if (looks_like_tiff) {
        report.format = AuditedImageMetadataFormat::tiff;
        parsed = parse_standalone_tiff(state);
    } else {
        return OperationError{OperationErrorCode::unsupported,
                              "Only complete JPEG, PNG, WebP, and classic TIFF containers are supported by this metadata auditor."};
    }
    if (!parsed) {
        if (cancellation.stop_requested()) return cancelled_error();
        return invalid_input("The image or supported metadata framing is malformed or exceeds parser bounds.");
    }
    auto preview = make_preview(state);
    if (!preview.has_value()) return cancelled_error();
    report.preview_bytes_data = std::move(*preview);
    report.preview_bytes = report.preview_bytes_data.size();
    report.selected_removals_fully_applied = state.all_selected_applied;
    for (const auto& finding : report.findings) {
        if (finding.selected_for_removal && finding.removable && !finding.removed) {
            report.selected_removals_fully_applied = false;
        }
        if (finding.selected_for_removal && !finding.removable) {
            report.selected_removals_fully_applied = false;
        }
        if (!finding.removed && (finding.possible_category_mask & kSensitive) != 0U) {
            report.potentially_sensitive_metadata_remains = true;
        }
        if (!finding.removed && finding.field == ImageMetadataField::opaque_metadata &&
            (finding.possible_category_mask & kSensitive) != 0U) {
            report.retained_unknown_metadata_may_contain_private_data = true;
        }
    }
    add_limitation(report, "GIF, HEIF, AVIF, and other formats outside JPEG, PNG, WebP, and classic TIFF are unsupported.");
    add_limitation(report, "Metadata values are never returned. EXIF/IPTC/XMP findings contain fixed labels and byte ranges only.");
    add_limitation(report, "JPEG removal is applied to complete segments, PNG removal to complete chunks, and TIFF removal to complete IFD entries and their exclusively referenced values.");
    add_limitation(report, "PNG modification time can be corrected. JPEG EXIF timestamp correction and direct editing of individual metadata values are unsupported.");
    add_limitation(report, "MakerNotes and embedded thumbnail pixels are not decoded; only their containing metadata can be removed.");
    add_limitation(report, "Removing ICC profiles or image display and resolution metadata can change rendering or reported physical size.");
    if (options.correct_png_modification_time && report.format == AuditedImageMetadataFormat::png) {
        if (options.removal.timestamps || options.removal.all_supported_metadata) {
            add_limitation(report, "Selected timestamp removal takes precedence over PNG modification-time correction.");
        } else if (!report.correction_applied) {
            add_limitation(report, "No retained PNG tIME chunk was available to correct.");
        }
    }
    return report;
}

std::string_view to_string(AuditedImageMetadataFormat format) noexcept {
    switch (format) {
    case AuditedImageMetadataFormat::jpeg: return "jpeg";
    case AuditedImageMetadataFormat::png: return "png";
    case AuditedImageMetadataFormat::webp: return "webp";
    case AuditedImageMetadataFormat::tiff: return "tiff";
    }
    return "unknown";
}

std::string_view to_string(ImageMetadataField field) noexcept {
    switch (field) {
    case ImageMetadataField::gps_coordinates: return "gps_coordinates";
    case ImageMetadataField::camera_serial_number: return "camera_serial_number";
    case ImageMetadataField::device_identifier: return "device_identifier";
    case ImageMetadataField::capture_timestamp: return "capture_timestamp";
    case ImageMetadataField::modification_timestamp: return "modification_timestamp";
    case ImageMetadataField::editing_software: return "editing_software";
    case ImageMetadataField::embedded_thumbnail: return "embedded_thumbnail";
    case ImageMetadataField::comments_and_authorship: return "comments_and_authorship";
    case ImageMetadataField::png_modification_time: return "png_modification_time";
    case ImageMetadataField::opaque_metadata: return "opaque_metadata";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
