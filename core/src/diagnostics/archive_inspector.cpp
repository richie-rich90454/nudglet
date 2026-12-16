// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/archive_inspector.h"
#include "nudglet/diagnostics/filename_portability_resolver.h"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kReadBufferBytes = 64U << 10U;
constexpr std::size_t kCancellationInterval = 1U << 16U;

using ArchiveReader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;
using ArchiveWriter = std::unique_ptr<struct archive, decltype(&archive_write_free)>;
using ArchiveEntry = std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)>;

struct NormalizedPath {
    std::string value;
    bool safe{};
};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= static_cast<unsigned char>('A') && value <= static_cast<unsigned char>('Z')
               ? static_cast<unsigned char>(value + static_cast<unsigned char>('a' - 'A'))
               : value;
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        unsigned char second_min = 0x80U;
        unsigned char second_max = 0xbfU;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
        } else if (first == 0xe0U) {
            width = 3U;
            second_min = 0xa0U;
        } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
            width = 3U;
        } else if (first == 0xedU) {
            width = 3U;
            second_max = 0x9fU;
        } else if (first == 0xf0U) {
            width = 4U;
            second_min = 0x90U;
        } else if (first >= 0xf1U && first <= 0xf3U) {
            width = 4U;
        } else if (first == 0xf4U) {
            width = 4U;
            second_max = 0x8fU;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < second_min || second > second_max) {
            return false;
        }
        for (std::size_t offset = 2U; offset < width; ++offset) {
            if ((static_cast<unsigned char>(text[index + offset]) & 0xc0U) != 0x80U) {
                return false;
            }
        }
        index += width;
    }
    return true;
}

[[nodiscard]] bool is_reserved_windows_name(std::string_view segment) noexcept {
    const auto dot = segment.find('.');
    const auto base = segment.substr(0U, dot);
    std::array<char, 8U> lowered{};
    if (base.size() >= lowered.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < base.size(); ++index) {
        lowered[index] = static_cast<char>(ascii_lower(static_cast<unsigned char>(base[index])));
    }
    const std::string_view name{lowered.data(), base.size()};
    if (name == "con" || name == "prn" || name == "aux" || name == "nul") {
        return true;
    }
    if (name.size() == 4U && (name.starts_with("com") || name.starts_with("lpt")) && name[3] >= '1' &&
        name[3] <= '9') {
        return true;
    }
    return false;
}

[[nodiscard]] NormalizedPath normalize_archive_path(std::string_view original, bool directory) {
    NormalizedPath result;
    if (original.empty() || original.size() > kArchiveInspectorMaximumPathBytes || !valid_utf8(original)) {
        return result;
    }

    result.value.assign(original);
    std::replace(result.value.begin(), result.value.end(), '\\', '/');
    if (result.value.empty() || result.value.front() == '/' || result.value.starts_with("//")) {
        result.value.clear();
        return result;
    }

    if (directory && result.value.back() == '/') {
        result.value.pop_back();
        if (result.value.empty() || result.value.back() == '/') {
            result.value.clear();
            return result;
        }
    }
    if (result.value.empty() ||
        (result.value.size() >= 2U &&
         ((result.value[0] >= 'A' && result.value[0] <= 'Z') ||
          (result.value[0] >= 'a' && result.value[0] <= 'z')) &&
         result.value[1] == ':')) {
        result.value.clear();
        return result;
    }

    std::size_t start = 0U;
    while (start <= result.value.size()) {
        const auto end = result.value.find('/', start);
        const auto length = end == std::string::npos ? result.value.size() - start : end - start;
        const std::string_view segment{result.value.data() + start, length};
        if (segment.empty() || segment == "." || segment == ".." || segment.back() == '.' || segment.back() == ' ' ||
            segment.find(':') != std::string_view::npos || is_reserved_windows_name(segment)) {
            result.value.clear();
            return result;
        }
        for (const char character : segment) {
            const auto byte = static_cast<unsigned char>(character);
            if (byte < 0x20U || byte == 0x7fU) {
                result.value.clear();
                return result;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
        if (start == result.value.size() && directory) {
            break;
        }
    }
    result.safe = true;
    return result;
}

[[nodiscard]] OperationResult<std::string> portable_collision_key(std::string_view path) {
    std::string result;
    result.reserve(path.size());
    std::size_t start = 0U;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        const auto length = end == std::string_view::npos ? path.size() - start : end - start;
        const auto segment = path.substr(start, length);
        const auto keys = filename_collision_keys(segment, DriveTarget::windows);
        if (const auto* error = std::get_if<OperationError>(&keys)) {
            return *error;
        }
        if (!result.empty()) {
            result.push_back('/');
        }
        result.append(std::get<FilenameCollisionKeys>(keys).target_comparison_key);
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1U;
    }
    return result;
}

[[nodiscard]] bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] ArchiveEntryKind entry_kind(struct archive_entry* entry) noexcept {
    if (archive_entry_hardlink(entry) != nullptr) {
        return ArchiveEntryKind::hard_link;
    }
    switch (archive_entry_filetype(entry)) {
    case AE_IFREG:
        return ArchiveEntryKind::regular_file;
    case AE_IFDIR:
        return ArchiveEntryKind::directory;
    case AE_IFLNK:
        return ArchiveEntryKind::symbolic_link;
    case AE_IFCHR:
    case AE_IFBLK:
    case AE_IFIFO:
    case AE_IFSOCK:
        return ArchiveEntryKind::special;
    default:
        return ArchiveEntryKind::unknown;
    }
}

[[nodiscard]] bool path_is_extractable_kind(ArchiveEntryKind kind) noexcept {
    return kind == ArchiveEntryKind::regular_file || kind == ArchiveEntryKind::directory;
}

[[nodiscard]] OperationResult<ArchiveReader> open_reader(std::span<const std::byte> bytes) {
    ArchiveReader reader{archive_read_new(), &archive_read_free};
    if (!reader) {
        return failure(OperationErrorCode::internal_error, "The archive reader could not be initialized.");
    }
    if (archive_read_support_filter_all(reader.get()) != ARCHIVE_OK ||
        archive_read_support_format_all(reader.get()) != ARCHIVE_OK) {
        return failure(OperationErrorCode::unsupported,
                       "The installed archive engine could not enable its supported formats and filters.");
    }
    if (archive_read_open_memory(reader.get(), bytes.data(), bytes.size()) != ARCHIVE_OK) {
        return failure(OperationErrorCode::invalid_input, "The input could not be opened as a supported archive.");
    }
    return std::move(reader);
}

[[nodiscard]] bool limits_valid(std::size_t maximum_input_bytes, std::size_t maximum_entries,
                                std::uint64_t maximum_entry_bytes, std::uint64_t maximum_expanded_bytes,
                                std::size_t maximum_report_bytes) noexcept {
    return maximum_input_bytes > 0U && maximum_input_bytes <= kArchiveInspectorMaximumInputBytes &&
           maximum_entries > 0U && maximum_entries <= kArchiveInspectorMaximumEntries &&
           maximum_entry_bytes > 0U && maximum_entry_bytes <= kArchiveInspectorMaximumEntryBytes &&
           maximum_expanded_bytes > 0U &&
           maximum_expanded_bytes <= kArchiveInspectorMaximumExpandedBytes &&
           maximum_report_bytes > 0U && maximum_report_bytes <= kArchiveInspectorMaximumReportBytes;
}

[[nodiscard]] OperationResult<bool> validate_options(std::span<const std::byte> bytes,
                                                     std::size_t maximum_input_bytes,
                                                     std::size_t maximum_entries,
                                                     std::uint64_t maximum_entry_bytes,
                                                     std::uint64_t maximum_expanded_bytes,
                                                     std::size_t maximum_report_bytes,
                                                     std::stop_token cancellation) {
    if (!limits_valid(maximum_input_bytes, maximum_entries, maximum_entry_bytes, maximum_expanded_bytes,
                      maximum_report_bytes)) {
        return failure(OperationErrorCode::invalid_input, "Archive inspector limits are invalid or exceed hard caps.");
    }
    if (bytes.empty()) {
        return failure(OperationErrorCode::invalid_input, "The archive input is empty.");
    }
    if (bytes.size() > maximum_input_bytes) {
        return failure(OperationErrorCode::invalid_input, "The archive input exceeds the configured byte limit.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
    }
    return true;
}

[[nodiscard]] OperationResult<std::string> entry_path_utf8(struct archive_entry* entry) {
    // The header contract promises the member path exactly as stored (UTF-8). The UTF-8 accessor
    // re-encodes the stored bytes through the current locale, which mangles non-ASCII names, so
    // prefer the raw name and validate it as UTF-8 ourselves.
    const char* path = archive_entry_pathname(entry);
    if (path == nullptr) {
        path = archive_entry_pathname_utf8(entry);
    }
    if (path == nullptr) {
        return failure(OperationErrorCode::invalid_input, "An archive entry has no usable path name.");
    }
    const std::string_view view{path};
    if (view.empty() || view.size() > kArchiveInspectorMaximumPathBytes || !valid_utf8(view)) {
        return failure(OperationErrorCode::invalid_input, "An archive entry path is invalid or exceeds its byte limit.");
    }
    return std::string{view};
}

[[nodiscard]] OperationResult<bool> read_and_discard_entry(struct archive* reader, std::uint64_t declared_size,
                                                           std::uint64_t& entry_bytes,
                                                           std::uint64_t maximum_entry_bytes,
                                                           bool enforce_declared_size,
                                                           std::stop_token cancellation) {
    std::array<std::byte, kReadBufferBytes> buffer{};
    std::size_t cancellation_bytes = 0U;
    while (true) {
        if (cancellation_bytes >= kCancellationInterval) {
            cancellation_bytes = 0U;
            if (cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
            }
        }
        const la_ssize_t count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count == 0) {
            break;
        }
        if (count < 0) {
            return failure(OperationErrorCode::invalid_input,
                           "An archive entry is damaged, encrypted, or uses an unavailable decoder.");
        }
        const auto amount = static_cast<std::uint64_t>(count);
        std::uint64_t next_entry = 0U;
        if (!checked_add(entry_bytes, amount, next_entry) || next_entry > maximum_entry_bytes ||
            (enforce_declared_size && next_entry > declared_size)) {
            return failure(OperationErrorCode::invalid_input,
                           "Archive expansion exceeded a configured or declared size limit.");
        }
        entry_bytes = next_entry;
        cancellation_bytes += static_cast<std::size_t>(amount);
    }
    return true;
}

[[nodiscard]] OperationResult<ArchiveInspectorReport>
inspect_archive_impl(std::span<const std::byte> archive_bytes, std::size_t maximum_input_bytes,
                     std::size_t maximum_entries, std::uint64_t maximum_entry_bytes,
                     std::uint64_t maximum_expanded_bytes, std::size_t maximum_report_bytes,
                     std::stop_token cancellation) {
    const auto valid_options = validate_options(archive_bytes, maximum_input_bytes, maximum_entries,
                                               maximum_entry_bytes, maximum_expanded_bytes,
                                               maximum_report_bytes, cancellation);
    if (std::holds_alternative<OperationError>(valid_options)) {
        return std::get<OperationError>(valid_options);
    }
    auto reader_result = open_reader(archive_bytes);
    if (std::holds_alternative<OperationError>(reader_result)) {
        return std::get<OperationError>(reader_result);
    }
    ArchiveReader reader = std::get<ArchiveReader>(std::move(reader_result));

    ArchiveInspectorReport report;
    std::uint64_t total_expanded = 0U;
    std::size_t report_bytes = sizeof(ArchiveInspectorReport);
    std::size_t entry_index = 0U;
    std::array<std::byte, kReadBufferBytes> buffer{};
    while (true) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
        }
        struct archive_entry* raw_entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &raw_entry);
        if (status == ARCHIVE_EOF) {
            break;
        }
        if (status != ARCHIVE_OK || raw_entry == nullptr) {
            return failure(OperationErrorCode::invalid_input, "The archive directory is damaged or incomplete.");
        }
        if (entry_index >= maximum_entries) {
            return failure(OperationErrorCode::invalid_input, "The archive contains too many entries.");
        }
        if (archive_format(reader.get()) == ARCHIVE_FORMAT_RAW) {
            return failure(OperationErrorCode::unsupported, "The input is not a recognized archive format.");
        }
        if (report.format_name.empty()) {
            const char* format = archive_format_name(reader.get());
            if (format == nullptr || std::string_view{format} == "raw") {
                return failure(OperationErrorCode::unsupported, "The input is not a recognized archive format.");
            }
            const std::string_view format_view{format};
            if (format_view.size() > 256U) {
                return failure(OperationErrorCode::invalid_input, "The archive engine returned invalid format metadata.");
            }
            report.format_name.assign(format_view);
            report_bytes += report.format_name.size();
        }

        auto path_result = entry_path_utf8(raw_entry);
        if (std::holds_alternative<OperationError>(path_result)) {
            return std::get<OperationError>(path_result);
        }
        auto path = std::get<std::string>(std::move(path_result));
        const ArchiveEntryKind kind = entry_kind(raw_entry);
        const auto normalized = normalize_archive_path(path, kind == ArchiveEntryKind::directory);
        const la_int64_t signed_size = archive_entry_size(raw_entry);
        if (signed_size < 0 && kind == ArchiveEntryKind::regular_file) {
            return failure(OperationErrorCode::invalid_input, "A regular archive entry has an invalid size.");
        }
        const std::uint64_t declared_size = signed_size < 0 ? 0U : static_cast<std::uint64_t>(signed_size);
        if (declared_size > maximum_entry_bytes) {
            return failure(OperationErrorCode::invalid_input, "An archive entry exceeds the configured size limit.");
        }
        std::uint64_t next_declared_total = 0U;
        if (!checked_add(report.total_declared_bytes, declared_size, next_declared_total) ||
            next_declared_total > maximum_expanded_bytes) {
            return failure(OperationErrorCode::invalid_input,
                           "The archive's declared expanded size exceeds the configured limit.");
        }
        report.total_declared_bytes = next_declared_total;

        const int encrypted_status = archive_entry_is_encrypted(raw_entry);
        const bool encrypted = encrypted_status == 1;
        ArchiveInspectorEntry item;
        item.path = std::move(path);
        item.kind = kind;
        item.declared_size = declared_size;
        item.permissions = static_cast<std::uint32_t>(archive_entry_perm(raw_entry) & 0777);
        item.modified_time_seconds = static_cast<std::int64_t>(archive_entry_mtime(raw_entry));
        item.encrypted = encrypted;
        item.safe_relative_path = normalized.safe;
        item.extractable = normalized.safe && path_is_extractable_kind(kind) && !encrypted &&
                           archive_entry_hardlink(raw_entry) == nullptr && archive_entry_symlink(raw_entry) == nullptr;

        std::uint64_t entry_bytes = 0U;
        if (encrypted) {
            item.integrity = ArchiveIntegrity::unverified_encrypted;
            report.integrity_verified = false;
            if (archive_read_data_skip(reader.get()) != ARCHIVE_OK) {
                return failure(OperationErrorCode::unsupported,
                               "An encrypted archive entry could not be skipped safely.");
            }
        } else {
            while (true) {
                if (cancellation.stop_requested()) {
                    return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
                }
                const la_ssize_t count = archive_read_data(reader.get(), buffer.data(), buffer.size());
                if (count == 0) {
                    break;
                }
                if (count < 0) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An archive entry is damaged or uses an unavailable decoder.");
                }
                const auto amount = static_cast<std::uint64_t>(count);
                std::uint64_t next_entry_bytes = 0U;
                std::uint64_t next_total_bytes = 0U;
                if (!checked_add(entry_bytes, amount, next_entry_bytes) ||
                    next_entry_bytes > maximum_entry_bytes || next_entry_bytes > declared_size ||
                    !checked_add(total_expanded, amount, next_total_bytes) ||
                    next_total_bytes > maximum_expanded_bytes) {
                    return failure(OperationErrorCode::invalid_input,
                                   "Archive expansion exceeded a configured or declared size limit.");
                }
                entry_bytes = next_entry_bytes;
                total_expanded = next_total_bytes;
            }
            if (kind == ArchiveEntryKind::regular_file && entry_bytes != declared_size) {
                return failure(OperationErrorCode::invalid_input,
                               "An archive entry's expanded data does not match its declared size.");
            }
            item.verified_size = entry_bytes;
            item.integrity = kind == ArchiveEntryKind::regular_file ? ArchiveIntegrity::verified
                                                                    : ArchiveIntegrity::not_applicable;
        }

        std::size_t next_report_bytes = 0U;
        if (item.path.size() > std::numeric_limits<std::size_t>::max() - sizeof(ArchiveInspectorEntry) ||
            report_bytes > std::numeric_limits<std::size_t>::max() - sizeof(ArchiveInspectorEntry) - item.path.size()) {
            return failure(OperationErrorCode::invalid_input, "The archive report exceeds its configured limit.");
        }
        next_report_bytes = report_bytes + sizeof(ArchiveInspectorEntry) + item.path.size();
        if (next_report_bytes > maximum_report_bytes) {
            return failure(OperationErrorCode::invalid_input, "The archive report exceeds its configured limit.");
        }
        report_bytes = next_report_bytes;
        report.entries.push_back(std::move(item));
        ++entry_index;
    }

    if (report.format_name.empty()) {
        if (archive_format(reader.get()) == ARCHIVE_FORMAT_RAW) {
            return failure(OperationErrorCode::unsupported, "The input is not a recognized archive format.");
        }
        const char* format = archive_format_name(reader.get());
        if (format == nullptr || std::string_view{format} == "raw" || std::string_view{format}.size() > 256U) {
            return failure(OperationErrorCode::unsupported, "The input is not a recognized archive format.");
        }
        report.format_name.assign(format);
    }
    if (report.entries.empty() && archive_format(reader.get()) == ARCHIVE_FORMAT_RAW) {
        return failure(OperationErrorCode::unsupported, "The input is not a recognized archive format.");
    }
    report.total_verified_bytes = total_expanded;
    return report;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return std::string{reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] OperationResult<bool> validate_extraction_paths(const ArchiveInspectorReport& report,
                                                              std::span<const std::size_t> entry_indexes,
                                                              const std::filesystem::path& root,
                                                              std::set<std::size_t>& selected,
                                                              std::set<std::string>& selected_paths) {
    if (entry_indexes.empty()) {
        return failure(OperationErrorCode::invalid_input, "Select at least one archive entry to extract.");
    }
    if (entry_indexes.size() > report.entries.size()) {
        return failure(OperationErrorCode::invalid_input, "The selected entry list contains invalid indexes.");
    }
    std::vector<std::pair<std::string, ArchiveEntryKind>> paths;
    paths.reserve(entry_indexes.size());
    for (const std::size_t index : entry_indexes) {
        if (index >= report.entries.size() || !selected.insert(index).second) {
            return failure(OperationErrorCode::invalid_input, "The selected entry list contains an invalid or repeated index.");
        }
        const auto& entry = report.entries[index];
        if (!entry.extractable) {
            return failure(OperationErrorCode::invalid_input,
                           "A selected entry is unsafe, encrypted, linked, or not a regular file or directory.");
        }
        auto normalized = normalize_archive_path(entry.path, entry.kind == ArchiveEntryKind::directory);
        if (!normalized.safe || normalized.value.empty()) {
            return failure(OperationErrorCode::invalid_input, "A selected archive path is unsafe.");
        }
        const auto folded_result = portable_collision_key(normalized.value);
        if (const auto* error = std::get_if<OperationError>(&folded_result)) {
            return *error;
        }
        const std::string& folded = std::get<std::string>(folded_result);
        if (!selected_paths.insert(folded).second) {
            return failure(OperationErrorCode::invalid_input, "Selected archive entries have colliding output paths.");
        }
        paths.emplace_back(folded, entry.kind);
    }
    for (std::size_t left = 0U; left < paths.size(); ++left) {
        for (std::size_t right = left + 1U; right < paths.size(); ++right) {
            const auto& a = paths[left];
            const auto& b = paths[right];
            const bool a_prefix = b.first.size() > a.first.size() && b.first.starts_with(a.first) &&
                                  b.first[a.first.size()] == '/';
            const bool b_prefix = a.first.size() > b.first.size() && a.first.starts_with(b.first) &&
                                  a.first[b.first.size()] == '/';
            if ((a_prefix && a.second != ArchiveEntryKind::directory) ||
                (b_prefix && b.second != ArchiveEntryKind::directory)) {
                return failure(OperationErrorCode::invalid_input,
                               "Selected archive entries have a file-directory path conflict.");
            }
        }
    }

    for (const auto index : selected) {
        const auto& entry = report.entries[index];
        const auto normalized = normalize_archive_path(entry.path, entry.kind == ArchiveEntryKind::directory);
        const auto& relative = normalized.value;
        auto current = root;
        const auto relative_path = std::filesystem::u8path(relative);
        auto component = relative_path.begin();
        for (; component != relative_path.end(); ++component) {
            const bool is_last = std::next(component) == relative_path.end();
            current /= *component;
            std::error_code ec;
            const auto status = std::filesystem::symlink_status(current, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) {
                return failure(OperationErrorCode::io_error, "The extraction destination could not be inspected safely.");
            }
            if (!ec && status.type() != std::filesystem::file_type::not_found) {
                if (!is_last && (std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status))) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An extraction parent path is not a safe directory.");
                }
                if (is_last) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An output path already exists; extraction never overwrites existing paths.");
                }
            }
        }
    }
    return true;
}

[[nodiscard]] OperationResult<ArchiveExtractionReport>
extract_validated(std::span<const std::byte> archive_bytes, const ArchiveInspectorReport& checked_report,
                 const std::set<std::size_t>& selected, const std::filesystem::path& root,
                 std::size_t maximum_entries, std::uint64_t maximum_entry_bytes,
                 std::uint64_t maximum_expanded_bytes, std::size_t maximum_report_bytes,
                 std::stop_token cancellation) {
    auto reader_result = open_reader(archive_bytes);
    if (std::holds_alternative<OperationError>(reader_result)) {
        return std::get<OperationError>(reader_result);
    }
    ArchiveReader reader = std::get<ArchiveReader>(std::move(reader_result));
    ArchiveWriter writer{archive_write_disk_new(), &archive_write_free};
    if (!writer) {
        return failure(OperationErrorCode::internal_error, "The archive disk writer could not be initialized.");
    }
    const int writer_flags = ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_NODOTDOT |
                             ARCHIVE_EXTRACT_SECURE_SYMLINKS | ARCHIVE_EXTRACT_NO_OVERWRITE;
    if (archive_write_disk_set_options(writer.get(), writer_flags) != ARCHIVE_OK) {
        return failure(OperationErrorCode::internal_error, "The archive disk writer could not enable its safety flags.");
    }

    ArchiveExtractionReport result;
    std::uint64_t total_declared = 0U;
    std::size_t entry_index = 0U;
    std::array<std::byte, kReadBufferBytes> buffer{};
    while (true) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
        }
        struct archive_entry* raw_entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &raw_entry);
        if (status == ARCHIVE_EOF) {
            break;
        }
        if (status != ARCHIVE_OK || raw_entry == nullptr || entry_index >= maximum_entries ||
            entry_index >= checked_report.entries.size()) {
            return failure(OperationErrorCode::invalid_input, "The archive changed or became unreadable during extraction.");
        }
        const auto& checked_entry = checked_report.entries[entry_index];
        const bool is_selected = selected.contains(entry_index);
        const std::uint64_t declared_size = archive_entry_size(raw_entry) < 0
                                                ? 0U
                                                : static_cast<std::uint64_t>(archive_entry_size(raw_entry));
        if (declared_size > maximum_entry_bytes || !checked_add(total_declared, declared_size, total_declared) ||
            total_declared > maximum_expanded_bytes) {
            return failure(OperationErrorCode::invalid_input, "An archive entry exceeds the configured size limit.");
        }
        std::uint64_t entry_bytes = 0U;
        if (is_selected) {
            const auto normalized = normalize_archive_path(checked_entry.path,
                                                           checked_entry.kind == ArchiveEntryKind::directory);
            if (!normalized.safe) {
                return failure(OperationErrorCode::invalid_input, "A selected archive path is unsafe.");
            }
            const std::filesystem::path output_path = root / std::filesystem::u8path(normalized.value);
            if (checked_entry.kind == ArchiveEntryKind::directory) {
                std::error_code ec;
                const auto status_path = std::filesystem::symlink_status(output_path, ec);
                if (!ec && std::filesystem::is_directory(status_path)) {
                    // A preceding selected child may have caused this parent directory to be created.
                    ++entry_index;
                    continue;
                }
            }
            ArchiveEntry cloned{archive_entry_clone(raw_entry), &archive_entry_free};
            if (!cloned) {
                return failure(OperationErrorCode::internal_error, "An archive entry could not be prepared for extraction.");
            }
            const std::string output_utf8 = path_to_utf8(output_path);
            archive_entry_set_pathname_utf8(cloned.get(), output_utf8.c_str());
            archive_entry_set_perm(cloned.get(), checked_entry.kind == ArchiveEntryKind::directory ? 0755 : 0644);
            const int header_status = archive_write_header(writer.get(), cloned.get());
            if (header_status != ARCHIVE_OK) {
                return failure(OperationErrorCode::io_error,
                               "An archive entry could not be written without overwriting existing data.");
            }
            if (checked_entry.kind == ArchiveEntryKind::directory) {
                if (archive_write_finish_entry(writer.get()) != ARCHIVE_OK) {
                    return failure(OperationErrorCode::io_error, "An extracted directory could not be finalized.");
                }
                result.extracted_paths.push_back(normalized.value);
                ++entry_index;
                continue;
            }
            while (true) {
                if (cancellation.stop_requested()) {
                    return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
                }
                const void* block = nullptr;
                size_t block_size = 0U;
                la_int64_t offset = 0;
                const int read_status = archive_read_data_block(reader.get(), &block, &block_size, &offset);
                if (read_status == ARCHIVE_EOF) {
                    break;
                }
                if (read_status != ARCHIVE_OK || offset < 0) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An archive entry became damaged during extraction.");
                }
                const auto amount = static_cast<std::uint64_t>(block_size);
                const auto offset_u64 = static_cast<std::uint64_t>(offset);
                std::uint64_t next_entry = 0U;
                if (!checked_add(entry_bytes, amount, next_entry) || next_entry > maximum_entry_bytes ||
                    offset_u64 > declared_size || amount > declared_size - offset_u64) {
                    return failure(OperationErrorCode::invalid_input,
                                   "Archive expansion exceeded a configured or declared size limit.");
                }
                if (archive_write_data_block(writer.get(), block, block_size, offset) != ARCHIVE_OK) {
                    return failure(OperationErrorCode::io_error, "An extracted file could not be written safely.");
                }
                entry_bytes = next_entry;
            }
            if (archive_write_finish_entry(writer.get()) != ARCHIVE_OK) {
                return failure(OperationErrorCode::invalid_input,
                               "An extracted file could not be finalized.");
            }
            result.bytes_written += entry_bytes;
            result.extracted_paths.push_back(normalized.value);
        } else {
            const auto consumed = read_and_discard_entry(
                reader.get(), declared_size, entry_bytes, maximum_entry_bytes,
                checked_entry.kind == ArchiveEntryKind::regular_file, cancellation);
            if (std::holds_alternative<OperationError>(consumed)) {
                return std::get<OperationError>(consumed);
            }
            if (checked_entry.kind == ArchiveEntryKind::regular_file && entry_bytes != declared_size) {
                return failure(OperationErrorCode::invalid_input,
                               "An archive entry changed size during extraction.");
            }
        }
        ++entry_index;
    }
    if (entry_index != checked_report.entries.size()) {
        return failure(OperationErrorCode::invalid_input, "The archive changed during extraction.");
    }
    std::size_t report_bytes = sizeof(ArchiveExtractionReport);
    for (const auto& path : result.extracted_paths) {
        if (path.size() > maximum_report_bytes - std::min(maximum_report_bytes, report_bytes)) {
            return failure(OperationErrorCode::invalid_input, "The extraction report exceeds its configured limit.");
        }
        report_bytes += path.size();
    }
    if (report_bytes > maximum_report_bytes) {
        return failure(OperationErrorCode::invalid_input, "The extraction report exceeds its configured limit.");
    }
    return result;
}

} // namespace

OperationResult<ArchiveInspectorReport> inspect_archive(std::span<const std::byte> archive_bytes,
                                                        const ArchiveInspectorOptions& options,
                                                        std::stop_token cancellation) {
    return inspect_archive_impl(archive_bytes, options.maximum_input_bytes, options.maximum_entries,
                                options.maximum_entry_bytes, options.maximum_expanded_bytes,
                                options.maximum_report_bytes, cancellation);
}

OperationResult<ArchiveExtractionReport>
extract_archive_entries(std::span<const std::byte> archive_bytes, std::span<const std::size_t> entry_indexes,
                        const std::filesystem::path& destination, const ArchiveExtractionOptions& options,
                        std::stop_token cancellation) {
    auto checked = inspect_archive_impl(archive_bytes, options.maximum_input_bytes, options.maximum_entries,
                                        options.maximum_entry_bytes, options.maximum_expanded_bytes,
                                        options.maximum_report_bytes, cancellation);
    if (std::holds_alternative<OperationError>(checked)) {
        return std::get<OperationError>(checked);
    }
    auto report = std::get<ArchiveInspectorReport>(std::move(checked));
    if (!report.integrity_verified) {
        return failure(OperationErrorCode::unsupported, "Encrypted entries cannot be extracted without integrity checks.");
    }
    std::error_code ec;
    const auto destination_status = std::filesystem::symlink_status(destination, ec);
    if (ec || !std::filesystem::is_directory(destination_status) || std::filesystem::is_symlink(destination_status)) {
        return failure(OperationErrorCode::invalid_input,
                       "The extraction destination must be an existing directory and cannot be a symbolic link.");
    }
    const auto root = std::filesystem::canonical(destination, ec);
    if (ec || root.empty()) {
        return failure(OperationErrorCode::io_error, "The extraction destination could not be resolved safely.");
    }

    std::set<std::size_t> selected;
    std::set<std::string> selected_paths;
    const auto paths_valid = validate_extraction_paths(report, entry_indexes, root, selected, selected_paths);
    if (std::holds_alternative<OperationError>(paths_valid)) {
        return std::get<OperationError>(paths_valid);
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "The archive operation was cancelled.");
    }
    return extract_validated(archive_bytes, report, selected, root, options.maximum_entries,
                             options.maximum_entry_bytes, options.maximum_expanded_bytes,
                             options.maximum_report_bytes, cancellation);
}

std::string_view to_string(ArchiveEntryKind kind) noexcept {
    switch (kind) {
    case ArchiveEntryKind::regular_file:
        return "regular_file";
    case ArchiveEntryKind::directory:
        return "directory";
    case ArchiveEntryKind::symbolic_link:
        return "symbolic_link";
    case ArchiveEntryKind::hard_link:
        return "hard_link";
    case ArchiveEntryKind::special:
        return "special";
    case ArchiveEntryKind::unknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view to_string(ArchiveIntegrity integrity) noexcept {
    switch (integrity) {
    case ArchiveIntegrity::verified:
        return "verified";
    case ArchiveIntegrity::unverified_encrypted:
        return "unverified_encrypted";
    case ArchiveIntegrity::not_applicable:
        return "not_applicable";
    }
    return "not_applicable";
}

} // namespace nudglet::diagnostics
