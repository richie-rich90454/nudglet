// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/exif_timestamp_corrector.h"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumJpegMarkers = 65'536U;
constexpr std::size_t kMaximumContainerChunks = 65'536U;
constexpr std::size_t kMaximumTiffDirectories = 64U;
constexpr std::size_t kMaximumTiffEntries = 8'192U;
constexpr std::size_t kCancellationStride = 64U << 10U;
constexpr std::int64_t kSecondsPerDay = 86'400;
constexpr std::int64_t kSecondsPerMinute = 60;

[[nodiscard]] constexpr std::array<std::uint32_t, 256U> make_png_crc_table() noexcept {
    std::array<std::uint32_t, 256U> table{};
    for (std::size_t value = 0U; value < table.size(); ++value) {
        auto remainder = static_cast<std::uint32_t>(value);
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            const auto mask = static_cast<std::uint32_t>(0U - (remainder & 1U));
            remainder = (remainder >> 1U) ^ (0xEDB88320U & mask);
        }
        table[value] = remainder;
    }
    return table;
}

constexpr auto kPngCrcTable = make_png_crc_table();

enum class DirectoryRole { primary, exif, other };

struct TiffEntry {
    std::uint16_t tag{};
    std::uint16_t type{};
    std::uint32_t count{};
    std::size_t entry_offset{};
    std::size_t value_offset{};
    std::size_t value_bytes{};
    DirectoryRole role{DirectoryRole::other};
};

struct ByteRange {
    std::size_t begin{};
    std::size_t end{};
};

enum class ImageContainer { jpeg, tiff, png, webp };

struct PngChecksum {
    std::size_t checksum_offset{};
    std::size_t data_offset{};
    std::size_t data_length{};
};

struct RawTimestamp {
    std::string_view field;
    std::uint16_t tag{};
    std::uint16_t offset_tag{};
    std::size_t entry_index{};
    std::optional<std::size_t> offset_entry_index;
    std::size_t timestamp_offset{};
    std::string timestamp;
    std::optional<std::size_t> offset_offset;
    std::optional<std::string> offset;
};

struct ParsedImage {
    ImageContainer container{ImageContainer::jpeg};
    std::vector<RawTimestamp> timestamps;
    std::vector<PngChecksum> png_checksums;
};

struct QueuedDirectory {
    std::uint32_t offset{};
    DirectoryRole role{DirectoryRole::other};
};

struct TiffState {
    std::span<const std::byte> bytes;
    std::size_t base{};
    std::size_t length{};
    bool little_endian{};
    std::stop_token cancellation;
    std::vector<QueuedDirectory> queued;
    std::vector<std::uint32_t> visited_offsets;
    std::vector<ByteRange> structures;
    std::vector<TiffEntry> entries;
    std::vector<std::size_t> primary_datetime;
    std::vector<std::size_t> exif_original;
    std::vector<std::size_t> exif_digitized;
    std::vector<std::size_t> exif_offset;
    std::vector<std::size_t> exif_offset_original;
    std::vector<std::size_t> exif_offset_digitized;
};

[[nodiscard]] bool parse_offset(std::string_view value, int& minutes) noexcept;

[[nodiscard]] std::uint8_t u8(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] bool range_fits(std::size_t total, std::size_t offset, std::size_t count) noexcept {
    return offset <= total && count <= total - offset;
}

[[nodiscard]] std::uint16_t read_u16(std::span<const std::byte> bytes, std::size_t offset,
                                     bool little_endian) noexcept {
    const auto first = u8(bytes, offset);
    const auto second = u8(bytes, offset + 1U);
    return little_endian ? static_cast<std::uint16_t>(first | (static_cast<std::uint16_t>(second) << 8U))
                         : static_cast<std::uint16_t>((static_cast<std::uint16_t>(first) << 8U) | second);
}

[[nodiscard]] std::uint32_t read_u32(std::span<const std::byte> bytes, std::size_t offset,
                                     bool little_endian) noexcept {
    const auto a = static_cast<std::uint32_t>(u8(bytes, offset));
    const auto b = static_cast<std::uint32_t>(u8(bytes, offset + 1U));
    const auto c = static_cast<std::uint32_t>(u8(bytes, offset + 2U));
    const auto d = static_cast<std::uint32_t>(u8(bytes, offset + 3U));
    return little_endian ? (a | (b << 8U) | (c << 16U) | (d << 24U))
                         : ((a << 24U) | (b << 16U) | (c << 8U) | d);
}

void write_u32_be(std::span<std::byte> bytes, std::size_t offset, std::uint32_t value) noexcept {
    bytes[offset] = static_cast<std::byte>((value >> 24U) & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>(value & 0xFFU);
}

[[nodiscard]] bool bytes_equal(std::span<const std::byte> bytes, std::size_t offset,
                               std::string_view value) noexcept {
    if (!range_fits(bytes.size(), offset, value.size())) return false;
    for (std::size_t i = 0U; i < value.size(); ++i) {
        if (u8(bytes, offset + i) != static_cast<std::uint8_t>(value[i])) return false;
    }
    return true;
}

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::optional<std::size_t> tiff_type_size(std::uint16_t type) noexcept {
    constexpr std::array<std::uint8_t, 14U> sizes{0U, 1U, 1U, 2U, 4U, 8U, 1U,
                                                  1U, 2U, 4U, 8U, 4U, 8U, 4U};
    if (type == 0U || type >= sizes.size()) return std::nullopt;
    return sizes[type];
}

[[nodiscard]] bool add_directory(TiffState& state, std::uint32_t offset, DirectoryRole role) {
    if (offset == 0U) return true;
    if (offset < 8U || (offset & 1U) != 0U || state.queued.size() + state.visited_offsets.size() >=
                                                kMaximumTiffDirectories) {
        return false;
    }
    state.queued.push_back({offset, role});
    return true;
}

[[nodiscard]] bool scalar_pointer(const TiffState& state, const TiffEntry& entry,
                                  std::uint32_t& result) noexcept {
    if (entry.count != 1U || (entry.type != 4U && entry.type != 13U)) return false;
    result = read_u32(state.bytes, entry.entry_offset + 8U, state.little_endian);
    return true;
}

[[nodiscard]] bool parse_tiff(std::span<const std::byte> bytes, std::size_t base, std::size_t length,
                              std::stop_token cancellation, ParsedImage& parsed) {
    if (!range_fits(bytes.size(), base, length) || length < 8U) return false;
    const auto first = u8(bytes, base);
    const auto second = u8(bytes, base + 1U);
    if (!((first == 'I' && second == 'I') || (first == 'M' && second == 'M'))) return false;

    TiffState state{bytes, base, length, first == 'I', cancellation};
    if (read_u16(bytes, base + 2U, state.little_endian) != 42U) return false;
    const auto first_ifd = read_u32(bytes, base + 4U, state.little_endian);
    if (first_ifd < 8U || !add_directory(state, first_ifd, DirectoryRole::primary)) return false;
    state.structures.push_back({base, base + 8U});

    std::size_t entries_seen{};
    while (!state.queued.empty()) {
        if (cancellation.stop_requested()) return false;
        const auto directory = state.queued.back();
        state.queued.pop_back();
        if (std::find(state.visited_offsets.begin(), state.visited_offsets.end(), directory.offset) !=
            state.visited_offsets.end()) {
            // Repeated references make the directory role and target identity ambiguous.
            return false;
        }
        state.visited_offsets.push_back(directory.offset);
        const auto relative = static_cast<std::size_t>(directory.offset);
        if (!range_fits(length, relative, 2U)) return false;
        const auto absolute = base + relative;
        const auto count = static_cast<std::size_t>(read_u16(bytes, absolute, state.little_endian));
        if (count > kMaximumTiffEntries - entries_seen || count > (length - relative - 2U) / 12U) {
            return false;
        }
        entries_seen += count;
        const auto table_size = 2U + count * 12U + 4U;
        if (!range_fits(length, relative, table_size)) return false;
        state.structures.push_back({absolute, absolute + table_size});
        const auto entries_begin = absolute + 2U;

        for (std::size_t index = 0U; index < count; ++index) {
            if ((index % 256U) == 0U && cancellation.stop_requested()) return false;
            const auto entry_offset = entries_begin + index * 12U;
            const auto tag = read_u16(bytes, entry_offset, state.little_endian);
            const auto type = read_u16(bytes, entry_offset + 2U, state.little_endian);
            const auto value_count = read_u32(bytes, entry_offset + 4U, state.little_endian);
            const auto type_size = tiff_type_size(type);
            if (value_count == 0U || !type_size.has_value()) return false;
            const auto value_bytes_64 = static_cast<std::uint64_t>(*type_size) * value_count;
            if (value_bytes_64 > length) return false;
            const auto value_bytes = static_cast<std::size_t>(value_bytes_64);
            auto value_offset = entry_offset + 8U;
            if (value_bytes > 4U) {
                const auto relative_value = static_cast<std::size_t>(read_u32(bytes, entry_offset + 8U,
                                                                               state.little_endian));
                if (!range_fits(length, relative_value, value_bytes)) return false;
                value_offset = base + relative_value;
            }
            if (!range_fits(bytes.size(), value_offset, value_bytes)) return false;
            const auto entry_index = state.entries.size();
            state.entries.push_back({tag, type, value_count, entry_offset, value_offset,
                                     value_bytes, directory.role});

            if (tag == 0x8769U || tag == 0x8825U || tag == 0xA005U) {
                std::uint32_t pointer{};
                if (!scalar_pointer(state, state.entries.back(), pointer)) return false;
                const auto role = tag == 0x8769U ? DirectoryRole::exif : DirectoryRole::other;
                if (pointer != 0U && !add_directory(state, pointer, role)) return false;
            } else if (tag == 0x014AU) {
                if (type != 4U && type != 13U) return false;
                if (value_count > kMaximumTiffDirectories) return false;
                for (std::size_t pointer_index = 0U; pointer_index < value_count; ++pointer_index) {
                    const auto pointer = value_count == 1U
                                             ? read_u32(bytes, entry_offset + 8U, state.little_endian)
                                             : read_u32(bytes, value_offset + pointer_index * 4U,
                                                        state.little_endian);
                    if (pointer != 0U && !add_directory(state, pointer, DirectoryRole::other)) return false;
                }
            }

            const auto add_target = [&](std::vector<std::size_t>& list, DirectoryRole required_role) {
                if (directory.role != required_role) return false;
                list.push_back(entry_index);
                return true;
            };
            if (tag == 0x0132U && !add_target(state.primary_datetime, DirectoryRole::primary)) return false;
            if (tag == 0x9003U && !add_target(state.exif_original, DirectoryRole::exif)) return false;
            if (tag == 0x9004U && !add_target(state.exif_digitized, DirectoryRole::exif)) return false;
            if (tag == 0x9010U && !add_target(state.exif_offset, DirectoryRole::exif)) return false;
            if (tag == 0x9011U && !add_target(state.exif_offset_original, DirectoryRole::exif)) return false;
            if (tag == 0x9012U && !add_target(state.exif_offset_digitized, DirectoryRole::exif)) return false;
        }

        const auto next_ifd = read_u32(bytes, entries_begin + count * 12U, state.little_endian);
        if (next_ifd != 0U && !add_directory(state, next_ifd, DirectoryRole::other)) return false;
    }

    const auto exactly_one_or_zero = [](const std::vector<std::size_t>& list) { return list.size() <= 1U; };
    if (!exactly_one_or_zero(state.primary_datetime) || !exactly_one_or_zero(state.exif_original) ||
        !exactly_one_or_zero(state.exif_digitized) || !exactly_one_or_zero(state.exif_offset) ||
        !exactly_one_or_zero(state.exif_offset_original) ||
        !exactly_one_or_zero(state.exif_offset_digitized)) {
        return false;
    }

    const auto valid_offset_entries = [&state, bytes](const std::vector<std::size_t>& indices) {
        if (indices.empty()) return true;
        const auto& entry = state.entries[indices.front()];
        if (entry.type != 2U || entry.count != 7U || entry.value_bytes != 7U ||
            u8(bytes, entry.value_offset + 6U) != 0U) {
            return false;
        }
        int ignored{};
        const std::string_view value(reinterpret_cast<const char*>(bytes.data() + entry.value_offset), 6U);
        return parse_offset(value, ignored);
    };
    if (!valid_offset_entries(state.exif_offset) || !valid_offset_entries(state.exif_offset_original) ||
        !valid_offset_entries(state.exif_offset_digitized)) {
        return false;
    }

    struct TargetSpec {
        std::uint16_t date_tag;
        std::uint16_t offset_tag;
        std::string_view name;
        const std::vector<std::size_t>* dates;
        const std::vector<std::size_t>* offsets;
    };
    const std::array<TargetSpec, 3U> specs{{
        {0x0132U, 0x9010U, "DateTime", &state.primary_datetime, &state.exif_offset},
        {0x9003U, 0x9011U, "DateTimeOriginal", &state.exif_original, &state.exif_offset_original},
        {0x9004U, 0x9012U, "DateTimeDigitized", &state.exif_digitized, &state.exif_offset_digitized},
    }};
    for (const auto& spec : specs) {
        if (spec.dates->empty()) continue;
        const auto& date_entry = state.entries[spec.dates->front()];
        if (date_entry.type != 2U || date_entry.count != 20U || date_entry.value_bytes != 20U ||
            u8(bytes, date_entry.value_offset + 19U) != 0U) {
            return false;
        }
        RawTimestamp target;
        target.field = spec.name;
        target.tag = spec.date_tag;
        target.offset_tag = spec.offset_tag;
        target.entry_index = spec.dates->front();
        target.timestamp_offset = date_entry.value_offset;
        target.timestamp.assign(reinterpret_cast<const char*>(bytes.data() + date_entry.value_offset), 19U);

        if (!spec.offsets->empty()) {
            const auto& offset_entry = state.entries[spec.offsets->front()];
            if (offset_entry.type != 2U || offset_entry.count != 7U || offset_entry.value_bytes != 7U ||
                u8(bytes, offset_entry.value_offset + 6U) != 0U) {
                return false;
            }
            target.offset_entry_index = spec.offsets->front();
            target.offset_offset = offset_entry.value_offset;
            target.offset = std::string(reinterpret_cast<const char*>(bytes.data() + offset_entry.value_offset),
                                        6U);
        }
        parsed.timestamps.push_back(std::move(target));
    }

    // Every target must be an isolated value payload: no directory bytes and no alias with any
    // other TIFF value. Editing a shared TIFF value could silently change unrelated metadata.
    for (const auto& target : parsed.timestamps) {
        const std::array<std::tuple<std::size_t, std::size_t, std::size_t>, 2U> ranges{{
            {target.timestamp_offset, 20U, target.entry_index},
            {target.offset_offset.value_or(0U), target.offset_offset ? 7U : 0U,
             target.offset_entry_index.value_or(std::numeric_limits<std::size_t>::max())}}};
        for (const auto [begin, size, own_entry] : ranges) {
            if (size == 0U) continue;
            const auto end = begin + size;
            for (const auto& structure : state.structures) {
                if (begin < structure.end && structure.begin < end) return false;
            }
            for (std::size_t entry_index = 0U; entry_index < state.entries.size(); ++entry_index) {
                const auto& entry = state.entries[entry_index];
                if (entry.value_offset < end && begin < entry.value_offset + entry.value_bytes &&
                    entry_index != own_entry) {
                    return false;
                }
            }
        }
    }
    return true;
}

[[nodiscard]] bool is_sof_marker(std::uint8_t marker) noexcept {
    return (marker >= 0xC0U && marker <= 0xC3U) || (marker >= 0xC5U && marker <= 0xC7U) ||
           (marker >= 0xC9U && marker <= 0xCBU) || (marker >= 0xCDU && marker <= 0xCFU);
}

[[nodiscard]] bool starts_with(std::span<const std::byte> bytes, std::size_t offset,
                               std::string_view value) noexcept {
    return bytes_equal(bytes, offset, value);
}

[[nodiscard]] std::variant<ParsedImage, OperationError>
parse_jpeg(std::span<const std::byte> bytes, std::stop_token cancellation) {
    if (bytes.size() < 4U || u8(bytes, 0U) != 0xFFU || u8(bytes, 1U) != 0xD8U) {
        return error(OperationErrorCode::unsupported, "The input is not a JPEG image.");
    }
    ParsedImage parsed;
    bool found_exif{};
    bool saw_sof{};
    bool saw_sos{};
    bool saw_eoi{};
    std::size_t marker_count{};
    std::size_t cursor = 2U;

    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
        }
        if (++marker_count > kMaximumJpegMarkers || u8(bytes, cursor) != 0xFFU) {
            return error(OperationErrorCode::invalid_input, "The JPEG marker stream is malformed or exceeds parser bounds.");
        }
        while (cursor < bytes.size() && u8(bytes, cursor) == 0xFFU) ++cursor;
        if (cursor >= bytes.size()) {
            return error(OperationErrorCode::invalid_input, "The JPEG ends inside a marker.");
        }
        const auto marker = u8(bytes, cursor++);
        if (marker == 0x00U || marker == 0xD8U || (marker >= 0xD0U && marker <= 0xD7U)) {
            return error(OperationErrorCode::invalid_input, "The JPEG contains an invalid standalone marker.");
        }
        if (marker == 0xD9U) {
            saw_eoi = true;
            if (cursor != bytes.size()) {
                return error(OperationErrorCode::invalid_input, "The JPEG has trailing bytes after its end marker.");
            }
            break;
        }
        if (marker == 0x01U) continue; // TEM is standalone.
        if (!range_fits(bytes.size(), cursor, 2U)) {
            return error(OperationErrorCode::invalid_input, "The JPEG segment length is truncated.");
        }
        const auto segment_length = static_cast<std::size_t>(read_u16(bytes, cursor, false));
        if (segment_length < 2U || !range_fits(bytes.size(), cursor, segment_length)) {
            return error(OperationErrorCode::invalid_input, "The JPEG segment length is invalid.");
        }
        const auto segment_payload = cursor + 2U;
        const auto segment_payload_length = segment_length - 2U;
        const auto segment_end = cursor + segment_length;

        if (is_sof_marker(marker)) {
            if (saw_sof || segment_payload_length < 6U) {
                return error(OperationErrorCode::invalid_input, "The JPEG frame header is ambiguous or malformed.");
            }
            const auto components = u8(bytes, segment_payload + 5U);
            if (components == 0U || segment_payload_length != 6U + static_cast<std::size_t>(components) * 3U ||
                read_u16(bytes, segment_payload + 1U, false) == 0U ||
                read_u16(bytes, segment_payload + 3U, false) == 0U) {
                return error(OperationErrorCode::invalid_input, "The JPEG frame dimensions or component table are invalid.");
            }
            saw_sof = true;
        }

        if (marker == 0xE1U && segment_payload_length >= 6U &&
            starts_with(bytes, segment_payload, std::string_view{"Exif\0\0", 6U})) {
            if (found_exif) {
                return error(OperationErrorCode::invalid_input, "Multiple EXIF APP1 blocks make timestamp ownership ambiguous.");
            }
            found_exif = true;
            const auto tiff_base = segment_payload + 6U;
            const auto tiff_length = segment_payload_length - 6U;
            if (!parse_tiff(bytes, tiff_base, tiff_length, cancellation, parsed)) {
                if (cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
                }
                return error(OperationErrorCode::invalid_input,
                             "The EXIF TIFF structure, target tags, or value ownership is malformed or ambiguous.");
            }
        }

        cursor = segment_end;
        if (marker == 0xDAU) {
            if (!saw_sof || segment_payload_length < 6U) {
                return error(OperationErrorCode::invalid_input, "The JPEG scan header is malformed or precedes its frame header.");
            }
            const auto scan_components = u8(bytes, segment_payload);
            if (scan_components == 0U ||
                segment_payload_length != 4U + static_cast<std::size_t>(scan_components) * 2U) {
                return error(OperationErrorCode::invalid_input, "The JPEG scan component table is invalid.");
            }
            saw_sos = true;
            // Scan data permits FF00 stuffing and restart markers. Any other marker terminates
            // the current scan and is parsed by the outer marker loop.
            while (cursor < bytes.size()) {
                if (((cursor - segment_end) % kCancellationStride) == 0U && cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
                }
                if (u8(bytes, cursor) != 0xFFU) {
                    ++cursor;
                    continue;
                }
                const auto marker_begin = cursor;
                auto marker_cursor = cursor + 1U;
                while (marker_cursor < bytes.size() && u8(bytes, marker_cursor) == 0xFFU) ++marker_cursor;
                if (marker_cursor >= bytes.size()) {
                    return error(OperationErrorCode::invalid_input, "The JPEG ends inside entropy-coded scan data.");
                }
                const auto scan_marker = u8(bytes, marker_cursor);
                if (scan_marker == 0x00U || (scan_marker >= 0xD0U && scan_marker <= 0xD7U)) {
                    cursor = marker_cursor + 1U;
                    continue;
                }
                cursor = marker_begin;
                break;
            }
        }
    }

    if (!saw_sof || !saw_sos || !saw_eoi || cursor != bytes.size()) {
        return error(OperationErrorCode::invalid_input, "The JPEG is incomplete or lacks a frame, scan, or end marker.");
    }
    return parsed;
}

[[nodiscard]] std::optional<std::uint32_t> png_crc32(std::span<const std::byte> bytes,
                                                      std::size_t offset, std::size_t length,
                                                      std::stop_token cancellation) {
    if (!range_fits(bytes.size(), offset, length)) return std::nullopt;
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t index = 0U; index < length; ++index) {
        if ((index % kCancellationStride) == 0U && cancellation.stop_requested()) return std::nullopt;
        const auto table_index = static_cast<std::uint8_t>(crc ^ u8(bytes, offset + index));
        crc = (crc >> 8U) ^ kPngCrcTable[table_index];
    }
    return ~crc;
}

[[nodiscard]] std::variant<ParsedImage, OperationError>
parse_tiff_image(std::span<const std::byte> bytes, std::stop_token cancellation) {
    ParsedImage parsed;
    parsed.container = ImageContainer::tiff;
    if (!parse_tiff(bytes, 0U, bytes.size(), cancellation, parsed)) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
        }
        return error(OperationErrorCode::invalid_input,
                     "The TIFF directory structure, target tags, or value ownership is malformed or ambiguous.");
    }
    return parsed;
}

[[nodiscard]] std::variant<ParsedImage, OperationError>
parse_png(std::span<const std::byte> bytes, std::stop_token cancellation) {
    constexpr std::string_view signature{"\x89PNG\r\n\x1a\n", 8U};
    if (bytes.size() < signature.size() || !starts_with(bytes, 0U, signature)) {
        return error(OperationErrorCode::unsupported, "The input is not a PNG image.");
    }

    ParsedImage parsed;
    parsed.container = ImageContainer::png;
    bool saw_header{};
    bool saw_image_data{};
    bool ended_image_data{};
    bool saw_end{};
    bool saw_exif{};
    std::size_t chunks{};
    std::size_t cursor = signature.size();
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
        }
        if (++chunks > kMaximumContainerChunks || !range_fits(bytes.size(), cursor, 12U)) {
            return error(OperationErrorCode::invalid_input, "The PNG chunk stream is truncated or exceeds parser bounds.");
        }
        const auto data_length_u32 = read_u32(bytes, cursor, false);
        const auto data_length = static_cast<std::size_t>(data_length_u32);
        const auto type_offset = cursor + 4U;
        const auto data_offset = cursor + 8U;
        if (!range_fits(bytes.size(), data_offset, data_length) ||
            !range_fits(bytes.size(), data_offset + data_length, 4U)) {
            return error(OperationErrorCode::invalid_input, "A PNG chunk length extends beyond the image.");
        }
        for (std::size_t index = 0U; index < 4U; ++index) {
            const auto character = u8(bytes, type_offset + index);
            const bool letter = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
            if (!letter) return error(OperationErrorCode::invalid_input, "A PNG chunk has an invalid type code.");
        }
        if (u8(bytes, type_offset + 2U) >= 'a' && u8(bytes, type_offset + 2U) <= 'z') {
            return error(OperationErrorCode::invalid_input, "A PNG chunk uses the reserved lowercase type bit.");
        }
        const auto crc_offset = data_offset + data_length;
        const auto calculated_crc = png_crc32(bytes, type_offset, 4U + data_length, cancellation);
        if (!calculated_crc) {
            if (cancellation.stop_requested()) {
                return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
            }
            return error(OperationErrorCode::invalid_input, "A PNG chunk checksum could not be calculated.");
        }
        if (read_u32(bytes, crc_offset, false) != *calculated_crc) {
            return error(OperationErrorCode::invalid_input, "A PNG chunk checksum is invalid; no metadata was changed.");
        }
        parsed.png_checksums.push_back({crc_offset, type_offset, 4U + data_length});

        const bool is_header = bytes_equal(bytes, type_offset, "IHDR");
        const bool is_image_data = bytes_equal(bytes, type_offset, "IDAT");
        const bool is_end = bytes_equal(bytes, type_offset, "IEND");
        const bool is_exif = bytes_equal(bytes, type_offset, "eXIf");
        if (!saw_header && (!is_header || cursor != signature.size() || data_length != 13U)) {
            return error(OperationErrorCode::invalid_input, "The PNG must begin with one 13-byte IHDR chunk.");
        }
        if (is_header) {
            if (saw_header || cursor != signature.size() || data_length != 13U) {
                return error(OperationErrorCode::invalid_input, "The PNG contains a duplicate or malformed IHDR chunk.");
            }
            saw_header = true;
        } else if (!saw_header) {
            return error(OperationErrorCode::invalid_input, "The PNG is missing its IHDR chunk.");
        }
        if (is_image_data) {
            if (ended_image_data) return error(OperationErrorCode::invalid_input, "PNG IDAT chunks must be contiguous.");
            saw_image_data = true;
        } else if (saw_image_data && !is_end) {
            ended_image_data = true;
        }
        if (is_exif) {
            if (saw_exif || saw_image_data || data_length < 8U) {
                return error(OperationErrorCode::invalid_input,
                             "The PNG has duplicate, misplaced, or malformed eXIf metadata.");
            }
            saw_exif = true;
            if (!parse_tiff(bytes, data_offset, data_length, cancellation, parsed)) {
                if (cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
                }
                return error(OperationErrorCode::invalid_input,
                             "The PNG eXIf TIFF structure, target tags, or value ownership is malformed or ambiguous.");
            }
        }
        if (is_end) {
            if (data_length != 0U || !saw_image_data) {
                return error(OperationErrorCode::invalid_input, "The PNG IEND chunk is malformed or precedes image data.");
            }
            saw_end = true;
            cursor = crc_offset + 4U;
            if (cursor != bytes.size()) {
                return error(OperationErrorCode::invalid_input, "The PNG has trailing bytes after IEND.");
            }
            break;
        }
        cursor = crc_offset + 4U;
    }
    if (!saw_header || !saw_image_data || !saw_end) {
        return error(OperationErrorCode::invalid_input, "The PNG is incomplete or lacks IHDR, IDAT, or IEND.");
    }
    return parsed;
}

[[nodiscard]] std::variant<ParsedImage, OperationError>
parse_webp(std::span<const std::byte> bytes, std::stop_token cancellation) {
    if (bytes.size() < 12U || !bytes_equal(bytes, 0U, "RIFF") || !bytes_equal(bytes, 8U, "WEBP")) {
        return error(OperationErrorCode::unsupported, "The input is not a WebP image.");
    }
    const auto riff_size = static_cast<std::size_t>(read_u32(bytes, 4U, true));
    if (riff_size != bytes.size() - 8U) {
        return error(OperationErrorCode::invalid_input, "The WebP RIFF length does not match the input size.");
    }
    ParsedImage parsed;
    parsed.container = ImageContainer::webp;
    bool saw_exif{};
    bool saw_image{};
    bool saw_extended_header{};
    std::uint8_t extended_features{};
    std::size_t chunks{};
    std::size_t cursor = 12U;
    while (cursor < bytes.size()) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
        }
        if (++chunks > kMaximumContainerChunks || !range_fits(bytes.size(), cursor, 8U)) {
            return error(OperationErrorCode::invalid_input, "The WebP chunk stream is truncated or exceeds parser bounds.");
        }
        const auto data_length = static_cast<std::size_t>(read_u32(bytes, cursor + 4U, true));
        const auto data_offset = cursor + 8U;
        const auto padded_length = data_length + (data_length & 1U);
        if (!range_fits(bytes.size(), data_offset, padded_length)) {
            return error(OperationErrorCode::invalid_input, "A WebP chunk extends beyond the RIFF container.");
        }
        const auto chunk = std::span<const std::byte>{bytes.data() + cursor, 4U};
        if (bytes_equal(chunk, 0U, "VP8X")) {
            if (saw_extended_header || chunks != 1U || data_length != 10U ||
                (u8(bytes, data_offset) & 0xC1U) != 0U || u8(bytes, data_offset + 1U) != 0U ||
                u8(bytes, data_offset + 2U) != 0U) {
                return error(OperationErrorCode::invalid_input,
                             "The WebP extended header is misplaced, duplicated, or malformed.");
            }
            saw_extended_header = true;
            extended_features = u8(bytes, data_offset);
        }
        const auto image_chunk = bytes_equal(chunk, 0U, "VP8 ") || bytes_equal(chunk, 0U, "VP8L") ||
                                 bytes_equal(chunk, 0U, "ANMF");
        saw_image = saw_image || image_chunk;
        if (bytes_equal(chunk, 0U, "EXIF")) {
            if (saw_exif || !saw_image || data_length < 8U) {
                return error(OperationErrorCode::invalid_input,
                             "The WebP has duplicate, misplaced, or malformed EXIF chunks.");
            }
            saw_exif = true;
            auto tiff_offset = data_offset;
            auto tiff_length = data_length;
            if (starts_with(bytes, data_offset, std::string_view{"Exif\0\0", 6U})) {
                tiff_offset += 6U;
                tiff_length -= 6U;
            }
            if (tiff_length < 8U || !parse_tiff(bytes, tiff_offset, tiff_length, cancellation, parsed)) {
                if (cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "EXIF timestamp correction was cancelled.");
                }
                return error(OperationErrorCode::invalid_input,
                             "The WebP EXIF TIFF structure, target tags, or value ownership is malformed or ambiguous.");
            }
        }
        cursor = data_offset + padded_length;
    }
    if (cursor != bytes.size() || !saw_image || (saw_exif && (!saw_extended_header || (extended_features & 0x08U) == 0U)) ||
        (saw_extended_header && (extended_features & 0x08U) != 0U && !saw_exif)) {
        return error(OperationErrorCode::invalid_input, "The WebP RIFF container is incomplete or lacks image data.");
    }
    return parsed;
}

[[nodiscard]] std::variant<ParsedImage, OperationError>
parse_image(std::span<const std::byte> bytes, std::stop_token cancellation) {
    if (bytes.size() >= 2U && u8(bytes, 0U) == 0xFFU && u8(bytes, 1U) == 0xD8U) {
        return parse_jpeg(bytes, cancellation);
    }
    constexpr std::string_view png_signature{"\x89PNG\r\n\x1a\n", 8U};
    if (bytes.size() >= png_signature.size() && starts_with(bytes, 0U, png_signature)) {
        return parse_png(bytes, cancellation);
    }
    if (bytes.size() >= 12U && bytes_equal(bytes, 0U, "RIFF") && bytes_equal(bytes, 8U, "WEBP")) {
        return parse_webp(bytes, cancellation);
    }
    if (bytes.size() >= 2U && ((u8(bytes, 0U) == 'I' && u8(bytes, 1U) == 'I') ||
                              (u8(bytes, 0U) == 'M' && u8(bytes, 1U) == 'M'))) {
        return parse_tiff_image(bytes, cancellation);
    }
    return error(OperationErrorCode::unsupported,
                 "The image format is unsupported; EXIF correction supports JPEG, TIFF, PNG eXIf, and WebP EXIF.");
}

[[nodiscard]] bool update_png_checksums(std::span<std::byte> bytes, const ParsedImage& parsed,
                                        std::stop_token cancellation,
                                        std::vector<ByteRange>& changed_ranges) {
    if (parsed.container != ImageContainer::png) return true;
    for (const auto& checksum : parsed.png_checksums) {
        if (cancellation.stop_requested()) return false;
        const auto calculated = png_crc32(bytes, checksum.data_offset, checksum.data_length, cancellation);
        if (!calculated) return false;
        if (read_u32(bytes, checksum.checksum_offset, false) != *calculated) {
            write_u32_be(bytes, checksum.checksum_offset, *calculated);
            changed_ranges.push_back({checksum.checksum_offset, checksum.checksum_offset + 4U});
        }
    }
    return true;
}

[[nodiscard]] std::string_view container_name(ImageContainer container) noexcept {
    switch (container) {
    case ImageContainer::jpeg: return "JPEG";
    case ImageContainer::tiff: return "TIFF";
    case ImageContainer::png: return "PNG";
    case ImageContainer::webp: return "WebP";
    }
    return "image";
}

[[nodiscard]] ExifTimestampImageFormat public_format(ImageContainer container) noexcept {
    switch (container) {
    case ImageContainer::jpeg: return ExifTimestampImageFormat::jpeg;
    case ImageContainer::tiff: return ExifTimestampImageFormat::tiff;
    case ImageContainer::png: return ExifTimestampImageFormat::png;
    case ImageContainer::webp: return ExifTimestampImageFormat::webp;
    }
    return ExifTimestampImageFormat::unknown;
}

[[nodiscard]] bool parse_datetime(std::string_view value, std::int64_t& seconds) noexcept {
    if (value.size() != 19U || value[4U] != ':' || value[7U] != ':' || value[10U] != ' ' ||
        value[13U] != ':' || value[16U] != ':') {
        return false;
    }
    const auto number = [&value](std::size_t offset, std::size_t count, int& result) {
        result = 0;
        for (std::size_t index = 0U; index < count; ++index) {
            const auto character = value[offset + index];
            if (character < '0' || character > '9') return false;
            result = result * 10 + (character - '0');
        }
        return true;
    };
    int year{}, month{}, day{}, hour{}, minute{}, second{};
    if (!number(0U, 4U, year) || !number(5U, 2U, month) || !number(8U, 2U, day) ||
        !number(11U, 2U, hour) || !number(14U, 2U, minute) || !number(17U, 2U, second) ||
        year < 1 || hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    const std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)},
                                          std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok()) return false;
    const auto day_count = std::chrono::sys_days{ymd}.time_since_epoch().count();
    seconds = static_cast<std::int64_t>(day_count) * kSecondsPerDay +
              static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + second;
    return true;
}

[[nodiscard]] bool format_datetime(std::int64_t seconds, std::string& value) {
    using namespace std::chrono;
    const auto earliest = duration_cast<std::chrono::seconds>(
                              sys_days{year_month_day{year{1}, month{1}, day{1}}}.time_since_epoch())
                              .count();
    const auto latest_day = duration_cast<std::chrono::seconds>(
                                sys_days{year_month_day{year{9999}, month{12}, day{31}}}.time_since_epoch())
                                .count();
    if (seconds < earliest || seconds > latest_day + 86'399) return false;
    const auto point = sys_seconds{std::chrono::seconds{seconds}};
    const auto day_point = floor<days>(point);
    const year_month_day ymd{day_point};
    if (!ymd.ok() || int(ymd.year()) < 1 || int(ymd.year()) > 9999) return false;
    const auto within_day = point - day_point;
    const auto hours = duration_cast<std::chrono::hours>(within_day);
    const auto minutes = duration_cast<std::chrono::minutes>(within_day - hours);
    const auto secs = duration_cast<std::chrono::seconds>(within_day - hours - minutes);
    const auto two = [&value](int number) {
        value.push_back(static_cast<char>('0' + number / 10));
        value.push_back(static_cast<char>('0' + number % 10));
    };
    const auto year = int(ymd.year());
    value.clear();
    value.reserve(19U);
    value.push_back(static_cast<char>('0' + year / 1000));
    value.push_back(static_cast<char>('0' + (year / 100) % 10));
    value.push_back(static_cast<char>('0' + (year / 10) % 10));
    value.push_back(static_cast<char>('0' + year % 10));
    value.push_back(':'); two(static_cast<int>(unsigned(ymd.month())));
    value.push_back(':'); two(static_cast<int>(unsigned(ymd.day())));
    value.push_back(' '); two(static_cast<int>(hours.count()));
    value.push_back(':'); two(static_cast<int>(minutes.count()));
    value.push_back(':'); two(static_cast<int>(secs.count()));
    return value.size() == 19U;
}

[[nodiscard]] bool parse_offset(std::string_view value, int& minutes) noexcept {
    if (value.size() != 6U || (value[0U] != '+' && value[0U] != '-') || value[3U] != ':') return false;
    for (const auto index : {1U, 2U, 4U, 5U}) {
        if (value[index] < '0' || value[index] > '9') return false;
    }
    const int hours = (value[1U] - '0') * 10 + (value[2U] - '0');
    const int minute_part = (value[4U] - '0') * 10 + (value[5U] - '0');
    if (hours > 23 || minute_part > 59) return false;
    const int magnitude = hours * 60 + minute_part;
    minutes = value[0U] == '-' ? -magnitude : magnitude;
    return true;
}

[[nodiscard]] std::string format_offset(int minutes) {
    const bool negative = minutes < 0;
    const auto magnitude = static_cast<unsigned int>(negative ? -minutes : minutes);
    const auto hours = magnitude / 60U;
    const auto minute_part = magnitude % 60U;
    std::string result;
    result.reserve(6U);
    result.push_back(negative ? '-' : '+');
    result.push_back(static_cast<char>('0' + hours / 10U));
    result.push_back(static_cast<char>('0' + hours % 10U));
    result.push_back(':');
    result.push_back(static_cast<char>('0' + minute_part / 10U));
    result.push_back(static_cast<char>('0' + minute_part % 10U));
    return result;
}

[[nodiscard]] bool checked_add(std::int64_t left, std::int64_t right, std::int64_t& result) noexcept {
    if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
        (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] bool checked_days_to_seconds(std::int64_t days, std::int64_t& seconds) noexcept {
    if (days > std::numeric_limits<std::int64_t>::max() / kSecondsPerDay ||
        days < std::numeric_limits<std::int64_t>::min() / kSecondsPerDay) {
        return false;
    }
    seconds = days * kSecondsPerDay;
    return true;
}

[[nodiscard]] std::optional<std::string> sha256(std::span<const std::byte> bytes) {
    std::array<unsigned char, 32U> digest{};
    unsigned int digest_size{};
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != digest.size()) {
        return std::nullopt;
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(64U);
    for (const auto value : digest) {
        result.push_back(digits[value >> 4U]);
        result.push_back(digits[value & 0x0FU]);
    }
    return result;
}

[[nodiscard]] bool valid_sha256(std::string_view value) noexcept {
    if (value.size() != 64U) return false;
    return std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

[[nodiscard]] bool read_text(std::span<const std::byte> bytes, std::size_t offset,
                             std::size_t length, std::string_view expected) noexcept {
    return expected.size() == length && range_fits(bytes.size(), offset, length + 1U) &&
           bytes_equal(bytes, offset, expected) && u8(bytes, offset + length) == 0U;
}

[[nodiscard]] bool outside_ranges_equal(std::span<const std::byte> source,
                                        std::span<const std::byte> corrected,
                                        std::vector<ByteRange> changed_ranges) {
    if (source.size() != corrected.size()) return false;
    std::sort(changed_ranges.begin(), changed_ranges.end(), [](const auto& left, const auto& right) {
        return left.begin < right.begin;
    });
    std::size_t cursor{};
    for (const auto& range : changed_ranges) {
        if (range.begin < cursor || range.end < range.begin || range.end > source.size()) return false;
        if (!std::equal(source.begin() + static_cast<std::ptrdiff_t>(cursor),
                        source.begin() + static_cast<std::ptrdiff_t>(range.begin),
                        corrected.begin() + static_cast<std::ptrdiff_t>(cursor))) {
            return false;
        }
        cursor = range.end;
    }
    return std::equal(source.begin() + static_cast<std::ptrdiff_t>(cursor), source.end(),
                      corrected.begin() + static_cast<std::ptrdiff_t>(cursor));
}

struct ExpectedTimestamp {
    std::size_t timestamp_offset{};
    std::string timestamp;
    std::optional<std::size_t> offset_offset;
    std::optional<std::string> offset;
};

[[nodiscard]] std::optional<OperationError> correct_one(const ExifTimestampImageInput& input,
                                                         const ExifTimestampCorrectionOptions& options,
                                                         std::stop_token cancellation,
                                                         ExifTimestampImageReport& report) {
    report.id = input.id;
    report.input_bytes = input.bytes.size();
    const auto image_limit = std::min(options.maximum_image_bytes, kExifTimestampCorrectorMaximumImageBytes);
    if (input.bytes.empty() || image_limit == 0U || input.bytes.size() > image_limit) {
        report.error = "Image data is empty or exceeds the configured image bound.";
        return error(OperationErrorCode::invalid_input, report.error);
    }
    const auto source_hash = sha256(input.bytes);
    if (!source_hash) {
        report.error = "The source SHA-256 checksum could not be computed.";
        return error(OperationErrorCode::internal_error, report.error);
    }
    report.source_sha256 = *source_hash;
    if (cancellation.stop_requested()) {
        report.status = ExifTimestampImageStatus::cancelled;
        report.error = "EXIF timestamp correction was cancelled.";
        return error(OperationErrorCode::cancelled, report.error);
    }
    auto parsed_result = parse_image(input.bytes, cancellation);
    if (std::holds_alternative<OperationError>(parsed_result)) {
        const auto parse_error = std::get<OperationError>(std::move(parsed_result));
        report.status = parse_error.code == OperationErrorCode::cancelled ? ExifTimestampImageStatus::cancelled
                                                                          : ExifTimestampImageStatus::failed;
        report.error = parse_error.message;
        return parse_error;
    }
    const auto& parsed = std::get<ParsedImage>(parsed_result);
    report.format = public_format(parsed.container);
    if ((options.source_timezone_offset_minutes &&
         (*options.source_timezone_offset_minutes < -1439 || *options.source_timezone_offset_minutes > 1439)) ||
        (options.target_timezone_offset_minutes &&
         (*options.target_timezone_offset_minutes < -1439 || *options.target_timezone_offset_minutes > 1439)) ||
        options.source_daylight_saving_adjustment_minutes < -1439 ||
        options.source_daylight_saving_adjustment_minutes > 1439 ||
        options.target_daylight_saving_adjustment_minutes < -1439 ||
        options.target_daylight_saving_adjustment_minutes > 1439 ||
        (!options.target_timezone_offset_minutes && options.target_daylight_saving_adjustment_minutes != 0)) {
        report.error = "Timezone and daylight-saving offsets must be within +/-23:59.";
        return error(OperationErrorCode::invalid_input, report.error);
    }

    auto corrected = input.bytes;
    std::vector<ByteRange> changed_ranges;
    std::vector<ExpectedTimestamp> expected;
    expected.reserve(parsed.timestamps.size());
    for (const auto& timestamp : parsed.timestamps) {
        if (cancellation.stop_requested()) {
            report.status = ExifTimestampImageStatus::cancelled;
            report.error = "EXIF timestamp correction was cancelled.";
            return error(OperationErrorCode::cancelled, report.error);
        }
        std::int64_t local_seconds{};
        if (!parse_datetime(timestamp.timestamp, local_seconds)) {
            report.error = std::string(timestamp.field) + " is not a valid EXIF calendar timestamp.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        int source_base_offset{};
        if (timestamp.offset) {
            if (!parse_offset(*timestamp.offset, source_base_offset)) {
                report.error = std::string(timestamp.field) + " has a malformed associated EXIF timezone offset.";
                return error(OperationErrorCode::invalid_input, report.error);
            }
        } else if (options.source_timezone_offset_minutes) {
            source_base_offset = *options.source_timezone_offset_minutes;
        } else {
            report.error = std::string(timestamp.field) +
                           " has no EXIF timezone offset; provide an explicit source timezone to disambiguate it.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        if (options.target_timezone_offset_minutes && !timestamp.offset_offset) {
            report.error = std::string(timestamp.field) +
                           " has no corresponding EXIF OffsetTime tag to store the requested target timezone.";
            return error(OperationErrorCode::invalid_input, report.error);
        }

        const auto source_effective_64 = static_cast<std::int64_t>(source_base_offset) +
                                         options.source_daylight_saving_adjustment_minutes;
        const auto target_base_offset = options.target_timezone_offset_minutes.value_or(source_base_offset);
        const auto target_effective_64 = static_cast<std::int64_t>(target_base_offset) +
                                         (options.target_timezone_offset_minutes
                                              ? options.target_daylight_saving_adjustment_minutes
                                              : options.source_daylight_saving_adjustment_minutes);
        if (source_effective_64 < -1439 || source_effective_64 > 1439 || target_effective_64 < -1439 ||
            target_effective_64 > 1439) {
            report.error = std::string(timestamp.field) + " has an effective timezone outside +/-23:59.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        const auto source_effective = static_cast<int>(source_effective_64);
        const auto target_effective = static_cast<int>(target_effective_64);

        std::int64_t utc_seconds{};
        if (!checked_add(local_seconds, -static_cast<std::int64_t>(source_effective) * kSecondsPerMinute,
                         utc_seconds)) {
            report.error = std::string(timestamp.field) + " overflows while converting its source timezone.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        if (options.camera_clock_drift_seconds == std::numeric_limits<std::int64_t>::min()) {
            report.error = "The camera clock drift correction overflows.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        std::int64_t adjusted_utc{};
        if (!checked_add(utc_seconds, -options.camera_clock_drift_seconds, adjusted_utc) ||
            !checked_add(adjusted_utc, options.correction_seconds, adjusted_utc)) {
            report.error = std::string(timestamp.field) + " overflows while applying the clock correction.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        std::int64_t correction_days_seconds{};
        if (!checked_days_to_seconds(options.date_correction_days, correction_days_seconds) ||
            !checked_add(adjusted_utc, correction_days_seconds, adjusted_utc)) {
            report.error = std::string(timestamp.field) + " overflows while applying the date correction.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        std::int64_t target_local_seconds{};
        if (!checked_add(adjusted_utc, static_cast<std::int64_t>(target_effective) * kSecondsPerMinute,
                         target_local_seconds)) {
            report.error = std::string(timestamp.field) + " overflows while converting to the target timezone.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        std::string after_timestamp;
        if (!format_datetime(target_local_seconds, after_timestamp)) {
            report.error = std::string(timestamp.field) + " would fall outside the supported years 0001 through 9999.";
            return error(OperationErrorCode::invalid_input, report.error);
        }
        std::optional<std::string> after_offset;
        if (timestamp.offset_offset) after_offset = format_offset(target_effective);
        const bool timestamp_changed = after_timestamp != timestamp.timestamp;
        const bool offset_changed = after_offset && timestamp.offset && *after_offset != *timestamp.offset;

        expected.push_back({timestamp.timestamp_offset, after_timestamp, timestamp.offset_offset, after_offset});
        if (!timestamp_changed && !offset_changed) continue;
        ExifTimestampChangeRecord change;
        change.field = timestamp.field;
        change.timestamp_byte_offset = static_cast<std::uint64_t>(timestamp.timestamp_offset);
        change.before_timestamp = timestamp.timestamp;
        change.after_timestamp = after_timestamp;
        if (timestamp.offset_offset) {
            change.offset_byte_offset = static_cast<std::uint64_t>(*timestamp.offset_offset);
        }
        change.before_offset = timestamp.offset;
        change.after_offset = after_offset;
        change.source_offset_minutes = source_effective;
        change.target_offset_minutes = target_effective;
        report.changes.push_back(std::move(change));

        if (timestamp_changed) {
            for (std::size_t index = 0U; index < after_timestamp.size(); ++index) {
                corrected[timestamp.timestamp_offset + index] = static_cast<std::byte>(after_timestamp[index]);
            }
            corrected[timestamp.timestamp_offset + 19U] = std::byte{0};
            changed_ranges.push_back({timestamp.timestamp_offset, timestamp.timestamp_offset + 20U});
        }
        if (offset_changed && timestamp.offset_offset && after_offset) {
            for (std::size_t index = 0U; index < after_offset->size(); ++index) {
                corrected[*timestamp.offset_offset + index] = static_cast<std::byte>((*after_offset)[index]);
            }
            corrected[*timestamp.offset_offset + 6U] = std::byte{0};
            changed_ranges.push_back({*timestamp.offset_offset, *timestamp.offset_offset + 7U});
        }
    }

    if (!update_png_checksums(corrected, parsed, cancellation, changed_ranges)) {
        report.status = cancellation.stop_requested() ? ExifTimestampImageStatus::cancelled
                                                     : ExifTimestampImageStatus::failed;
        report.error = cancellation.stop_requested()
                           ? "EXIF timestamp correction was cancelled while refreshing PNG checksums."
                           : "PNG checksum refresh failed after timestamp correction.";
        report.changes.clear();
        return error(cancellation.stop_requested() ? OperationErrorCode::cancelled : OperationErrorCode::internal_error,
                     report.error);
    }

    auto verified_result = parse_image(corrected, cancellation);
    if (std::holds_alternative<OperationError>(verified_result)) {
        const auto verify_error = std::get<OperationError>(std::move(verified_result));
        report.status = verify_error.code == OperationErrorCode::cancelled ? ExifTimestampImageStatus::cancelled
                                                                           : ExifTimestampImageStatus::failed;
        report.error = "Corrected output failed complete " + std::string(container_name(parsed.container)) +
                       "/EXIF reparsing: " + verify_error.message;
        report.changes.clear();
        return error(verify_error.code, report.error);
    }
    const auto& verified = std::get<ParsedImage>(verified_result);
    if (verified.timestamps.size() != expected.size()) {
        report.error = "Corrected output changed the discovered EXIF timestamp set.";
        report.changes.clear();
        return error(OperationErrorCode::internal_error, report.error);
    }
    for (std::size_t index = 0U; index < expected.size(); ++index) {
        const auto& actual = verified.timestamps[index];
        const auto& wanted = expected[index];
        if (actual.timestamp_offset != wanted.timestamp_offset || actual.timestamp != wanted.timestamp ||
            actual.offset_offset != wanted.offset_offset || actual.offset != wanted.offset) {
            report.error = "Corrected output did not retain every requested timestamp and offset value.";
            report.changes.clear();
            return error(OperationErrorCode::internal_error, report.error);
        }
    }
    if (!outside_ranges_equal(input.bytes, corrected, changed_ranges)) {
        report.error = "Corrected output changed bytes outside the recorded timestamp and offset payloads.";
        report.changes.clear();
        return error(OperationErrorCode::internal_error, report.error);
    }
    const auto corrected_hash = sha256(corrected);
    if (!corrected_hash) {
        report.error = "The corrected output SHA-256 checksum could not be computed.";
        report.changes.clear();
        return error(OperationErrorCode::internal_error, report.error);
    }
    report.output_bytes = corrected.size();
    report.corrected_sha256 = *corrected_hash;
    report.corrected_bytes = std::move(corrected);
    report.changed_timestamp_count = report.changes.size();
    report.unrelated_bytes_preserved = true;
    report.corrected_values_verified = true;
    report.status = report.changes.empty() ? ExifTimestampImageStatus::unchanged : ExifTimestampImageStatus::corrected;
    return std::nullopt;
}

[[nodiscard]] bool valid_datetime_text(std::string_view text) noexcept {
    std::int64_t ignored{};
    return parse_datetime(text, ignored);
}

[[nodiscard]] bool output_bytes_match_report(const ExifTimestampImageReport& report,
                                             std::span<const std::byte> bytes) {
    if (report.status != ExifTimestampImageStatus::corrected || !report.unrelated_bytes_preserved ||
        !report.corrected_values_verified || report.changes.empty() || bytes.size() != report.output_bytes ||
        report.changed_timestamp_count != report.changes.size() ||
        !valid_sha256(report.source_sha256) || !valid_sha256(report.corrected_sha256)) {
        return false;
    }
    const auto digest = sha256(bytes);
    if (!digest || *digest != report.corrected_sha256) return false;
    const auto parsed_result = parse_image(bytes, {});
    if (!std::holds_alternative<ParsedImage>(parsed_result) ||
        report.format != public_format(std::get<ParsedImage>(parsed_result).container)) return false;
    const auto& parsed = std::get<ParsedImage>(parsed_result);
    std::vector<std::size_t> seen_offsets;
    for (const auto& change : report.changes) {
        const auto timestamp_offset = static_cast<std::size_t>(change.timestamp_byte_offset);
        if (!valid_datetime_text(change.before_timestamp) || !valid_datetime_text(change.after_timestamp) ||
            change.source_offset_minutes < -1439 || change.source_offset_minutes > 1439 ||
            change.target_offset_minutes < -1439 || change.target_offset_minutes > 1439 ||
            std::find(seen_offsets.begin(), seen_offsets.end(), timestamp_offset) != seen_offsets.end()) {
            return false;
        }
        seen_offsets.push_back(timestamp_offset);
        const auto target = std::find_if(parsed.timestamps.begin(), parsed.timestamps.end(),
                                         [&](const RawTimestamp& item) {
                                             return item.timestamp_offset == timestamp_offset && item.field == change.field;
                                         });
        if (target == parsed.timestamps.end() || target->timestamp != change.after_timestamp ||
            target->offset_offset.has_value() != change.offset_byte_offset.has_value() ||
            target->offset != change.after_offset ||
            (target->offset_offset && *target->offset_offset != *change.offset_byte_offset)) {
            return false;
        }
        if (change.before_offset.has_value() != change.after_offset.has_value() ||
            change.before_offset.has_value() != change.offset_byte_offset.has_value()) {
            return false;
        }
        if (change.before_offset) {
            int ignored{};
            if (!parse_offset(*change.before_offset, ignored) || !parse_offset(*change.after_offset, ignored)) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool read_file_exact(const std::filesystem::path& path, std::vector<std::byte>& bytes,
                                   std::size_t expected_size) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size != expected_size) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    bytes.resize(expected_size);
    if (expected_size != 0U) {
        input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(expected_size));
        if (!input || static_cast<std::size_t>(input.gcount()) != expected_size) return false;
    }
    char extra{};
    return !input.get(extra);
}

[[nodiscard]] bool write_temp_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    std::size_t cursor{};
    while (cursor < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - cursor, 1U << 20U));
        DWORD written{};
        if (!WriteFile(handle, bytes.data() + cursor, count, &written, nullptr) || written != count || written == 0U) {
            ok = false;
            break;
        }
        cursor += written;
    }
    if (ok) ok = FlushFileBuffers(handle) != 0;
    if (CloseHandle(handle) == 0) ok = false;
    if (!ok) (void)DeleteFileW(path.c_str());
    return ok;
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (descriptor < 0) return false;
    bool ok = true;
    std::size_t cursor{};
    while (cursor < bytes.size()) {
        const auto written = ::write(descriptor, bytes.data() + cursor, bytes.size() - cursor);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            ok = false;
            break;
        }
        cursor += static_cast<std::size_t>(written);
    }
    if (ok && ::fsync(descriptor) != 0) ok = false;
    if (::close(descriptor) != 0) ok = false;
    if (!ok) (void)::unlink(path.c_str());
    return ok;
#endif
}

[[nodiscard]] bool install_no_overwrite(const std::filesystem::path& temporary,
                                        const std::filesystem::path& destination) {
#if defined(_WIN32)
    return MoveFileW(temporary.c_str(), destination.c_str()) != 0;
#else
    if (::link(temporary.c_str(), destination.c_str()) != 0) return false;
    (void)::unlink(temporary.c_str());
    return true;
#endif
}

void remove_file_quietly(const std::filesystem::path& path) noexcept {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

} // namespace

OperationResult<ExifTimestampBatchReport>
correct_exif_timestamps_batch(const std::vector<ExifTimestampImageInput>& images,
                              const ExifTimestampCorrectionOptions& options,
                              std::stop_token cancellation) {
    if (images.empty() || images.size() > kExifTimestampCorrectorMaximumBatchItems ||
        options.maximum_image_bytes == 0U) {
        return error(OperationErrorCode::invalid_input,
                     "The batch is empty, exceeds the item bound, or has an invalid image-size bound.");
    }
    std::size_t total_bytes{};
    for (const auto& image : images) {
        if (image.bytes.size() > kExifTimestampCorrectorMaximumBatchBytes - total_bytes) {
            return error(OperationErrorCode::invalid_input, "The batch exceeds the total byte bound.");
        }
        total_bytes += image.bytes.size();
    }

    ExifTimestampBatchReport batch;
    batch.images.reserve(images.size());
    bool stopping{};
    for (const auto& input : images) {
        ExifTimestampImageReport report;
        if (stopping || cancellation.stop_requested()) {
            report.id = input.id;
            report.status = ExifTimestampImageStatus::cancelled;
            report.input_bytes = input.bytes.size();
            report.error = "EXIF timestamp correction was cancelled before this image was processed.";
            ++batch.cancelled_count;
            batch.images.push_back(std::move(report));
            stopping = true;
            continue;
        }
        const auto result = correct_one(input, options, cancellation, report);
        (void)result;
        switch (report.status) {
        case ExifTimestampImageStatus::corrected:
            ++batch.corrected_count;
            break;
        case ExifTimestampImageStatus::unchanged:
            ++batch.unchanged_count;
            break;
        case ExifTimestampImageStatus::failed:
            ++batch.failed_count;
            break;
        case ExifTimestampImageStatus::cancelled:
            ++batch.cancelled_count;
            stopping = true;
            break;
        }
        batch.images.push_back(std::move(report));
    }
    return batch;
}

OperationResult<std::vector<std::byte>>
reverse_exif_timestamp_changes(const ExifTimestampImageReport& report,
                               const std::vector<std::byte>& corrected_bytes) {
    if (!output_bytes_match_report(report, corrected_bytes) || report.changed_timestamp_count != report.changes.size() ||
        report.input_bytes != corrected_bytes.size()) {
        return error(OperationErrorCode::invalid_input,
                     "The corrected bytes do not match a complete, reversible timestamp-correction report.");
    }
    auto restored = corrected_bytes;
    std::vector<ByteRange> ranges;
    ranges.reserve(report.changes.size() * 2U);
    const auto parsed_result = parse_image(corrected_bytes, {});
    if (!std::holds_alternative<ParsedImage>(parsed_result)) {
        return error(OperationErrorCode::invalid_input,
                     "The corrected image container can no longer be parsed for safe timestamp undo.");
    }
    const auto& parsed = std::get<ParsedImage>(parsed_result);
    for (const auto& change : report.changes) {
        const auto timestamp_offset = static_cast<std::size_t>(change.timestamp_byte_offset);
        if (!valid_datetime_text(change.before_timestamp) || !valid_datetime_text(change.after_timestamp) ||
            !read_text(corrected_bytes, timestamp_offset, 19U, change.after_timestamp)) {
            return error(OperationErrorCode::invalid_input, "A recorded timestamp value no longer matches the corrected image.");
        }
        if (!range_fits(restored.size(), timestamp_offset, 20U)) {
            return error(OperationErrorCode::invalid_input, "A recorded timestamp offset is outside the corrected image.");
        }
        for (std::size_t index = 0U; index < change.before_timestamp.size(); ++index) {
            restored[timestamp_offset + index] = static_cast<std::byte>(change.before_timestamp[index]);
        }
        restored[timestamp_offset + 19U] = std::byte{0};
        ranges.push_back({timestamp_offset, timestamp_offset + 20U});

        if (change.offset_byte_offset.has_value() != change.before_offset.has_value() ||
            change.offset_byte_offset.has_value() != change.after_offset.has_value()) {
            return error(OperationErrorCode::invalid_input, "A recorded timezone-offset change is incomplete.");
        }
        if (change.offset_byte_offset) {
            const auto offset = static_cast<std::size_t>(*change.offset_byte_offset);
            int ignored{};
            if (!parse_offset(*change.before_offset, ignored) || !parse_offset(*change.after_offset, ignored) ||
                !read_text(corrected_bytes, offset, 6U, *change.after_offset) ||
                !range_fits(restored.size(), offset, 7U)) {
                return error(OperationErrorCode::invalid_input, "A recorded timezone offset no longer matches the corrected image.");
            }
            for (std::size_t index = 0U; index < change.before_offset->size(); ++index) {
                restored[offset + index] = static_cast<std::byte>((*change.before_offset)[index]);
            }
            restored[offset + 6U] = std::byte{0};
            ranges.push_back({offset, offset + 7U});
        }
    }
    if (!update_png_checksums(restored, parsed, {}, ranges)) {
        return error(OperationErrorCode::internal_error, "PNG checksums could not be restored during timestamp undo.");
    }
    if (!outside_ranges_equal(corrected_bytes, restored, ranges)) {
        return error(OperationErrorCode::invalid_input, "Undo would change bytes outside recorded timestamp and offset payloads.");
    }
    const auto restored_hash = sha256(restored);
    if (!restored_hash || *restored_hash != report.source_sha256) {
        return error(OperationErrorCode::invalid_input,
                     "Undo did not reproduce the recorded source SHA-256 checksum.");
    }
    return restored;
}

OperationResult<bool>
write_exif_timestamp_output_no_overwrite(const ExifTimestampImageReport& report,
                                         const std::filesystem::path& destination) {
    if (destination.empty() || !output_bytes_match_report(report, report.corrected_bytes) ||
        report.corrected_bytes.size() > kExifTimestampCorrectorMaximumImageBytes) {
        return error(OperationErrorCode::invalid_input,
                     "The output destination or verified corrected-image report is invalid.");
    }

    static std::atomic_uint64_t sequence{};
#if defined(_WIN32)
    const auto process_id = static_cast<unsigned long long>(GetCurrentProcessId());
#else
    const auto process_id = static_cast<unsigned long long>(::getpid());
#endif
    const auto parent = destination.has_parent_path() ? destination.parent_path() : std::filesystem::current_path();
    std::filesystem::path temporary;
    bool created{};
    for (unsigned int attempt = 0U; attempt < 64U; ++attempt) {
        temporary = parent / (".nudglet-exif-" + std::to_string(process_id) + "-" +
                              std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) + ".tmp");
        if (write_temp_file(temporary, report.corrected_bytes)) {
            created = true;
            break;
        }
        std::error_code ec;
        if (!std::filesystem::exists(temporary, ec) || ec) break;
    }
    if (!created) {
        return error(OperationErrorCode::io_error, "A private no-overwrite temporary file could not be created and flushed.");
    }

    std::vector<std::byte> temporary_readback;
    const auto expected_hash = sha256(report.corrected_bytes);
    if (!read_file_exact(temporary, temporary_readback, report.corrected_bytes.size()) ||
        temporary_readback != report.corrected_bytes || !expected_hash || sha256(temporary_readback) != expected_hash) {
        remove_file_quietly(temporary);
        return error(OperationErrorCode::io_error, "The temporary output failed exact-byte and SHA-256 read-back verification.");
    }
    if (!install_no_overwrite(temporary, destination)) {
        remove_file_quietly(temporary);
        return error(OperationErrorCode::io_error,
                     "The corrected image could not be installed without replacing an existing path.");
    }
    std::vector<std::byte> output_readback;
    if (!read_file_exact(destination, output_readback, report.corrected_bytes.size()) ||
        output_readback != report.corrected_bytes || sha256(output_readback) != expected_hash) {
        return error(OperationErrorCode::io_error,
                     "The created destination failed exact-byte and SHA-256 read-back verification; it was left in place for review.");
    }
    return true;
}

std::string_view to_string(ExifTimestampImageStatus status) noexcept {
    switch (status) {
    case ExifTimestampImageStatus::corrected: return "corrected";
    case ExifTimestampImageStatus::unchanged: return "unchanged";
    case ExifTimestampImageStatus::failed: return "failed";
    case ExifTimestampImageStatus::cancelled: return "cancelled";
    }
    return "unknown";
}

std::string_view to_string(ExifTimestampImageFormat format) noexcept {
    switch (format) {
    case ExifTimestampImageFormat::jpeg: return "jpeg";
    case ExifTimestampImageFormat::tiff: return "tiff";
    case ExifTimestampImageFormat::png: return "png";
    case ExifTimestampImageFormat::webp: return "webp";
    case ExifTimestampImageFormat::unknown: return "unknown";
    }
    return "unknown";
}

std::string_view file_extension(ExifTimestampImageFormat format) noexcept {
    switch (format) {
    case ExifTimestampImageFormat::jpeg: return ".jpg";
    case ExifTimestampImageFormat::tiff: return ".tiff";
    case ExifTimestampImageFormat::png: return ".png";
    case ExifTimestampImageFormat::webp: return ".webp";
    case ExifTimestampImageFormat::unknown: return ".bin";
    }
    return ".bin";
}

} // namespace nudglet::diagnostics
