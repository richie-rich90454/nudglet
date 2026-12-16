// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/archive_safety_preflight.h"

#include <archive.h>
#include <archive_entry.h>

#include <unicode/unorm2.h>
#include <unicode/utf8.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kNestedArchiveSignatureBytes = 512U;
constexpr std::size_t kMaximumSymlinkResolutionHops = 32U;
constexpr std::size_t kMaximumPathComponents = 256U;
constexpr std::size_t kMaximumSymlinkRecords = 4'096U;
constexpr std::size_t kMaximumSymlinkResolutionWorkBytes = 64U << 20U;
constexpr std::size_t kMaximumFindingsHardLimit = 100'000U;
constexpr std::size_t kMaximumCollisionIndexBytesHardLimit = 64U << 20U;
constexpr std::size_t kMaximumReportBytesHardLimit = 32U << 20U;
constexpr std::size_t kMaximumCollisionEntriesHardLimit = 100'000U;
constexpr std::size_t kMaximumExpansionRatioHardLimit = 1'000'000U;

using ArchiveReader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;

struct SeenEntry {
    std::size_t index{};
};

struct LinkRecord {
    std::size_t index{};
    std::string target;
};

struct LinkResolution {
    bool absolute{};
    bool escapes_root{};
    bool cycle_or_too_deep{};
    bool invalid_target{};
};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool checked_add(std::size_t left, std::size_t right, std::size_t& result) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] bool is_ascii_alpha(char value) noexcept {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return false;
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t needed = 0;
    u_strFromUTF8(nullptr, 0, &needed, text.data(), static_cast<std::int32_t>(text.size()), &status);
    return status == U_BUFFER_OVERFLOW_ERROR || U_SUCCESS(status);
}

[[nodiscard]] OperationResult<std::string> normalize_nfc(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return failure(OperationErrorCode::invalid_input, "An archive path exceeds the Unicode processing limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "An archive path is not valid UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_utf16_length,
                  text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "An archive path is not valid UTF-8.");
    }

    status = U_ZERO_ERROR;
    const UNormalizer2* normalizer = unorm2_getNFCInstance(&status);
    if (U_FAILURE(status) || normalizer == nullptr) {
        return failure(OperationErrorCode::internal_error, "Unicode normalization could not be initialized.");
    }
    status = U_ZERO_ERROR;
    const std::int32_t normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "An archive path could not be normalized to NFC.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> normalized(static_cast<std::size_t>(normalized_length) + 1U);
    const std::int32_t actual_normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, normalized.data(),
                         static_cast<std::int32_t>(normalized.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "An archive path could not be normalized to NFC.");
    }

    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, normalized.data(), actual_normalized_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "A normalized archive path could not be encoded.");
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    std::int32_t actual_utf8_length = 0;
    u_strToUTF8(result.data(), utf8_length, &actual_utf8_length, normalized.data(), actual_normalized_length, &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "A normalized archive path could not be encoded.");
    }
    result.resize(static_cast<std::size_t>(actual_utf8_length));
    return result;
}

[[nodiscard]] OperationResult<std::string> unicode_casefold(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return failure(OperationErrorCode::invalid_input, "An archive path exceeds the Unicode case-fold limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "An archive path is not valid UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_utf16_length,
                  text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "An archive path is not valid UTF-8.");
    }
    status = U_ZERO_ERROR;
    const std::int32_t folded_length =
        u_strFoldCase(nullptr, 0, utf16.data(), actual_utf16_length, U_FOLD_CASE_DEFAULT, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "Unicode case folding could not be completed.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> folded(static_cast<std::size_t>(folded_length) + 1U);
    const std::int32_t actual_folded_length =
        u_strFoldCase(folded.data(), static_cast<std::int32_t>(folded.size()), utf16.data(), actual_utf16_length,
                      U_FOLD_CASE_DEFAULT, &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "Unicode case folding could not be completed.");
    }
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, folded.data(), actual_folded_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "A case-folded archive path could not be encoded.");
    }
    status = U_ZERO_ERROR;
    std::string folded_utf8(static_cast<std::size_t>(utf8_length), '\0');
    std::int32_t actual_utf8_length = 0;
    u_strToUTF8(folded_utf8.data(), utf8_length, &actual_utf8_length, folded.data(), actual_folded_length, &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "A case-folded archive path could not be encoded.");
    }
    folded_utf8.resize(static_cast<std::size_t>(actual_utf8_length));
    return normalize_nfc(folded_utf8);
}

[[nodiscard]] std::string normalize_separators(std::string_view path) {
    std::string result{path};
    std::replace(result.begin(), result.end(), '\\', '/');
    while (result.size() > 1U && result.back() == '/') {
        result.pop_back();
    }
    return result;
}

[[nodiscard]] bool has_drive_prefix(std::string_view path) noexcept {
    return path.size() >= 2U && is_ascii_alpha(path[0]) && path[1] == ':';
}

[[nodiscard]] bool is_absolute_path(std::string_view path) {
    const std::string normalized = normalize_separators(path);
    return !normalized.empty() && (normalized.front() == '/' || has_drive_prefix(normalized));
}

[[nodiscard]] bool has_parent_component(std::string_view path) {
    const std::string normalized = normalize_separators(path);
    std::size_t start = 0U;
    while (start <= normalized.size()) {
        const std::size_t end = normalized.find('/', start);
        const std::size_t length = end == std::string::npos ? normalized.size() - start : end - start;
        if (std::string_view{normalized}.substr(start, length) == "..") {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return false;
}

[[nodiscard]] std::string escape_path_for_report(std::string_view path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(path.size());
    std::int32_t offset = 0;
    const auto length = static_cast<std::int32_t>(path.size());
    while (offset < length) {
        const auto byte = static_cast<unsigned char>(path[static_cast<std::size_t>(offset)]);
        if (byte < 0x20U || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(kHex[byte >> 4U]);
            result.push_back(kHex[byte & 0x0fU]);
            ++offset;
        } else {
            const std::int32_t start = offset;
            UChar32 codepoint = 0;
            U8_NEXT(path.data(), offset, length, codepoint);
            const bool unsafe_unicode_control =
                (codepoint >= 0x80 && codepoint <= 0x9f) || codepoint == 0x061c ||
                (codepoint >= 0x200e && codepoint <= 0x200f) ||
                (codepoint >= 0x2028 && codepoint <= 0x202e) ||
                (codepoint >= 0x2066 && codepoint <= 0x2069);
            if (codepoint < 0 || unsafe_unicode_control) {
                const auto value = static_cast<std::uint32_t>(codepoint < 0 ? byte : codepoint);
                result.append("\\u{");
                bool started = false;
                for (int shift = 28; shift >= 0; shift -= 4) {
                    const auto digit = static_cast<unsigned char>((value >> shift) & 0x0fU);
                    if (digit != 0U || started || shift == 0) {
                        result.push_back(kHex[digit]);
                        started = true;
                    }
                }
                result.push_back('}');
                if (codepoint < 0) {
                    offset = start + 1;
                }
            } else {
                result.append(path.substr(static_cast<std::size_t>(start),
                                          static_cast<std::size_t>(offset - start)));
            }
        }
    }
    return result;
}

[[nodiscard]] std::vector<std::string> split_components(std::string_view path) {
    std::vector<std::string> result;
    std::size_t start = 0U;
    while (start < path.size()) {
        const std::size_t end = path.find('/', start);
        const std::size_t stop = end == std::string_view::npos ? path.size() : end;
        if (stop > start) {
            result.emplace_back(path.substr(start, stop - start));
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1U;
    }
    return result;
}

[[nodiscard]] std::string join_components(const std::vector<std::string>& components) {
    std::string result;
    for (const auto& component : components) {
        if (!result.empty()) {
            result.push_back('/');
        }
        result.append(component);
    }
    return result;
}

[[nodiscard]] LinkResolution resolve_link_target(std::string_view source_path, std::string_view raw_target,
                                                 const std::map<std::string, LinkRecord>& links,
                                                 std::size_t& work_bytes) {
    LinkResolution result;
    if (raw_target.empty() || raw_target.size() > kArchiveInspectorMaximumPathBytes || !valid_utf8(raw_target)) {
        result.invalid_target = true;
        return result;
    }
    std::string target = normalize_separators(raw_target);
    if (is_absolute_path(target)) {
        result.absolute = true;
        return result;
    }

    std::string source = normalize_separators(source_path);
    const std::size_t separator = source.rfind('/');
    std::vector<std::string> resolved = separator == std::string::npos
                                            ? std::vector<std::string>{}
                                            : split_components(std::string_view{source}.substr(0U, separator));
    std::deque<std::string> pending;
    for (auto& component : split_components(target)) {
        pending.push_back(std::move(component));
    }
    std::set<std::string> traversed_links;
    std::size_t hops = 0U;
    std::size_t consumed_components = resolved.size();
    while (!pending.empty()) {
        std::string component = std::move(pending.front());
        pending.pop_front();
        if (component.empty() || component == ".") {
            continue;
        }
        if (component == "..") {
            if (resolved.empty()) {
                result.escapes_root = true;
                return result;
            }
            resolved.pop_back();
            continue;
        }
        if (component.find(':') != std::string::npos) {
            result.invalid_target = true;
            return result;
        }
        resolved.push_back(std::move(component));
        if (++consumed_components > kMaximumPathComponents) {
            result.cycle_or_too_deep = true;
            return result;
        }
        if (resolved.back().size() > kMaximumSymlinkResolutionWorkBytes -
                                         std::min(kMaximumSymlinkResolutionWorkBytes, work_bytes)) {
            result.cycle_or_too_deep = true;
            return result;
        }
        work_bytes += resolved.back().size();
        const std::string candidate = join_components(resolved);
        if (candidate.size() > kMaximumSymlinkResolutionWorkBytes -
                                   std::min(kMaximumSymlinkResolutionWorkBytes, work_bytes)) {
            result.cycle_or_too_deep = true;
            return result;
        }
        work_bytes += candidate.size();
        const auto found = links.find(candidate);
        if (found == links.end()) {
            continue;
        }
        if (++hops > kMaximumSymlinkResolutionHops || !traversed_links.insert(candidate).second) {
            result.cycle_or_too_deep = true;
            return result;
        }
        std::string next_target = normalize_separators(found->second.target);
        if (next_target.empty() || !valid_utf8(next_target)) {
            result.invalid_target = true;
            return result;
        }
        if (is_absolute_path(next_target)) {
            result.absolute = true;
            return result;
        }
        resolved.pop_back();
        auto next_components = split_components(next_target);
        for (auto iterator = next_components.rbegin(); iterator != next_components.rend(); ++iterator) {
            pending.push_front(*iterator);
        }
    }
    return result;
}

[[nodiscard]] bool zip_signature(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < 4U || bytes[0] != std::byte{'P'} || bytes[1] != std::byte{'K'}) {
        return false;
    }
    const auto third = std::to_integer<unsigned char>(bytes[2]);
    const auto fourth = std::to_integer<unsigned char>(bytes[3]);
    return (third == 3U && fourth == 4U) || (third == 5U && fourth == 6U) || (third == 7U && fourth == 8U);
}

[[nodiscard]] std::uint64_t parse_tar_octal(std::span<const std::byte> bytes) noexcept {
    std::uint64_t value = 0U;
    bool found_digit = false;
    for (const std::byte byte : bytes) {
        const unsigned char character = std::to_integer<unsigned char>(byte);
        if (character == 0U || character == static_cast<unsigned char>(' ')) {
            continue;
        }
        if (character < static_cast<unsigned char>('0') || character > static_cast<unsigned char>('7')) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        found_digit = true;
        if (value > (std::numeric_limits<std::uint64_t>::max() - 7U) / 8U) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        value = value * 8U + static_cast<std::uint64_t>(character - static_cast<unsigned char>('0'));
    }
    return found_digit ? value : 0U;
}

[[nodiscard]] bool tar_header_signature(std::span<const std::byte> bytes) noexcept {
    if (bytes.size() < 512U) {
        return false;
    }
    const std::uint64_t expected = parse_tar_octal(bytes.subspan(148U, 8U));
    if (expected == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    std::uint64_t checksum = 0U;
    for (std::size_t index = 0U; index < 512U; ++index) {
        checksum += (index >= 148U && index < 156U)
                        ? static_cast<unsigned char>(' ')
                        : std::to_integer<unsigned char>(bytes[index]);
    }
    if (checksum != expected) {
        return false;
    }
    return true;
}

[[nodiscard]] bool nested_archive_signature(std::span<const std::byte> bytes) noexcept {
    if (zip_signature(bytes) || tar_header_signature(bytes)) {
        return true;
    }
    if (bytes.size() >= 8U && bytes[0] == std::byte{'!'} && bytes[1] == std::byte{'<'} &&
        bytes[2] == std::byte{'a'} && bytes[3] == std::byte{'r'} && bytes[4] == std::byte{'c'} &&
        bytes[5] == std::byte{'h'} && bytes[6] == std::byte{'>'} && bytes[7] == std::byte{'\n'}) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{'x'} && bytes[1] == std::byte{'a'} &&
        bytes[2] == std::byte{'r'} && bytes[3] == std::byte{'!'}) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{'M'} && bytes[1] == std::byte{'S'} &&
        bytes[2] == std::byte{'C'} && bytes[3] == std::byte{'F'}) {
        return true;
    }
    if (bytes.size() >= 6U && bytes[0] == std::byte{'0'} && bytes[1] == std::byte{'7'} &&
        bytes[2] == std::byte{'0'} && bytes[3] == std::byte{'7'} &&
        ((bytes[4] == std::byte{'0'} && bytes[5] == std::byte{'7'}) ||
         (bytes[4] == std::byte{'0'} && (bytes[5] == std::byte{'1'} || bytes[5] == std::byte{'2'})))) {
        return true;
    }
    if (bytes.size() >= 6U && bytes[0] == std::byte{0xfd} && bytes[1] == std::byte{'7'} &&
        bytes[2] == std::byte{'z'} && bytes[3] == std::byte{'X'} && bytes[4] == std::byte{'Z'} &&
        bytes[5] == std::byte{0x00}) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{0x28} && bytes[1] == std::byte{0xb5} &&
        bytes[2] == std::byte{0x2f} && bytes[3] == std::byte{0xfd}) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{'B'} && bytes[1] == std::byte{'Z'} &&
        bytes[2] == std::byte{'h'} && bytes[3] >= std::byte{'1'} && bytes[3] <= std::byte{'9'}) {
        return true;
    }
    if (bytes.size() >= 2U && bytes[0] == std::byte{0x1f} && bytes[1] == std::byte{0x8b}) {
        return true;
    }
    if (bytes.size() >= 6U && bytes[0] == std::byte{'7'} && bytes[1] == std::byte{'z'} &&
        bytes[2] == std::byte{0xbc} && bytes[3] == std::byte{0xaf} && bytes[4] == std::byte{0x27} &&
        bytes[5] == std::byte{0x1c}) {
        return true;
    }
    if (bytes.size() >= 7U && bytes[0] == std::byte{'R'} && bytes[1] == std::byte{'a'} &&
        bytes[2] == std::byte{'r'} && bytes[3] == std::byte{'!'} && bytes[4] == std::byte{0x1a} &&
        bytes[5] == std::byte{0x07} && (bytes[6] == std::byte{0x00} || bytes[6] == std::byte{0x01})) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{'L'} && bytes[1] == std::byte{'Z'} &&
        bytes[2] == std::byte{'4'} && bytes[3] == std::byte{0x00}) {
        return true;
    }
    if (bytes.size() >= 4U && bytes[0] == std::byte{'L'} && bytes[1] == std::byte{'Z'} &&
        bytes[2] == std::byte{'I'} && bytes[3] == std::byte{'P'}) {
        return true;
    }
    return false;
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
        return failure(OperationErrorCode::invalid_input, "The archive could not be reopened for its safety review.");
    }
    return std::move(reader);
}

[[nodiscard]] bool options_valid(const ArchiveSafetyPreflightOptions& options) noexcept {
    return std::isfinite(options.maximum_expansion_ratio) && options.maximum_expansion_ratio > 0.0 &&
           options.maximum_expansion_ratio <= static_cast<double>(kMaximumExpansionRatioHardLimit) &&
           options.minimum_expanded_bytes_for_ratio <= kArchiveInspectorMaximumExpandedBytes &&
           options.maximum_findings > 0U && options.maximum_findings <= kMaximumFindingsHardLimit &&
           options.maximum_collision_entries > 0U &&
           options.maximum_collision_entries <= kMaximumCollisionEntriesHardLimit &&
           options.maximum_collision_index_bytes > 0U &&
           options.maximum_collision_index_bytes <= kMaximumCollisionIndexBytesHardLimit &&
           options.maximum_report_bytes > 0U && options.maximum_report_bytes <= kMaximumReportBytesHardLimit;
}

} // namespace

OperationResult<ArchiveSafetyPreflightReport>
preflight_archive_safety(std::span<const std::byte> archive_bytes,
                         const ArchiveSafetyPreflightOptions& options, std::stop_token cancellation) {
    if (!options_valid(options)) {
        return failure(OperationErrorCode::invalid_input,
                       "Archive safety preflight limits are invalid or exceed their hard caps.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Archive safety preflight was cancelled.");
    }

    auto inspected = inspect_archive(archive_bytes, options.archive, cancellation);
    if (std::holds_alternative<OperationError>(inspected)) {
        return std::get<OperationError>(std::move(inspected));
    }
    ArchiveInspectorReport archive = std::get<ArchiveInspectorReport>(std::move(inspected));

    ArchiveSafetyPreflightReport report;
    report.format_name = archive.format_name;
    report.archive_bytes = archive_bytes.size();
    report.entries_scanned = archive.entries.size();
    report.total_declared_bytes = archive.total_declared_bytes;
    report.total_verified_bytes = archive.total_verified_bytes;
    report.integrity_verified = archive.integrity_verified;
    report.safe_to_extract = archive.integrity_verified;
    report.archive_expansion_ratio = archive_bytes.empty()
                                         ? 0.0
                                         : static_cast<double>(static_cast<long double>(archive.total_declared_bytes) /
                                                               static_cast<long double>(archive_bytes.size()));

    std::size_t report_bytes = sizeof(ArchiveSafetyPreflightReport) + report.format_name.size();
    const auto add_finding = [&](std::string_view code, std::string_view message, ArchiveSafetySeverity severity,
                                 std::optional<std::size_t> entry_index,
                                 std::optional<std::size_t> related_entry_index, std::string_view path,
                                 std::optional<double> observed_ratio = std::nullopt) {
        if (report.findings.size() >= options.maximum_findings) {
            report.findings_truncated = true;
            return;
        }
        const std::string safe_path = escape_path_for_report(path);
        const std::size_t required = sizeof(ArchiveSafetyFinding) + code.size() + message.size() + safe_path.size();
        std::size_t next_size = 0U;
        if (!checked_add(report_bytes, required, next_size) || next_size > options.maximum_report_bytes) {
            report.findings_truncated = true;
            return;
        }
        report_bytes = next_size;
        report.findings.push_back(ArchiveSafetyFinding{std::string{code}, std::string{message}, severity,
                                                       entry_index, related_entry_index,
                                                       safe_path, observed_ratio});
        if (severity == ArchiveSafetySeverity::error) {
            report.safe_to_extract = false;
        }
    };

    if (!archive.integrity_verified) {
        add_finding("encrypted_entries_unverified",
                    "One or more encrypted members could not be read or integrity-checked.",
                    ArchiveSafetySeverity::error, std::nullopt, std::nullopt, {});
    }

    const bool is_zip = zip_signature(archive_bytes) || archive.format_name.find("ZIP") != std::string::npos ||
                        archive.format_name.find("Zip") != std::string::npos;
    std::unordered_map<std::string, SeenEntry> exact_paths;
    std::unordered_map<std::string, SeenEntry> nfc_paths;
    std::unordered_map<std::string, SeenEntry> folded_paths;
    std::size_t indexed_path_bytes = 0U;
    std::size_t collision_entries = 0U;
    bool collision_index_closed = false;
    std::vector<std::string> normalized_paths;
    normalized_paths.reserve(archive.entries.size());

    for (std::size_t index = 0U; index < archive.entries.size(); ++index) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Archive safety preflight was cancelled.");
        }
        const auto& entry = archive.entries[index];
        const std::string normalized = normalize_separators(entry.path);
        normalized_paths.push_back(normalized);
        const bool absolute = is_absolute_path(entry.path);
        const bool traversal = has_parent_component(entry.path);
        if (absolute) {
            add_finding("absolute_extraction_path",
                        "The member names an absolute or drive-qualified extraction path.",
                        ArchiveSafetySeverity::error, index, std::nullopt, entry.path);
        }
        if (traversal) {
            add_finding(is_zip ? "zip_slip" : "path_traversal",
                        "The member contains a parent-directory component that can escape the extraction root.",
                        ArchiveSafetySeverity::error, index, std::nullopt, entry.path);
        }
        if (!entry.safe_relative_path && !absolute && !traversal) {
            add_finding("unsafe_extraction_path",
                        "The member path contains a name or separator that the safe extractor rejects.",
                        ArchiveSafetySeverity::error, index, std::nullopt, entry.path);
        }

        if (!collision_index_closed) {
            if (collision_entries >= options.maximum_collision_entries) {
                collision_index_closed = true;
                report.collision_checks_truncated = true;
            } else {
                std::size_t next_index_bytes = 0U;
                if (!checked_add(indexed_path_bytes, normalized.size(), next_index_bytes) ||
                    next_index_bytes > options.maximum_collision_index_bytes) {
                    collision_index_closed = true;
                    report.collision_checks_truncated = true;
                } else {
                    indexed_path_bytes = next_index_bytes;
                    ++collision_entries;
                    const auto exact = exact_paths.find(normalized);
                    const bool exact_duplicate = exact != exact_paths.end();
                    if (exact_duplicate) {
                        add_finding("duplicate_path", "Multiple archive entries resolve to the same output path.",
                                    ArchiveSafetySeverity::error, index, exact->second.index, entry.path);
                    } else {
                        exact_paths.emplace(normalized, SeenEntry{index});
                    }

                    if (entry.safe_relative_path) {
                        auto nfc_result = normalize_nfc(normalized);
                        if (std::holds_alternative<OperationError>(nfc_result)) {
                            return std::get<OperationError>(std::move(nfc_result));
                        }
                        std::string nfc = std::get<std::string>(std::move(nfc_result));
                        auto folded_result = unicode_casefold(nfc);
                        if (std::holds_alternative<OperationError>(folded_result)) {
                            return std::get<OperationError>(std::move(folded_result));
                        }
                        std::string folded = std::get<std::string>(std::move(folded_result));
                        std::size_t additional_index_bytes = 0U;
                        if (!checked_add(nfc.size(), folded.size(), additional_index_bytes) ||
                            !checked_add(indexed_path_bytes, additional_index_bytes, next_index_bytes) ||
                            next_index_bytes > options.maximum_collision_index_bytes) {
                            collision_index_closed = true;
                            report.collision_checks_truncated = true;
                        } else {
                            indexed_path_bytes = next_index_bytes;
                            const auto nfc_seen = nfc_paths.find(nfc);
                            const bool nfc_duplicate = nfc_seen != nfc_paths.end();
                            if (nfc_duplicate) {
                                const auto& prior = normalized_paths[nfc_seen->second.index];
                                if (prior != normalized && !exact_duplicate) {
                                    add_finding(
                                        "unicode_normalization_collision",
                                        "Two member names become the same path after Unicode NFC normalization.",
                                        ArchiveSafetySeverity::error, index, nfc_seen->second.index, entry.path);
                                }
                            } else {
                                nfc_paths.emplace(nfc, SeenEntry{index});
                            }

                            const auto folded_seen = folded_paths.find(folded);
                            if (folded_seen != folded_paths.end()) {
                                if (!nfc_duplicate && !exact_duplicate) {
                                    add_finding(
                                        "case_collision",
                                        "Two member names collide under Unicode case-insensitive comparison.",
                                        ArchiveSafetySeverity::error, index, folded_seen->second.index, entry.path);
                                }
                            } else {
                                folded_paths.emplace(std::move(folded), SeenEntry{index});
                            }
                        }
                    }
                }
            }
        }
    }

    if (archive.total_declared_bytes >= options.minimum_expanded_bytes_for_ratio &&
        report.archive_expansion_ratio > options.maximum_expansion_ratio) {
        add_finding("excessive_expansion_ratio",
                    "The archive declares substantially more expanded data than its compressed input size.",
                    ArchiveSafetySeverity::error, std::nullopt, std::nullopt, {}, report.archive_expansion_ratio);
    }

    auto reader_result = open_reader(archive_bytes);
    if (std::holds_alternative<OperationError>(reader_result)) {
        return std::get<OperationError>(std::move(reader_result));
    }
    ArchiveReader reader = std::get<ArchiveReader>(std::move(reader_result));
    std::map<std::string, LinkRecord> link_targets;
    std::array<std::byte, kNestedArchiveSignatureBytes> signature{};
    std::size_t entry_index = 0U;
    while (true) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Archive safety preflight was cancelled.");
        }
        struct archive_entry* raw_entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &raw_entry);
        if (status == ARCHIVE_EOF) {
            break;
        }
        if (status != ARCHIVE_OK || raw_entry == nullptr || entry_index >= archive.entries.size()) {
            return failure(OperationErrorCode::invalid_input,
                           "The archive changed or became unreadable during its safety review.");
        }
        const auto& summary = archive.entries[entry_index];
        if (summary.kind == ArchiveEntryKind::symbolic_link || summary.kind == ArchiveEntryKind::hard_link) {
            const char* target = summary.kind == ArchiveEntryKind::symbolic_link
                                     ? archive_entry_symlink(raw_entry)
                                     : archive_entry_hardlink(raw_entry);
            if (target == nullptr) {
                target = summary.kind == ArchiveEntryKind::symbolic_link ? archive_entry_symlink_utf8(raw_entry)
                                                                          : archive_entry_hardlink_utf8(raw_entry);
            }
            const std::string link_target = target == nullptr ? std::string{} : std::string{target};
            if (summary.kind == ArchiveEntryKind::symbolic_link) {
                add_finding("symbolic_link_present", "The archive contains a symbolic link; links are not extracted.",
                            ArchiveSafetySeverity::warning, entry_index, std::nullopt, summary.path);
                const bool direct_target_suspicious = link_target.empty() ||
                                                      link_target.size() > kArchiveInspectorMaximumPathBytes ||
                                                      !valid_utf8(link_target) || is_absolute_path(link_target) ||
                                                      has_drive_prefix(normalize_separators(link_target)) ||
                                                      link_target.find(':') != std::string::npos;
                if (summary.safe_relative_path && !normalized_paths[entry_index].empty() &&
                    !direct_target_suspicious && link_targets.size() < kMaximumSymlinkRecords) {
                    link_targets.emplace(normalized_paths[entry_index], LinkRecord{entry_index, link_target});
                } else if (summary.kind == ArchiveEntryKind::symbolic_link &&
                           link_targets.size() >= kMaximumSymlinkRecords) {
                    report.symbolic_link_checks_truncated = true;
                }
                if (direct_target_suspicious) {
                    add_finding("suspicious_symbolic_link",
                                "The symbolic link has an absolute, invalid, or unsupported target.",
                                ArchiveSafetySeverity::error, entry_index, std::nullopt, summary.path);
                }
            } else if (link_target.empty() || link_target.size() > kArchiveInspectorMaximumPathBytes ||
                       !valid_utf8(link_target) || is_absolute_path(link_target) ||
                       has_drive_prefix(normalize_separators(link_target)) ||
                       link_target.find(':') != std::string::npos || has_parent_component(link_target)) {
                add_finding("suspicious_hard_link",
                            "The hard link has an absolute, invalid, or unsupported target.",
                            ArchiveSafetySeverity::error, entry_index, std::nullopt, summary.path);
            }
        }

        if (summary.kind == ArchiveEntryKind::regular_file && !summary.encrypted) {
            std::size_t bytes_read = 0U;
            while (bytes_read < signature.size()) {
                const la_ssize_t count = archive_read_data(reader.get(), signature.data() + bytes_read,
                                                           signature.size() - bytes_read);
                if (count == 0) {
                    break;
                }
                if (count < 0) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An archive member could not be read for nested-archive detection.");
                }
                bytes_read += static_cast<std::size_t>(count);
            }
            if (nested_archive_signature(std::span<const std::byte>{signature.data(), bytes_read})) {
                add_finding("nested_archive", "The member begins with a supported archive or compression signature.",
                            ArchiveSafetySeverity::warning, entry_index, std::nullopt, summary.path);
            }
        }
        if (archive_read_data_skip(reader.get()) != ARCHIVE_OK) {
            return failure(OperationErrorCode::invalid_input,
                           "An archive member could not be skipped safely during its safety review.");
        }
        ++entry_index;
    }
    if (entry_index != archive.entries.size()) {
        return failure(OperationErrorCode::invalid_input, "The archive changed during its safety review.");
    }

    std::size_t symlink_resolution_work_bytes = 0U;
    for (const auto& [path, link] : link_targets) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Archive safety preflight was cancelled.");
        }
        if (symlink_resolution_work_bytes >= kMaximumSymlinkResolutionWorkBytes) {
            report.symbolic_link_checks_truncated = true;
            break;
        }
        const auto resolution = resolve_link_target(path, link.target, link_targets, symlink_resolution_work_bytes);
        if (resolution.absolute || resolution.escapes_root || resolution.cycle_or_too_deep ||
            resolution.invalid_target) {
            add_finding("suspicious_symbolic_link",
                        "The symbolic link resolves outside the extraction root or through an unsafe link chain.",
                        ArchiveSafetySeverity::error, link.index, std::nullopt,
                        archive.entries[link.index].path);
        }
    }

    if (report.findings_truncated || report.collision_checks_truncated || report.symbolic_link_checks_truncated) {
        report.safe_to_extract = false;
    }
    return report;
}

std::string_view to_string(ArchiveSafetySeverity severity) noexcept {
    switch (severity) {
    case ArchiveSafetySeverity::info:
        return "info";
    case ArchiveSafetySeverity::warning:
        return "warning";
    case ArchiveSafetySeverity::error:
        return "error";
    }
    return "warning";
}

} // namespace nudglet::diagnostics
