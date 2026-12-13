// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

inline constexpr std::uint32_t kArchiveWorkerProtocolVersion = 1U;
// The selected archive is a local file read once into a bounded buffer before listing.
inline constexpr std::size_t kArchiveWorkerMaximumArchivePathBytes = 32'768U;
inline constexpr std::size_t kArchiveWorkerMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kArchiveWorkerMaximumEntries = 100'000U;
inline constexpr std::size_t kArchiveWorkerMaximumEntryPathBytes = 4'096U;
inline constexpr std::uint64_t kArchiveWorkerMaximumEntryBytes = 1ULL << 30U;
inline constexpr std::uint64_t kArchiveWorkerMaximumTotalBytes = 2ULL << 30U;
inline constexpr std::size_t kArchiveWorkerMaximumFormatNameBytes = 256U;
// The framed JSON envelope is limited to 1 MiB; the listing keeps headroom for that envelope.
inline constexpr std::size_t kArchiveWorkerMaximumReportBytes = 768U << 10U;

enum class ArchiveWorkerEntryKind { regular_file, directory, symbolic_link, hard_link };

struct ArchiveWorkerEntry {
    // Canonical forward-slash relative member path. Absolute, traversal, drive, and reserved
    // names are never represented here.
    std::string path;
    ArchiveWorkerEntryKind kind{ArchiveWorkerEntryKind::regular_file};
    std::uint64_t declared_size{};
};

struct ArchiveWorkerListing {
    // Name reported by the installed libarchive engine, such as ZIP or POSIX ustar.
    std::string format_name;
    std::vector<ArchiveWorkerEntry> entries;
    std::uint64_t total_declared_bytes{};
};

namespace detail {

// Strict UTF-8 validation: rejects overlong forms, surrogate code points, and values above
// U+10FFFF so that an archive member name can be embedded in JSON safely.
[[nodiscard]] inline bool archive_path_valid_utf8(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t width = 0U;
        if (lead <= 0x7FU) {
            width = 1U;
        } else if ((lead & 0xE0U) == 0xC0U) {
            if (lead < 0xC2U) return false;
            width = 2U;
        } else if ((lead & 0xF0U) == 0xE0U) {
            width = 3U;
        } else if ((lead & 0xF8U) == 0xF0U) {
            if (lead > 0xF4U) return false;
            width = 4U;
        } else {
            return false;
        }
        if (width > text.size() - index) return false;
        std::uint32_t code_point = width == 1U ? lead : (lead & ((1U << (7U - width)) - 1U));
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U) return false;
            code_point = (code_point << 6U) | (continuation & 0x3FU);
        }
        if ((width == 2U && code_point < 0x80U) || (width == 3U && code_point < 0x800U) ||
            (width == 4U && code_point < 0x10000U) || (code_point >= 0xD800U && code_point <= 0xDFFFU) ||
            code_point > 0x10FFFFU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] inline bool archive_path_reserved_windows_name(std::string_view segment) noexcept {
    const auto dot = segment.find('.');
    const auto base = segment.substr(0U, dot);
    std::array<char, 8U> lowered{};
    if (base.empty() || base.size() >= lowered.size()) return false;
    for (std::size_t index = 0U; index < base.size(); ++index) {
        const auto byte = static_cast<unsigned char>(base[index]);
        lowered[index] = static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte);
    }
    const std::string_view name{lowered.data(), base.size()};
    if (name == "con" || name == "prn" || name == "aux" || name == "nul") return true;
    return name.size() == 4U && (name.starts_with("com") || name.starts_with("lpt")) && name[3] >= '1' &&
           name[3] <= '9';
}

} // namespace detail

// Returns the canonical forward-slash relative member path, or nullopt when the stored path is
// empty, over-long, not UTF-8, absolute, drive-qualified, contains a traversal or empty segment, a
// stream/drive colon, a control byte, a trailing dot or space, or a reserved Windows device name.
// Listing never follows or extracts an entry, so link kinds remain representable.
[[nodiscard]] inline std::optional<std::string> normalized_archive_entry_path(std::string_view stored_path) {
    if (stored_path.empty() || stored_path.size() > kArchiveWorkerMaximumEntryPathBytes ||
        !detail::archive_path_valid_utf8(stored_path)) {
        return std::nullopt;
    }
    std::string value{stored_path};
    std::replace(value.begin(), value.end(), '\\', '/');
    while (!value.empty() && value.back() == '/') value.pop_back();
    if (value.empty() || value.front() == '/' || (value.size() >= 2U && value[1] == ':')) {
        return std::nullopt;
    }
    std::size_t start = 0U;
    while (start <= value.size()) {
        const auto end = value.find('/', start);
        const auto length = end == std::string::npos ? value.size() - start : end - start;
        const std::string_view segment{value.data() + start, length};
        if (segment.empty() || segment == "." || segment == ".." || segment.back() == '.' ||
            segment.back() == ' ' || segment.find(':') != std::string_view::npos ||
            detail::archive_path_reserved_windows_name(segment)) {
            return std::nullopt;
        }
        for (const char character : segment) {
            const auto byte = static_cast<unsigned char>(character);
            if (byte < 0x20U || byte == 0x7FU) return std::nullopt;
        }
        if (end == std::string::npos) break;
        start = end + 1U;
    }
    return value;
}

[[nodiscard]] inline std::string_view to_string(ArchiveWorkerEntryKind kind) noexcept {
    switch (kind) {
    case ArchiveWorkerEntryKind::regular_file: return "regular_file";
    case ArchiveWorkerEntryKind::directory: return "directory";
    case ArchiveWorkerEntryKind::symbolic_link: return "symbolic_link";
    case ArchiveWorkerEntryKind::hard_link: return "hard_link";
    }
    return "regular_file";
}

[[nodiscard]] inline OperationResult<ArchiveWorkerEntryKind> archive_entry_kind_from_string(std::string_view value) {
    if (value == "regular_file") return ArchiveWorkerEntryKind::regular_file;
    if (value == "directory") return ArchiveWorkerEntryKind::directory;
    if (value == "symbolic_link") return ArchiveWorkerEntryKind::symbolic_link;
    if (value == "hard_link") return ArchiveWorkerEntryKind::hard_link;
    return OperationError{OperationErrorCode::invalid_input, "Archive worker entry kind is unsupported."};
}

// Decodes and validates one bounded listing response. Every member path must already be canonical
// and safe, entry count and per-entry and total declared sizes must stay within the hard caps, and
// the reported aggregate must equal the sum of the listed entries.
[[nodiscard]] OperationResult<ArchiveWorkerListing> decode_archive_worker_listing(std::string_view payload_json);

} // namespace nudglet::workers
