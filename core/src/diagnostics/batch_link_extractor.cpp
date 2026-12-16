// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/batch_link_extractor.h"

#include "nudglet/diagnostics/link_rescue.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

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

constexpr std::size_t kCancellationInterval = 4'096U;
constexpr std::size_t kReadChunkBytes = 32U << 10U;
constexpr std::array<std::string_view, 38U> kSupportedExtensions{
    ".txt",  ".md",  ".markdown", ".rst",  ".adoc",       ".log", ".json", ".jsonc", ".yaml", ".yml",
    ".toml", ".ini", ".cfg",      ".conf", ".properties", ".xml", ".html", ".htm",   ".csv",  ".tsv",
    ".js",   ".jsx", ".ts",       ".tsx",  ".css",        ".py",  ".c",    ".cc",    ".cpp",  ".h",
    ".hpp",  ".rs",  ".go",       ".java", ".sql",        ".sh",  ".ps1",  ".bat"};

struct FileReadResult {
    std::optional<OperationErrorCode> failure;
    std::string bytes;
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] unsigned char ascii_lower(unsigned char byte) noexcept {
    return byte >= 'A' && byte <= 'Z' ? static_cast<unsigned char>(byte + ('a' - 'A')) : byte;
}

[[nodiscard]] bool is_ascii_alphanumeric(unsigned char byte) noexcept {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9');
}

[[nodiscard]] bool valid_utf8(std::string_view text, std::stop_token cancellation) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xbfU;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
        } else if (first == 0xe0U) {
            width = 3U;
            minimum_second = 0xa0U;
        } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
            width = 3U;
        } else if (first == 0xedU) {
            width = 3U;
            maximum_second = 0x9fU;
        } else if (first == 0xf0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xf1U && first <= 0xf3U) {
            width = 4U;
        } else if (first == 0xf4U) {
            width = 4U;
            maximum_second = 0x8fU;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < minimum_second || second > maximum_second) {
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

[[nodiscard]] bool contains_binary_control(std::string_view text) noexcept {
    for (const char byte : text) {
        const auto value = static_cast<unsigned char>(byte);
        if (value == 0U || value < 0x09U || (value > 0x0dU && value < 0x20U)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool starts_with_ascii_case_insensitive(std::string_view text, std::size_t offset,
                                                      std::string_view prefix) noexcept {
    if (offset > text.size() || prefix.size() > text.size() - offset) {
        return false;
    }
    for (std::size_t index = 0U; index < prefix.size(); ++index) {
        if (ascii_lower(static_cast<unsigned char>(text[offset + index])) !=
            ascii_lower(static_cast<unsigned char>(prefix[index]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_candidate_boundary_before(std::string_view text, std::size_t offset) noexcept {
    if (offset == 0U) {
        return true;
    }
    const auto previous = static_cast<unsigned char>(text[offset - 1U]);
    return !is_ascii_alphanumeric(previous) && previous != '_' && previous != '-' && previous != '.' &&
           previous != '+';
}

[[nodiscard]] bool is_candidate_delimiter(unsigned char byte) noexcept {
    return byte <= 0x20U || byte == 0x7fU || byte == '<' || byte == '>' || byte == '"' || byte == '\'';
}

[[nodiscard]] bool is_trailing_sentence_punctuation(unsigned char byte) noexcept {
    return byte == '.' || byte == ',' || byte == ';' || byte == ':' || byte == '!' || byte == '?';
}

[[nodiscard]] std::size_t trim_url_end(std::string_view text, std::size_t begin, std::size_t end,
                                       std::stop_token cancellation, bool& was_cancelled) noexcept {
    std::size_t parentheses_open = 0U;
    std::size_t parentheses_close = 0U;
    std::size_t brackets_open = 0U;
    std::size_t brackets_close = 0U;
    std::size_t braces_open = 0U;
    std::size_t braces_close = 0U;
    for (std::size_t index = begin; index < end; ++index) {
        if (((index - begin) & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return begin;
        }
        switch (text[index]) {
        case '(':
            ++parentheses_open;
            break;
        case ')':
            ++parentheses_close;
            break;
        case '[':
            ++brackets_open;
            break;
        case ']':
            ++brackets_close;
            break;
        case '{':
            ++braces_open;
            break;
        case '}':
            ++braces_close;
            break;
        default:
            break;
        }
    }
    while (end > begin) {
        const auto last = static_cast<unsigned char>(text[end - 1U]);
        if (is_trailing_sentence_punctuation(last)) {
            --end;
            continue;
        }
        if (last == ')' && parentheses_close > parentheses_open) {
            --parentheses_close;
            --end;
            continue;
        }
        if (last == ']' && brackets_close > brackets_open) {
            --brackets_close;
            --end;
            continue;
        }
        if (last == '}' && braces_close > braces_open) {
            --braces_close;
            --end;
            continue;
        }
        break;
    }
    return end;
}

[[nodiscard]] bool supported_file_extension(const std::filesystem::path& path) {
    const auto extension_u8 = path.extension().generic_u8string();
    std::string extension(reinterpret_cast<const char*>(extension_u8.data()), extension_u8.size());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](char byte) {
        return static_cast<char>(ascii_lower(static_cast<unsigned char>(byte)));
    });
    return std::find(kSupportedExtensions.begin(), kSupportedExtensions.end(), extension) !=
           kSupportedExtensions.end();
}

[[nodiscard]] std::string path_as_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

#if defined(_WIN32)
[[nodiscard]] FileReadResult read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                               std::stop_token cancellation) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                    FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_BACKUP_SEMANTICS,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto last_error = GetLastError();
        if (last_error == ERROR_FILE_NOT_FOUND || last_error == ERROR_PATH_NOT_FOUND) {
            return {OperationErrorCode::not_found, {}};
        }
        return {last_error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                  : OperationErrorCode::io_error,
                {}};
    }
    struct HandleGuard {
        HANDLE value;
        ~HandleGuard() { CloseHandle(value); }
    } guard{handle};

    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileInformationByHandle(handle, &information) == 0) {
        return {OperationErrorCode::io_error, {}};
    }
    if (GetFileType(handle) != FILE_TYPE_DISK) {
        return {OperationErrorCode::invalid_input, {}};
    }
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return {OperationErrorCode::unsupported, {}};
    }
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        return {OperationErrorCode::invalid_input, {}};
    }
    const auto size = (static_cast<std::uint64_t>(information.nFileSizeHigh) << 32U) |
                      static_cast<std::uint64_t>(information.nFileSizeLow);
    if (size > maximum_bytes) {
        return {OperationErrorCode::invalid_input, {}};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            return {OperationErrorCode::cancelled, {}};
        }
        DWORD received = 0U;
        if (ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &received, nullptr) == 0) {
            return {OperationErrorCode::io_error, {}};
        }
        if (received == 0U) {
            break;
        }
        const auto count = static_cast<std::size_t>(received);
        if (count > maximum_bytes - bytes.size()) {
            return {OperationErrorCode::invalid_input, {}};
        }
        bytes.append(buffer.data(), count);
    }
    return {std::nullopt, std::move(bytes)};
}
#else
[[nodiscard]] FileReadResult read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                               std::stop_token cancellation) {
    int flags = O_RDONLY | O_NONBLOCK;
#if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#endif
#if defined(O_NOFOLLOW)
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        if (errno == EACCES || errno == EPERM) {
            return {OperationErrorCode::permission_denied, {}};
        }
#if defined(ELOOP)
        if (errno == ELOOP) {
            return {OperationErrorCode::unsupported, {}};
        }
#endif
        if (errno == ENOENT) {
            return {OperationErrorCode::not_found, {}};
        }
        return {OperationErrorCode::io_error, {}};
    }
    struct DescriptorGuard {
        int value;
        ~DescriptorGuard() { ::close(value); }
    } guard{descriptor};

    struct stat metadata{};
    if (::fstat(descriptor, &metadata) != 0) {
        return {OperationErrorCode::io_error, {}};
    }
    if (!S_ISREG(metadata.st_mode)) {
        return {OperationErrorCode::invalid_input, {}};
    }
    if (metadata.st_size < 0 || static_cast<std::uint64_t>(metadata.st_size) > maximum_bytes) {
        return {OperationErrorCode::invalid_input, {}};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(metadata.st_size));
    std::array<char, kReadChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            return {OperationErrorCode::cancelled, {}};
        }
        const auto received = ::read(descriptor, buffer.data(), buffer.size());
        if (received == 0) {
            break;
        }
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EACCES || errno == EPERM) {
                return {OperationErrorCode::permission_denied, {}};
            }
            return {OperationErrorCode::io_error, {}};
        }
        const auto count = static_cast<std::size_t>(received);
        if (count > maximum_bytes - bytes.size()) {
            return {OperationErrorCode::invalid_input, {}};
        }
        bytes.append(buffer.data(), count);
    }
    return {std::nullopt, std::move(bytes)};
}
#endif

[[nodiscard]] OperationResult<std::string> validate_source_name(std::string_view name) {
    if (name.empty() || name.size() > kBatchLinkMaximumSourceNameBytes ||
        name.find('\0') != std::string_view::npos || !valid_utf8(name, {})) {
        return error(OperationErrorCode::invalid_input,
                     "Source label is empty, oversized, or invalid UTF-8.");
    }
    return std::string(name);
}

[[nodiscard]] OperationResult<bool> validate_extract_options(const BatchLinkExtractOptions& options,
                                                             std::size_t source_count) {
    if (options.maximum_sources == 0U || options.maximum_sources > kBatchLinkMaximumSources ||
        options.maximum_source_bytes == 0U || options.maximum_source_bytes > kBatchLinkMaximumSourceBytes ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kBatchLinkMaximumInputBytes ||
        options.maximum_candidates == 0U || options.maximum_candidates > kBatchLinkMaximumCandidates ||
        options.maximum_urls == 0U || options.maximum_urls > kBatchLinkMaximumUrls ||
        options.maximum_result_bytes == 0U || options.maximum_result_bytes < sizeof(BatchLinkReport) ||
        options.maximum_result_bytes > kBatchLinkMaximumResultBytes ||
        source_count > options.maximum_sources) {
        return error(OperationErrorCode::invalid_input, "Batch link input limits are invalid or exceeded.");
    }
    return true;
}

struct ExtractionBuilder {
    const BatchLinkExtractOptions& options;
    std::stop_token cancellation;
    BatchLinkReport report;
    std::map<std::string, std::size_t, std::less<>> index_by_url;
    std::size_t retained_result_bytes{sizeof(BatchLinkReport)};

    [[nodiscard]] OperationResult<bool> add_source(std::string_view source_name, std::string_view text) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
        }
        auto validated_name = validate_source_name(source_name);
        if (std::holds_alternative<OperationError>(validated_name)) {
            return std::get<OperationError>(std::move(validated_name));
        }
        if (text.size() > options.maximum_source_bytes ||
            text.size() > options.maximum_input_bytes - report.input_bytes) {
            return error(OperationErrorCode::invalid_input, "Batch link input byte limit was exceeded.");
        }
        if (contains_binary_control(text)) {
            return error(OperationErrorCode::unsupported, "Binary content is not supported as text input.");
        }
        if (!valid_utf8(text, cancellation)) {
            if (cancellation.stop_requested()) {
                return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
            }
            return error(OperationErrorCode::invalid_input, "Batch link input is not valid UTF-8.");
        }

        report.input_bytes += text.size();
        ++report.sources_processed;
        for (std::size_t position = 0U; position < text.size();) {
            if ((position & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
            }
            std::size_t prefix_size = 0U;
            bool add_https = false;
            if (starts_with_ascii_case_insensitive(text, position, "https://")) {
                prefix_size = 8U;
            } else if (starts_with_ascii_case_insensitive(text, position, "http://")) {
                prefix_size = 7U;
            } else if (starts_with_ascii_case_insensitive(text, position, "www.")) {
                prefix_size = 4U;
                add_https = true;
            }
            if (prefix_size == 0U || !is_candidate_boundary_before(text, position)) {
                ++position;
                continue;
            }

            std::size_t end = position + prefix_size;
            while (end < text.size() && !is_candidate_delimiter(static_cast<unsigned char>(text[end]))) {
                if ((end & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
                }
                ++end;
            }
            bool trim_cancelled = false;
            end = trim_url_end(text, position, end, cancellation, trim_cancelled);
            if (trim_cancelled) {
                return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
            }
            ++report.candidates_seen;
            if (report.candidates_seen > options.maximum_candidates) {
                return error(OperationErrorCode::invalid_input, "Batch link candidate limit was exceeded.");
            }
            const auto candidate_length = end - position;
            if (candidate_length == 0U || candidate_length > kBatchLinkMaximumUrlBytes) {
                ++report.invalid_candidates;
                position = std::max(end, position + prefix_size);
                continue;
            }
            std::string candidate;
            candidate.reserve(candidate_length + (add_https ? 8U : 0U));
            if (add_https) {
                candidate.append("https://");
            }
            candidate.append(text.substr(position, candidate_length));
            auto cleaned = clean_link_url(candidate, {}, cancellation);
            if (std::holds_alternative<OperationError>(cleaned)) {
                if (cancellation.stop_requested()) {
                    return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
                }
                ++report.invalid_candidates;
                position = std::max(end, position + prefix_size);
                continue;
            }
            auto& clean_result = std::get<LinkRescueResult>(cleaned);
            if (clean_result.url.size() > kBatchLinkMaximumUrlBytes) {
                ++report.invalid_candidates;
                position = std::max(end, position + prefix_size);
                continue;
            }
            const auto found = index_by_url.find(clean_result.url);
            if (found != index_by_url.end()) {
                auto& entry = report.links[found->second];
                ++entry.occurrences;
                ++report.duplicates_removed;
            } else {
                if (report.links.size() >= options.maximum_urls) {
                    return error(OperationErrorCode::invalid_input, "Unique URL limit was exceeded.");
                }
                constexpr std::size_t kPerEntryOverhead =
                    2U * sizeof(BatchLinkEntry) + 4U * sizeof(void*) + 64U;
                const auto source_bytes = source_name.size();
                if (retained_result_bytes > options.maximum_result_bytes ||
                    kPerEntryOverhead > options.maximum_result_bytes - retained_result_bytes) {
                    return error(OperationErrorCode::invalid_input,
                                 "Batch link result byte limit was exceeded.");
                }
                const auto available =
                    options.maximum_result_bytes - retained_result_bytes - kPerEntryOverhead;
                if (clean_result.url.size() > available / 2U ||
                    source_bytes > available - 2U * clean_result.url.size()) {
                    return error(OperationErrorCode::invalid_input,
                                 "Batch link result byte limit was exceeded.");
                }
                retained_result_bytes += kPerEntryOverhead + 2U * clean_result.url.size() + source_bytes;
                const auto link_index = report.links.size();
                index_by_url.emplace(clean_result.url, link_index);
                report.links.push_back(
                    BatchLinkEntry{std::move(clean_result.url), 1U, std::string(source_name), position});
            }
            position = std::max(end, position + prefix_size);
        }
        return true;
    }
};

class BoundedOutput final {
  public:
    explicit BoundedOutput(std::size_t maximum) : maximum_(maximum) {
        value_.reserve(std::min(maximum, std::size_t{64U << 10U}));
    }

    [[nodiscard]] bool append(std::string_view text) {
        if (text.size() > maximum_ - value_.size()) {
            return false;
        }
        value_.append(text);
        return true;
    }

    [[nodiscard]] bool push(char byte) {
        if (value_.size() >= maximum_) {
            return false;
        }
        value_.push_back(byte);
        return true;
    }

    [[nodiscard]] bool number(std::size_t number_value) {
        std::array<char, std::numeric_limits<std::size_t>::digits10 + 2U> buffer{};
        const auto conversion = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number_value);
        return conversion.ec == std::errc{} &&
               append(
                   std::string_view(buffer.data(), static_cast<std::size_t>(conversion.ptr - buffer.data())));
    }

    [[nodiscard]] std::string take() && { return std::move(value_); }

  private:
    std::size_t maximum_;
    std::string value_;
};

[[nodiscard]] bool append_csv_field(BoundedOutput& output, std::string_view value) {
    if (!output.push('"')) {
        return false;
    }
    auto first_non_whitespace = value.begin();
    while (first_non_whitespace != value.end() &&
           (*first_non_whitespace == ' ' || *first_non_whitespace == '\t' || *first_non_whitespace == '\r' ||
            *first_non_whitespace == '\n')) {
        ++first_non_whitespace;
    }
    const bool formula_prefix = first_non_whitespace != value.end() &&
                                (*first_non_whitespace == '=' || *first_non_whitespace == '+' ||
                                 *first_non_whitespace == '-' || *first_non_whitespace == '@');
    const bool control_prefix =
        !value.empty() && (value.front() == '\t' || value.front() == '\r' || value.front() == '\n');
    if ((formula_prefix || control_prefix) && !output.push('\'')) {
        return false;
    }
    for (const char byte : value) {
        if (byte == '"' && !output.push('"')) {
            return false;
        }
        if (!output.push(byte)) {
            return false;
        }
    }
    return output.push('"');
}

[[nodiscard]] bool append_json_string(BoundedOutput& output, std::string_view value) {
    constexpr char kHex[] = "0123456789abcdef";
    if (!output.push('"')) {
        return false;
    }
    for (const char byte : value) {
        const auto value_byte = static_cast<unsigned char>(byte);
        if (value_byte == '"' || value_byte == '\\') {
            if (!output.push('\\') || !output.push(static_cast<char>(value_byte))) {
                return false;
            }
        } else if (value_byte < 0x20U) {
            const char* short_escape = nullptr;
            switch (value_byte) {
            case '\b': short_escape = "\\b"; break;
            case '\f': short_escape = "\\f"; break;
            case '\n': short_escape = "\\n"; break;
            case '\r': short_escape = "\\r"; break;
            case '\t': short_escape = "\\t"; break;
            default: break;
            }
            if (short_escape != nullptr) {
                if (!output.append(short_escape)) {
                    return false;
                }
            } else if (!output.append("\\u00") || !output.push(kHex[value_byte >> 4U]) ||
                       !output.push(kHex[value_byte & 0x0fU])) {
                return false;
            }
        } else if (!output.push(static_cast<char>(value_byte))) {
            return false;
        }
    }
    return output.push('"');
}

[[nodiscard]] OperationResult<bool> validate_report(const BatchLinkReport& report,
                                                    std::stop_token cancellation) {
    if (report.sources_processed > kBatchLinkMaximumSources ||
        report.input_bytes > kBatchLinkMaximumInputBytes ||
        report.candidates_seen > kBatchLinkMaximumCandidates ||
        report.invalid_candidates > report.candidates_seen ||
        report.duplicates_removed > report.candidates_seen || report.links.size() > kBatchLinkMaximumUrls ||
        (report.sources_processed == 0U && (report.input_bytes != 0U || report.candidates_seen != 0U))) {
        return error(OperationErrorCode::invalid_input, "Batch link report exceeds supported bounds.");
    }
    std::size_t occurrence_total = 0U;
    std::size_t retained_result_bytes = sizeof(BatchLinkReport);
    std::set<std::string, std::less<>> unique;
    for (const auto& entry : report.links) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if (entry.occurrences == 0U || report.input_bytes == 0U ||
            entry.first_byte_offset >= kBatchLinkMaximumSourceBytes ||
            entry.first_byte_offset >= report.input_bytes || entry.url.size() > kBatchLinkMaximumUrlBytes ||
            std::holds_alternative<OperationError>(validate_source_name(entry.first_source))) {
            return error(OperationErrorCode::invalid_input, "Batch link report contains an invalid entry.");
        }
        constexpr std::size_t kPerEntryOverhead = 2U * sizeof(BatchLinkEntry) + 4U * sizeof(void*) + 64U;
        if (retained_result_bytes > kBatchLinkMaximumResultBytes ||
            kPerEntryOverhead > kBatchLinkMaximumResultBytes - retained_result_bytes) {
            return error(OperationErrorCode::invalid_input, "Batch link report exceeds supported bounds.");
        }
        const auto available = kBatchLinkMaximumResultBytes - retained_result_bytes - kPerEntryOverhead;
        if (entry.url.size() > available / 2U ||
            entry.first_source.size() > available - 2U * entry.url.size()) {
            return error(OperationErrorCode::invalid_input, "Batch link report exceeds supported bounds.");
        }
        retained_result_bytes += kPerEntryOverhead + 2U * entry.url.size() + entry.first_source.size();
        auto normalized = clean_link_url(entry.url, {}, cancellation);
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if (std::holds_alternative<OperationError>(normalized) ||
            std::get<LinkRescueResult>(normalized).url != entry.url || !unique.insert(entry.url).second) {
            return error(OperationErrorCode::invalid_input, "Batch link report contains a noncanonical URL.");
        }
        if (entry.occurrences > report.candidates_seen - occurrence_total) {
            return error(OperationErrorCode::invalid_input, "Batch link report counts are inconsistent.");
        }
        occurrence_total += entry.occurrences;
    }
    if (occurrence_total != report.candidates_seen - report.invalid_candidates ||
        report.duplicates_removed != occurrence_total - report.links.size()) {
        return error(OperationErrorCode::invalid_input, "Batch link report counts are inconsistent.");
    }
    return true;
}

[[nodiscard]] OperationResult<std::string>
serialize_plain(const BatchLinkReport& report, std::size_t maximum_bytes, std::stop_token cancellation) {
    BoundedOutput output(maximum_bytes);
    for (const auto& entry : report.links) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if (!output.append(entry.url) || !output.push('\n')) {
            return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
        }
    }
    return std::move(output).take();
}

[[nodiscard]] OperationResult<std::string>
serialize_csv(const BatchLinkReport& report, std::size_t maximum_bytes, std::stop_token cancellation) {
    BoundedOutput output(maximum_bytes);
    if (!output.append("url,occurrences,first_source,first_byte_offset\r\n")) {
        return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
    }
    for (const auto& entry : report.links) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if (!append_csv_field(output, entry.url) || !output.push(',') || !output.number(entry.occurrences) ||
            !output.push(',') || !append_csv_field(output, entry.first_source) || !output.push(',') ||
            !output.number(entry.first_byte_offset) || !output.append("\r\n")) {
            return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
        }
    }
    return std::move(output).take();
}

[[nodiscard]] OperationResult<std::string>
serialize_json(const BatchLinkReport& report, std::size_t maximum_bytes, std::stop_token cancellation) {
    BoundedOutput output(maximum_bytes);
    if (!output.append("{\"sources_processed\":") || !output.number(report.sources_processed) ||
        !output.append(",\"input_bytes\":") || !output.number(report.input_bytes) ||
        !output.append(",\"candidates_seen\":") || !output.number(report.candidates_seen) ||
        !output.append(",\"invalid_candidates\":") || !output.number(report.invalid_candidates) ||
        !output.append(",\"duplicates_removed\":") || !output.number(report.duplicates_removed) ||
        !output.append(",\"links\":[")) {
        return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
    }
    bool first = true;
    for (const auto& entry : report.links) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if ((!first && !output.push(',')) || !output.append("{\"url\":") ||
            !append_json_string(output, entry.url) || !output.append(",\"occurrences\":") ||
            !output.number(entry.occurrences) || !output.append(",\"first_source\":") ||
            !append_json_string(output, entry.first_source) || !output.append(",\"first_byte_offset\":") ||
            !output.number(entry.first_byte_offset) || !output.push('}')) {
            return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
        }
        first = false;
    }
    if (!output.append("]}")) {
        return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
    }
    return std::move(output).take();
}

[[nodiscard]] OperationResult<std::string>
serialize_markdown(const BatchLinkReport& report, std::size_t maximum_bytes, std::stop_token cancellation) {
    BoundedOutput output(maximum_bytes);
    for (const auto& entry : report.links) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link export was cancelled.");
        }
        if (!output.append("- <") || !output.append(entry.url) || !output.append("> (") ||
            !output.number(entry.occurrences) ||
            !output.append(entry.occurrences == 1U ? " occurrence)\n" : " occurrences)\n")) {
            return error(OperationErrorCode::invalid_input, "Batch link export output limit was exceeded.");
        }
    }
    return std::move(output).take();
}

} // namespace

OperationResult<BatchLinkReport> extract_batch_links(std::span<const BatchLinkTextSource> sources,
                                                     const BatchLinkExtractOptions& options,
                                                     std::stop_token cancellation) {
    auto validated = validate_extract_options(options, sources.size());
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    ExtractionBuilder builder{options, cancellation};
    for (std::size_t index = 0U; index < sources.size(); ++index) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
        }
        const auto default_name = "input-" + std::to_string(index + 1U);
        const auto& source = sources[index];
        const auto source_name =
            source.name.empty() ? std::string_view(default_name) : std::string_view(source.name);
        auto added = builder.add_source(source_name, source.text);
        if (std::holds_alternative<OperationError>(added)) {
            return std::get<OperationError>(std::move(added));
        }
    }
    return std::move(builder.report);
}

OperationResult<BatchLinkReport> extract_batch_links_from_files(std::span<const std::filesystem::path> files,
                                                                const BatchLinkExtractOptions& options,
                                                                std::stop_token cancellation) {
    auto validated = validate_extract_options(options, files.size());
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    ExtractionBuilder builder{options, cancellation};
    for (const auto& file : files) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Batch link extraction was cancelled.");
        }
        if (file.empty() || file.native().size() > kBatchLinkMaximumPathBytes) {
            return error(OperationErrorCode::invalid_input, "A selected file path is empty or oversized.");
        }
        const auto source_name = path_as_utf8(file);
        if (source_name.size() > kBatchLinkMaximumPathBytes) {
            return error(OperationErrorCode::invalid_input, "A selected file path is empty or oversized.");
        }
        if (!supported_file_extension(file)) {
            return error(OperationErrorCode::unsupported,
                         "A selected file has an unsupported text extension.");
        }
        const auto remaining_total = options.maximum_input_bytes - builder.report.input_bytes;
        const auto file_limit = std::min(options.maximum_source_bytes, remaining_total);
        auto read_result = read_bounded_file(file, file_limit, cancellation);
        if (read_result.failure.has_value()) {
            if (*read_result.failure == OperationErrorCode::invalid_input) {
                return error(*read_result.failure, "A selected file is not a bounded regular file.");
            }
            if (*read_result.failure == OperationErrorCode::unsupported) {
                return error(*read_result.failure, "Symbolic links and reparse points are not supported.");
            }
            if (*read_result.failure == OperationErrorCode::not_found) {
                return error(*read_result.failure, "A selected file does not exist.");
            }
            if (*read_result.failure == OperationErrorCode::permission_denied) {
                return error(*read_result.failure, "A selected file cannot be read due to permissions.");
            }
            if (*read_result.failure == OperationErrorCode::cancelled) {
                return error(*read_result.failure, "Batch link extraction was cancelled.");
            }
            return error(OperationErrorCode::io_error, "A selected file could not be read.");
        }
        auto added = builder.add_source(source_name, read_result.bytes);
        if (std::holds_alternative<OperationError>(added)) {
            return std::get<OperationError>(std::move(added));
        }
    }
    return std::move(builder.report);
}

OperationResult<std::string> export_batch_links(const BatchLinkReport& report, BatchLinkExportFormat format,
                                                const BatchLinkExportOptions& options,
                                                std::stop_token cancellation) {
    if (options.maximum_output_bytes == 0U || options.maximum_output_bytes > kBatchLinkMaximumOutputBytes) {
        return error(OperationErrorCode::invalid_input, "Batch link export output limit is invalid.");
    }
    auto validated = validate_report(report, cancellation);
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    switch (format) {
    case BatchLinkExportFormat::plain_text:
        return serialize_plain(report, options.maximum_output_bytes, cancellation);
    case BatchLinkExportFormat::csv:
        return serialize_csv(report, options.maximum_output_bytes, cancellation);
    case BatchLinkExportFormat::json:
        return serialize_json(report, options.maximum_output_bytes, cancellation);
    case BatchLinkExportFormat::markdown:
        return serialize_markdown(report, options.maximum_output_bytes, cancellation);
    }
    return error(OperationErrorCode::unsupported, "Unknown batch link export format.");
}

std::string_view to_string(BatchLinkExportFormat format) noexcept {
    switch (format) {
    case BatchLinkExportFormat::plain_text:
        return "plain_text";
    case BatchLinkExportFormat::csv:
        return "csv";
    case BatchLinkExportFormat::json:
        return "json";
    case BatchLinkExportFormat::markdown:
        return "markdown";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
