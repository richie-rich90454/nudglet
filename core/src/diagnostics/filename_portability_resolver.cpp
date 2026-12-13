// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/filename_portability_resolver.h"

#include "nudglet/utility/utf8.h"

#include <unicode/unorm2.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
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
#endif

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumDirectoryDepth = 256U;

struct DirectoryEntry {
    std::filesystem::path relative_path;
    std::filesystem::path original_parent;
    std::string original_name;
    std::string display_path;
    bool is_directory{};
    bool is_symbolic_link{};
};

struct PreparedComponent {
    std::string stem;
    std::string extension;
    std::string normalized_source;
    std::set<std::string> reasons;
};

struct FittedComponent {
    std::string value;
    std::set<std::string> reasons;
};

struct BaseOwner {
    std::string original;
    std::string normalized;
    bool invalid_utf8_escaped{};
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool target_is_valid(DriveTarget target) noexcept {
    switch (target) {
    case DriveTarget::windows:
    case DriveTarget::macos:
    case DriveTarget::linux:
    case DriveTarget::fat32:
        return true;
    }
    return false;
}

[[nodiscard]] bool target_is_case_insensitive(DriveTarget target) noexcept {
    return target != DriveTarget::linux;
}

[[nodiscard]] std::size_t path_depth(const std::filesystem::path& path) {
    return static_cast<std::size_t>(std::distance(path.begin(), path.end()));
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    return utility::to_utf8(path.generic_u8string());
}

[[nodiscard]] bool utf8_sequence_width(std::string_view text, std::size_t offset, std::size_t& width) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first <= 0x7fU) {
        width = 1U;
        return true;
    }
    std::size_t expected = 0U;
    unsigned char second_min = 0x80U;
    unsigned char second_max = 0xbfU;
    if (first >= 0xc2U && first <= 0xdfU) {
        expected = 2U;
    } else if (first == 0xe0U) {
        expected = 3U;
        second_min = 0xa0U;
    } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
        expected = 3U;
    } else if (first == 0xedU) {
        expected = 3U;
        second_max = 0x9fU;
    } else if (first == 0xf0U) {
        expected = 4U;
        second_min = 0x90U;
    } else if (first >= 0xf1U && first <= 0xf3U) {
        expected = 4U;
    } else if (first == 0xf4U) {
        expected = 4U;
        second_max = 0x8fU;
    } else {
        return false;
    }
    if (expected > text.size() - offset) {
        return false;
    }
    const auto second = static_cast<unsigned char>(text[offset + 1U]);
    if (second < second_min || second > second_max) {
        return false;
    }
    for (std::size_t index = 2U; index < expected; ++index) {
        if ((static_cast<unsigned char>(text[offset + index]) & 0xc0U) != 0x80U) {
            return false;
        }
    }
    width = expected;
    return true;
}

[[nodiscard]] std::string escape_invalid_utf8(std::string_view input, bool& changed) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(input.size());
    std::size_t offset = 0U;
    while (offset < input.size()) {
        std::size_t width = 0U;
        if (utf8_sequence_width(input, offset, width)) {
            result.append(input.substr(offset, width));
            offset += width;
            continue;
        }
        const auto byte = static_cast<unsigned char>(input[offset]);
        result.append("_x");
        result.push_back(kHex[byte >> 4U]);
        result.push_back(kHex[byte & 0x0fU]);
        changed = true;
        ++offset;
    }
    return result;
}

[[nodiscard]] std::string display_path(std::string_view input) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(input.size());
    std::size_t offset = 0U;
    while (offset < input.size()) {
        std::size_t width = 0U;
        if (utf8_sequence_width(input, offset, width)) {
            result.append(input.substr(offset, width));
            offset += width;
            continue;
        }
        const auto byte = static_cast<unsigned char>(input[offset]);
        result.append("\\x");
        result.push_back(kHex[byte >> 4U]);
        result.push_back(kHex[byte & 0x0fU]);
        ++offset;
    }
    return result;
}

[[nodiscard]] OperationResult<std::string> normalize_nfc(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return error(OperationErrorCode::invalid_input, "A filename exceeds the Unicode normalization limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::invalid_input, "A filename is not valid UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_utf16_length, text.data(),
                  static_cast<std::int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::invalid_input, "A filename is not valid UTF-8.");
    }

    status = U_ZERO_ERROR;
    const UNormalizer2* normalizer = unorm2_getNFCInstance(&status);
    if (U_FAILURE(status) || normalizer == nullptr) {
        return error(OperationErrorCode::internal_error, "Unicode normalization could not be initialized.");
    }
    status = U_ZERO_ERROR;
    const std::int32_t normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A filename could not be normalized to Unicode NFC.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> normalized(static_cast<std::size_t>(normalized_length) + 1U);
    const std::int32_t actual_normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, normalized.data(),
                         static_cast<std::int32_t>(normalized.size()), &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A filename could not be normalized to Unicode NFC.");
    }

    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, normalized.data(), actual_normalized_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be encoded as UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length) + 1U, '\0');
    std::int32_t actual_utf8_length = 0;
    u_strToUTF8(result.data(), static_cast<std::int32_t>(result.size()), &actual_utf8_length,
                normalized.data(), actual_normalized_length, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be encoded as UTF-8.");
    }
    result.resize(static_cast<std::size_t>(actual_utf8_length));
    return result;
}

[[nodiscard]] OperationResult<std::string> unicode_casefold(std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return error(OperationErrorCode::invalid_input, "A filename exceeds the Unicode case-fold limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be converted for case folding.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_utf16_length, text.data(),
                  static_cast<std::int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be converted for case folding.");
    }
    status = U_ZERO_ERROR;
    const std::int32_t folded_length =
        u_strFoldCase(nullptr, 0, utf16.data(), actual_utf16_length, U_FOLD_CASE_DEFAULT, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be case folded.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> folded(static_cast<std::size_t>(folded_length) + 1U);
    const std::int32_t actual_folded_length =
        u_strFoldCase(folded.data(), static_cast<std::int32_t>(folded.size()), utf16.data(), actual_utf16_length,
                      U_FOLD_CASE_DEFAULT, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A normalized filename could not be case folded.");
    }
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, folded.data(), actual_folded_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A case-folded filename could not be encoded as UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length) + 1U, '\0');
    std::int32_t actual_utf8_length = 0;
    u_strToUTF8(result.data(), static_cast<std::int32_t>(result.size()), &actual_utf8_length,
                folded.data(), actual_folded_length, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "A case-folded filename could not be encoded as UTF-8.");
    }
    result.resize(static_cast<std::size_t>(actual_utf8_length));
    return normalize_nfc(result);
}

[[nodiscard]] std::vector<std::size_t> utf8_boundaries(std::string_view text) {
    std::vector<std::size_t> boundaries;
    boundaries.reserve(text.size() + 1U);
    boundaries.push_back(0U);
    std::size_t offset = 0U;
    while (offset < text.size()) {
        std::size_t width = 0U;
        if (!utf8_sequence_width(text, offset, width)) {
            return {};
        }
        offset += width;
        boundaries.push_back(offset);
    }
    return boundaries;
}

[[nodiscard]] std::string_view utf8_prefix(std::string_view text, const std::vector<std::size_t>& boundaries,
                                           std::size_t code_points) noexcept {
    return text.substr(0U, boundaries[code_points]);
}

[[nodiscard]] std::string_view utf8_suffix(std::string_view text, const std::vector<std::size_t>& boundaries,
                                           std::size_t code_points) noexcept {
    return text.substr(boundaries[boundaries.size() - 1U - code_points]);
}

[[nodiscard]] std::pair<std::string, std::string> split_extension(std::string value) {
    const auto dot = value.find_last_of('.');
    if (dot == std::string::npos || dot == 0U || dot + 1U == value.size()) {
        return {std::move(value), {}};
    }
    return {value.substr(0U, dot), value.substr(dot)};
}

[[nodiscard]] bool is_windows_target(DriveTarget target) noexcept {
    return target == DriveTarget::windows || target == DriveTarget::fat32;
}

[[nodiscard]] bool invalid_filename_byte(unsigned char byte, DriveTarget target) noexcept {
    if (byte == 0U || byte == static_cast<unsigned char>('/')) {
        return true;
    }
    if (!is_windows_target(target)) {
        return false;
    }
    constexpr std::string_view kWindowsInvalid{"<>:\"|?*\\/"};
    return byte < 0x20U || kWindowsInvalid.find(static_cast<char>(byte)) != std::string_view::npos;
}

void sanitize_filename_part(std::string& part, DriveTarget target, std::set<std::string>& reasons) {
    bool changed = false;
    for (char& character : part) {
        if (invalid_filename_byte(static_cast<unsigned char>(character), target)) {
            character = '_';
            changed = true;
        }
    }
    if (changed) {
        reasons.insert("invalid_character_replaced");
    }
}

[[nodiscard]] OperationResult<PreparedComponent> prepare_component(std::string_view source,
                                                                   DriveTarget target) {
    PreparedComponent result;
    bool invalid_utf8 = false;
    const std::string escaped = escape_invalid_utf8(source, invalid_utf8);
    if (invalid_utf8) {
        result.reasons.insert("invalid_utf8_escaped");
    }
    auto normalized_result = normalize_nfc(escaped);
    if (std::holds_alternative<OperationError>(normalized_result)) {
        return std::get<OperationError>(normalized_result);
    }
    std::string normalized = std::get<std::string>(std::move(normalized_result));
    if (normalized != escaped) {
        result.reasons.insert("unicode_normalized_nfc");
    }
    result.normalized_source = normalized;

    if (is_windows_target(target)) {
        while (!normalized.empty() && (normalized.back() == '.' || normalized.back() == ' ')) {
            normalized.pop_back();
            result.reasons.insert("trailing_dot_or_space_removed");
        }
    }
    auto [stem, extension] = split_extension(std::move(normalized));
    sanitize_filename_part(stem, target, result.reasons);
    sanitize_filename_part(extension, target, result.reasons);
    if (stem.empty() && extension.empty()) {
        stem = "_";
        result.reasons.insert("empty_name_replaced");
    }
    if (stem.empty() && !extension.empty()) {
        // Keep a visible base even for names that begin with a dot.
        stem = "_";
        result.reasons.insert("empty_name_replaced");
    }

    result.stem = std::move(stem);
    result.extension = std::move(extension);
    return result;
}

[[nodiscard]] std::filesystem::path join_relative(std::string_view parent, std::string_view filename) {
    auto result = parent.empty() ? std::filesystem::path{} : std::filesystem::u8path(parent);
    result /= std::filesystem::u8path(filename);
    return result;
}

[[nodiscard]] std::vector<DrivePreflightIssue> validate_candidate(std::string_view parent,
                                                                  std::string_view filename,
                                                                  const DrivePreflightOptions& rules) {
    return validate_filename(join_relative(parent, filename), rules);
}

[[nodiscard]] bool has_code(const std::vector<DrivePreflightIssue>& issues, std::string_view code) {
    return std::any_of(issues.begin(), issues.end(), [code](const DrivePreflightIssue& issue) {
        return issue.code == code;
    });
}

[[nodiscard]] OperationResult<FittedComponent> fit_component(const PreparedComponent& prepared,
                                                             std::string_view parent,
                                                             std::string_view suffix,
                                                             const DrivePreflightOptions& rules) {
    std::string stem = prepared.stem;
    std::string extension = prepared.extension;
    std::set<std::string> reasons = prepared.reasons;

    // Reuse the shared filename validator to identify reserved device names before fitting lengths.
    std::string candidate = stem + std::string{suffix} + extension;
    auto issues = validate_candidate(parent, candidate, rules);
    if (has_code(issues, "reserved_windows_name")) {
        stem.insert(stem.begin(), '_');
        reasons.insert("reserved_windows_name_corrected");
        candidate = stem + std::string{suffix} + extension;
        issues = validate_candidate(parent, candidate, rules);
    }

    if (has_code(issues, "invalid_windows_character")) {
        sanitize_filename_part(stem, rules.target, reasons);
        sanitize_filename_part(extension, rules.target, reasons);
        candidate = stem + std::string{suffix} + extension;
        issues = validate_candidate(parent, candidate, rules);
    }
    if (has_code(issues, "trailing_dot_or_space")) {
        while (!candidate.empty() && (candidate.back() == '.' || candidate.back() == ' ')) {
            candidate.pop_back();
        }
        if (candidate.size() >= stem.size() + suffix.size()) {
            extension.clear();
            stem = candidate.substr(0U, candidate.size() - suffix.size());
        }
        reasons.insert("trailing_dot_or_space_removed");
        issues = validate_candidate(parent, candidate, rules);
    }

    if (issues.empty()) {
        return FittedComponent{std::move(candidate), std::move(reasons)};
    }
    if (!std::all_of(issues.begin(), issues.end(), [](const DrivePreflightIssue& issue) {
            return issue.code == "filename_too_long" || issue.code == "path_too_long";
        })) {
        return error(OperationErrorCode::invalid_input, "A filename could not be made safe for the selected target.");
    }

    const auto stem_boundaries = utf8_boundaries(stem);
    const auto extension_body = extension.size() > 1U ? std::string_view{extension}.substr(1U) : std::string_view{};
    const auto extension_boundaries = utf8_boundaries(extension_body);
    if (stem_boundaries.empty() || extension_boundaries.empty()) {
        return error(OperationErrorCode::internal_error, "A normalized filename has invalid UTF-8 boundaries.");
    }

    const auto candidate_at = [&](std::size_t stem_codepoints, std::string_view extension_value) {
        auto prefix = utf8_prefix(stem, stem_boundaries, stem_codepoints);
        std::string base{prefix};
        if (base.empty()) {
            base = "_";
        }
        return base + std::string{suffix} + std::string{extension_value};
    };
    const auto largest_valid_stem = [&](std::string_view extension_value) -> std::optional<std::size_t> {
        std::size_t low = 0U;
        std::size_t high = stem_boundaries.size() - 1U;
        std::optional<std::size_t> best;
        while (low <= high) {
            const std::size_t middle = low + (high - low) / 2U;
            const auto name = candidate_at(middle, extension_value);
            const auto candidate_issues = validate_candidate(parent, name, rules);
            const bool valid = candidate_issues.empty();
            if (valid) {
                best = middle;
                low = middle + 1U;
            } else {
                if (middle == 0U) {
                    break;
                }
                high = middle - 1U;
            }
        }
        return best;
    };

    auto fit = largest_valid_stem(extension);
    if (fit.has_value()) {
        candidate = candidate_at(*fit, extension);
        if (*fit < stem_boundaries.size() - 1U) {
            reasons.insert("name_shortened");
        }
        return FittedComponent{std::move(candidate), std::move(reasons)};
    }

    // Preserve the end of an unusually long extension as a last resort (for example, keep .gz).
    std::optional<std::size_t> extension_tail_length;
    const std::size_t extension_codepoints = extension_boundaries.empty() ? 0U : extension_boundaries.size() - 1U;
    std::size_t low = 0U;
    std::size_t high = extension_codepoints;
    while (low <= high) {
        const std::size_t middle = low + (high - low) / 2U;
        std::string extension_value;
        if (middle > 0U) {
            extension_value = "." + std::string{utf8_suffix(extension_body, extension_boundaries, middle)};
        }
        const auto possible_stem = largest_valid_stem(extension_value);
        if (possible_stem.has_value()) {
            extension_tail_length = middle;
            candidate = candidate_at(*possible_stem, extension_value);
            low = middle + 1U;
        } else {
            if (middle == 0U) {
                break;
            }
            high = middle - 1U;
        }
    }
    if (!extension_tail_length.has_value()) {
        return error(OperationErrorCode::invalid_input,
                     "The selected path limit cannot fit a safe replacement while preserving the directory path.");
    }
    reasons.insert("name_shortened");
    reasons.insert("extension_shortened");
    return FittedComponent{std::move(candidate), std::move(reasons)};
}

[[nodiscard]] OperationResult<std::string> collision_key(std::string_view filename, DriveTarget target) {
    auto normalized = normalize_nfc(filename);
    if (std::holds_alternative<OperationError>(normalized)) {
        return std::get<OperationError>(normalized);
    }
    std::string value = std::get<std::string>(std::move(normalized));
    if (target_is_case_insensitive(target)) {
        return unicode_casefold(value);
    }
    return value;
}

[[nodiscard]] bool is_reparse_point(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] OperationResult<bool> collect_entries(const std::filesystem::path& root,
                                                    const FilenamePortabilityOptions& options,
                                                    std::vector<DirectoryEntry>& entries,
                                                    std::size_t& files_scanned,
                                                    std::size_t& directories_scanned,
                                                    std::size_t& symbolic_links_not_followed,
                                                    std::stop_token cancellation) {
    std::error_code ec;
    const auto root_status = std::filesystem::symlink_status(root, ec);
    if (ec) {
        return error(ec == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                        : OperationErrorCode::io_error,
                     "The selected directory could not be inspected.");
    }
    if (!std::filesystem::is_directory(root_status) || std::filesystem::is_symlink(root_status) ||
        is_reparse_point(root)) {
        return error(OperationErrorCode::invalid_input,
                     "The selected path must be a directory and cannot be a symbolic link or reparse point.");
    }
    const auto canonical_root = std::filesystem::canonical(root, ec);
    if (ec) {
        return error(OperationErrorCode::io_error, "The selected directory could not be resolved safely.");
    }
    std::filesystem::recursive_directory_iterator iterator(canonical_root,
                                                           std::filesystem::directory_options::none, ec);
    if (ec) {
        return error(ec == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                        : OperationErrorCode::io_error,
                     "The selected directory could not be enumerated.");
    }
    const std::filesystem::recursive_directory_iterator end;
    std::size_t total_path_bytes = 0U;
    while (iterator != end) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "The filename portability scan was cancelled.");
        }
        if (entries.size() >= options.maximum_entries) {
            return error(OperationErrorCode::invalid_input, "The selected directory contains too many entries.");
        }
        const auto full_path = iterator->path();
        const auto relative = full_path.lexically_relative(canonical_root);
        if (relative.empty() || path_depth(relative) > kMaximumDirectoryDepth) {
            iterator.disable_recursion_pending();
            return error(OperationErrorCode::invalid_input, "A directory path is empty or nested too deeply.");
        }
        const auto relative_utf8 = path_utf8(relative);
        if (relative_utf8.size() > options.maximum_relative_path_bytes ||
            relative_utf8.size() > kFilenamePortabilityMaximumPathBytes) {
            iterator.disable_recursion_pending();
            return error(OperationErrorCode::invalid_input, "A relative path exceeds the configured byte limit.");
        }
        if (relative_utf8.size() > options.maximum_total_path_bytes -
                                       std::min(options.maximum_total_path_bytes, total_path_bytes)) {
            return error(OperationErrorCode::invalid_input, "The scanned paths exceed the configured aggregate byte limit.");
        }
        total_path_bytes += relative_utf8.size();
        const auto status = std::filesystem::symlink_status(full_path, ec);
        if (ec) {
            return error(ec == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                            : OperationErrorCode::io_error,
                         "An entry could not be inspected without following links.");
        }
        const bool symlink = std::filesystem::is_symlink(status) || is_reparse_point(full_path);
        const bool directory = !symlink && std::filesystem::is_directory(status);
        if (symlink) {
            ++symbolic_links_not_followed;
            iterator.disable_recursion_pending();
        }
        if (directory) {
            ++directories_scanned;
        } else {
            ++files_scanned;
        }
        const std::string filename = utility::to_utf8(relative.filename().u8string());
        if (filename.empty() || filename.size() > kFilenamePortabilityMaximumComponentBytes) {
            return error(OperationErrorCode::invalid_input, "A filename component is empty or exceeds its hard byte limit.");
        }
        entries.push_back(DirectoryEntry{relative, relative.parent_path(), filename, display_path(relative_utf8),
                                         directory, symlink});
        iterator.increment(ec);
        if (ec) {
            return error(ec == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                            : OperationErrorCode::io_error,
                         "The selected directory could not be scanned completely.");
        }
    }
    return true;
}

[[nodiscard]] OperationResult<FilenamePortabilityReport>
build_report(const std::vector<DirectoryEntry>& entries, const FilenamePortabilityOptions& options,
             std::size_t files_scanned, std::size_t directories_scanned,
             std::size_t symbolic_links_not_followed, std::stop_token cancellation) {
    DrivePreflightOptions rules;
    rules.target = options.target;
    rules.max_path_length = options.maximum_path_length;
    rules.max_component_length = options.maximum_component_length;
    rules.max_issues = 1U;

    std::map<std::filesystem::path, std::vector<std::size_t>> children_by_parent;
    for (std::size_t index = 0U; index < entries.size(); ++index) {
        children_by_parent[entries[index].original_parent].push_back(index);
    }
    std::vector<std::filesystem::path> parents;
    parents.reserve(children_by_parent.size());
    for (const auto& [parent, children] : children_by_parent) {
        (void)children;
        parents.push_back(parent);
    }
    std::sort(parents.begin(), parents.end(), [](const auto& left, const auto& right) {
        const auto left_depth = path_depth(left);
        const auto right_depth = path_depth(right);
        if (left_depth != right_depth) {
            return left_depth < right_depth;
        }
        return left.native() < right.native();
    });

    FilenamePortabilityReport report;
    report.target = options.target;
    report.entries_scanned = entries.size();
    report.files_scanned = files_scanned;
    report.directories_scanned = directories_scanned;
    report.symbolic_links_not_followed = symbolic_links_not_followed;
    std::map<std::filesystem::path, std::string> proposed_directories;
    std::size_t output_bytes = sizeof(FilenamePortabilityReport);

    for (const auto& source_parent : parents) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "The filename portability scan was cancelled.");
        }
        std::string proposed_parent;
        if (!source_parent.empty()) {
            const auto mapped_parent = proposed_directories.find(source_parent);
            if (mapped_parent == proposed_directories.end()) {
                return error(OperationErrorCode::internal_error,
                             "The filename preview could not resolve a parent directory.");
            }
            proposed_parent = mapped_parent->second;
        }

        auto children = children_by_parent.at(source_parent);
        std::sort(children.begin(), children.end(), [&entries](std::size_t left, std::size_t right) {
            return entries[left].original_name < entries[right].original_name;
        });

        std::vector<std::optional<PreparedComponent>> prepared(children.size());
        std::vector<std::optional<FittedComponent>> base_fits(children.size());
        std::vector<bool> is_keeper(children.size(), false);
        std::map<std::string, std::string> occupied;
        std::map<std::string, BaseOwner> base_owner;
        std::map<std::string, std::uint32_t> next_suffix;

        for (std::size_t local = 0U; local < children.size(); ++local) {
            const auto& entry = entries[children[local]];
            auto prepared_result = prepare_component(entry.original_name, options.target);
            if (std::holds_alternative<OperationError>(prepared_result)) {
                return std::get<OperationError>(prepared_result);
            }
            prepared[local] = std::get<PreparedComponent>(std::move(prepared_result));
            auto fit_result = fit_component(*prepared[local], proposed_parent, {}, rules);
            if (std::holds_alternative<OperationError>(fit_result)) {
                return std::get<OperationError>(fit_result);
            }
            base_fits[local] = std::get<FittedComponent>(std::move(fit_result));
            auto key_result = collision_key(base_fits[local]->value, options.target);
            if (std::holds_alternative<OperationError>(key_result)) {
                return std::get<OperationError>(key_result);
            }
            const std::string key = std::get<std::string>(std::move(key_result));
            base_owner.try_emplace(key, BaseOwner{entry.original_name, prepared[local]->normalized_source,
                                                  prepared[local]->reasons.contains("invalid_utf8_escaped")});
        }

        // Give an already safe, already normalized name first claim on its destination key. This
        // keeps the stable spelling when an NFC or case-fold collision needs to be resolved.
        for (std::size_t local = 0U; local < children.size(); ++local) {
            const auto& entry = entries[children[local]];
            const auto& base = *base_fits[local];
            if (base.value != entry.original_name || !validate_candidate(proposed_parent, entry.original_name, rules).empty()) {
                continue;
            }
            auto key_result = collision_key(base.value, options.target);
            if (std::holds_alternative<OperationError>(key_result)) {
                return std::get<OperationError>(key_result);
            }
            const std::string key = std::get<std::string>(std::move(key_result));
            if (occupied.try_emplace(key, entry.original_name).second) {
                is_keeper[local] = true;
            }
        }

        for (std::size_t local = 0U; local < children.size(); ++local) {
            if (cancellation.stop_requested()) {
                return error(OperationErrorCode::cancelled, "The filename portability scan was cancelled.");
            }
            const auto& entry = entries[children[local]];
            FittedComponent assigned = *base_fits[local];
            auto key_result = collision_key(assigned.value, options.target);
            if (std::holds_alternative<OperationError>(key_result)) {
                return std::get<OperationError>(key_result);
            }
            std::string key = std::get<std::string>(std::move(key_result));
            const std::string base_key = key;
            if (!is_keeper[local]) {
                const auto occupied_name = occupied.find(key);
                if (occupied_name != occupied.end()) {
                    const auto owner = base_owner.find(key);
                    if (owner != base_owner.end()) {
                        if (!owner->second.invalid_utf8_escaped &&
                            !prepared[local]->reasons.contains("invalid_utf8_escaped") &&
                            owner->second.normalized == prepared[local]->normalized_source &&
                            owner->second.original != entry.original_name) {
                            assigned.reasons.insert("unicode_normalization_collision");
                        } else if (target_is_case_insensitive(options.target)) {
                            assigned.reasons.insert("case_collision");
                        } else {
                            assigned.reasons.insert("normalized_name_collision");
                        }
                    }
                    assigned.reasons.insert("collision_resolved");
                    std::uint32_t suffix_number = 2U;
                    const auto previous = next_suffix.find(key);
                    if (previous != next_suffix.end()) {
                        suffix_number = previous->second;
                    }
                    bool found = false;
                    const std::uint64_t attempts_limit = static_cast<std::uint64_t>(children.size()) + 2U;
                    for (std::uint64_t attempt = 0U; attempt < attempts_limit; ++attempt) {
                        const std::string suffix = " (" + std::to_string(suffix_number) + ")";
                        auto suffixed_result = fit_component(*prepared[local], proposed_parent, suffix, rules);
                        if (std::holds_alternative<OperationError>(suffixed_result)) {
                            return std::get<OperationError>(suffixed_result);
                        }
                        auto suffixed = std::get<FittedComponent>(std::move(suffixed_result));
                        auto suffixed_key_result = collision_key(suffixed.value, options.target);
                        if (std::holds_alternative<OperationError>(suffixed_key_result)) {
                            return std::get<OperationError>(suffixed_key_result);
                        }
                        key = std::get<std::string>(std::move(suffixed_key_result));
                        if (!occupied.contains(key)) {
                            assigned.value = std::move(suffixed.value);
                            assigned.reasons.insert(suffixed.reasons.begin(), suffixed.reasons.end());
                            occupied.emplace(key, entry.original_name);
                            found = true;
                            ++suffix_number;
                            break;
                        }
                        if (suffix_number == std::numeric_limits<std::uint32_t>::max()) {
                            break;
                        }
                        ++suffix_number;
                    }
                    if (!found) {
                        return error(OperationErrorCode::invalid_input,
                                     "A collision-free replacement could not be created within the configured limits.");
                    }
                    next_suffix[base_key] = suffix_number;
                } else {
                    occupied.emplace(key, entry.original_name);
                }
            }

            const std::string proposed_path = path_utf8(join_relative(proposed_parent, assigned.value));
            if (proposed_path.size() > options.maximum_relative_path_bytes ||
                proposed_path.size() > kFilenamePortabilityMaximumPathBytes) {
                return error(OperationErrorCode::invalid_input, "A proposed relative path exceeds its byte limit.");
            }
            if (entry.is_directory) {
                proposed_directories.insert_or_assign(entry.relative_path, proposed_path);
            }
            if (entry.display_path != proposed_path) {
                if (report.changes.size() >= options.maximum_findings) {
                    return error(OperationErrorCode::invalid_input, "The filename preview contains too many changes.");
                }
                auto reasons = std::move(assigned.reasons);
                if (entry.relative_path.parent_path() != source_parent ||
                    display_path(path_utf8(source_parent)) != proposed_parent) {
                    reasons.insert("parent_directory_renamed");
                }
                if (reasons.empty()) {
                    reasons.insert("target_path_changed");
                }
                std::size_t change_bytes = sizeof(FilenamePortabilityChange) +
                                           reasons.size() * sizeof(std::string) + entry.display_path.size() +
                                           proposed_path.size();
                for (const auto& reason : reasons) {
                    if (reason.size() > std::numeric_limits<std::size_t>::max() - change_bytes) {
                        return error(OperationErrorCode::invalid_input, "The filename preview exceeds its output limit.");
                    }
                    change_bytes += reason.size();
                }
                if (change_bytes > options.maximum_output_bytes -
                                       std::min(options.maximum_output_bytes, output_bytes)) {
                    return error(OperationErrorCode::invalid_input, "The filename preview exceeds its output limit.");
                }
                output_bytes += change_bytes;
                report.changes.push_back(FilenamePortabilityChange{
                    entry.display_path, proposed_path, entry.is_directory, entry.is_symbolic_link,
                    std::vector<std::string>(reasons.begin(), reasons.end())});
            }
        }
    }
    return report;
}

[[nodiscard]] OperationResult<bool> validate_options(const FilenamePortabilityOptions& options) {
    if (!target_is_valid(options.target) || options.maximum_component_length == 0U ||
        options.maximum_component_length > kFilenamePortabilityMaximumComponentBytes || options.maximum_entries == 0U ||
        options.maximum_entries > kFilenamePortabilityMaximumEntries ||
        options.maximum_relative_path_bytes == 0U ||
        options.maximum_relative_path_bytes > kFilenamePortabilityMaximumPathBytes ||
        options.maximum_total_path_bytes == 0U ||
        options.maximum_total_path_bytes > kFilenamePortabilityMaximumTotalPathBytes ||
        options.maximum_findings == 0U || options.maximum_findings > kFilenamePortabilityMaximumFindings ||
        options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kFilenamePortabilityMaximumOutputBytes ||
        options.maximum_output_bytes < sizeof(FilenamePortabilityReport) ||
        options.maximum_path_length > kFilenamePortabilityMaximumPathBytes) {
        return error(OperationErrorCode::invalid_input, "Filename portability limits or target are invalid.");
    }
    return true;
}

} // namespace

OperationResult<FilenameCollisionKeys> filename_collision_keys(std::string_view filename, DriveTarget target) {
    if (!target_is_valid(target) || filename.empty() ||
        filename.size() > kFilenamePortabilityMaximumComponentBytes) {
        return error(OperationErrorCode::invalid_input, "A filename or target profile is invalid.");
    }
    bool invalid_utf8 = false;
    const std::string escaped = escape_invalid_utf8(filename, invalid_utf8);
    (void)invalid_utf8;
    auto normalized_result = normalize_nfc(escaped);
    if (std::holds_alternative<OperationError>(normalized_result)) {
        return std::get<OperationError>(normalized_result);
    }
    auto normalized = std::get<std::string>(std::move(normalized_result));
    std::string target_key = normalized;
    if (is_windows_target(target)) {
        while (!target_key.empty() && (target_key.back() == '.' || target_key.back() == ' ')) {
            target_key.pop_back();
        }
    }
    if (target_is_case_insensitive(target)) {
        auto folded_result = unicode_casefold(target_key);
        if (std::holds_alternative<OperationError>(folded_result)) {
            return std::get<OperationError>(std::move(folded_result));
        }
        target_key = std::get<std::string>(std::move(folded_result));
    }
    return FilenameCollisionKeys{std::move(normalized), std::move(target_key)};
}

OperationResult<FilenamePortabilityReport>
preview_filename_portability(const std::filesystem::path& root, const FilenamePortabilityOptions& options,
                             std::stop_token cancellation) {
    const auto options_valid = validate_options(options);
    if (std::holds_alternative<OperationError>(options_valid)) {
        return std::get<OperationError>(options_valid);
    }
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "The filename portability scan was cancelled.");
    }
    std::vector<DirectoryEntry> entries;
    entries.reserve(std::min<std::size_t>(options.maximum_entries, 4'096U));
    std::size_t files_scanned = 0U;
    std::size_t directories_scanned = 0U;
    std::size_t symbolic_links_not_followed = 0U;
    const auto collected = collect_entries(root, options, entries, files_scanned, directories_scanned,
                                           symbolic_links_not_followed, cancellation);
    if (std::holds_alternative<OperationError>(collected)) {
        return std::get<OperationError>(collected);
    }
    return build_report(entries, options, files_scanned, directories_scanned,
                        symbolic_links_not_followed, cancellation);
}

} // namespace nudglet::diagnostics
