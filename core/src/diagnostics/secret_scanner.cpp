// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/secret_scanner.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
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
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

constexpr std::string_view kRedaction = "[REDACTED]";
constexpr std::string_view kPrivateKeyRedaction = "[REDACTED PRIVATE KEY BLOCK]";
constexpr std::size_t kMaximumOptionNames = 128U;
constexpr std::size_t kMaximumOptionNameBytes = 256U;
constexpr std::size_t kMaximumIgnoredValueBytes = 4'096U;
constexpr std::size_t kSnippetContextBytes = 96U;
constexpr std::size_t kReadChunkBytes = 32U << 10U;
constexpr std::size_t kCancellationInterval = 4'096U;
constexpr std::size_t kMaximumCandidatesPerLine = 512U;

struct Candidate {
    std::size_t start{};
    std::size_t end{};
    SecretScanKind kind{SecretScanKind::credential};
    SecretScanSeverity severity{SecretScanSeverity::high};
    bool private_key_block{};
};

struct FindingSpan {
    std::size_t start{};
    std::size_t end{};
    SecretScanKind kind{SecretScanKind::credential};
    SecretScanSeverity severity{SecretScanSeverity::high};
    bool private_key_block{};
};

struct LineFinding {
    std::size_t column{};
    SecretScanKind kind{SecretScanKind::credential};
    SecretScanSeverity severity{SecretScanSeverity::high};
    std::string snippet;
};

enum class ReadStatus { ok, symbolic_link, too_large, permission_denied, unreadable, cancelled };

struct ReadResult {
    ReadStatus status{ReadStatus::unreadable};
    std::string bytes;
};

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string lowered;
    lowered.reserve(value.size());
    for (const char byte : value) {
        lowered.push_back(static_cast<char>(ascii_lower(static_cast<unsigned char>(byte))));
    }
    return lowered;
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& value) {
    const auto encoded = value.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

[[nodiscard]] std::string report_path_utf8(const std::filesystem::path& value) {
    const auto encoded = path_utf8(value);
    constexpr char kHexDigits[] = "0123456789ABCDEF";
    std::string safe;
    safe.reserve(encoded.size());

    const auto append_escaped_byte = [&](unsigned char byte) {
        safe.push_back('%');
        safe.push_back(kHexDigits[byte >> 4U]);
        safe.push_back(kHexDigits[byte & 0x0FU]);
    };

    std::size_t index = 0U;
    while (index < encoded.size()) {
        const auto first = static_cast<unsigned char>(encoded[index]);
        if (first <= 0x7FU) {
            safe.push_back(static_cast<char>(first));
            ++index;
            continue;
        }

        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xBFU;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first == 0xE0U) {
            width = 3U;
            minimum_second = 0xA0U;
        } else if ((first >= 0xE1U && first <= 0xECU) || (first >= 0xEEU && first <= 0xEFU)) {
            width = 3U;
        } else if (first == 0xEDU) {
            width = 3U;
            maximum_second = 0x9FU;
        } else if (first == 0xF0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xF1U && first <= 0xF3U) {
            width = 4U;
        } else if (first == 0xF4U) {
            width = 4U;
            maximum_second = 0x8FU;
        }

        bool valid_sequence = width != 0U && width <= encoded.size() - index;
        if (valid_sequence) {
            const auto second = static_cast<unsigned char>(encoded[index + 1U]);
            valid_sequence = second >= minimum_second && second <= maximum_second;
            for (std::size_t offset = 2U; valid_sequence && offset < width; ++offset) {
                valid_sequence = (static_cast<unsigned char>(encoded[index + offset]) & 0xC0U) == 0x80U;
            }
        }
        if (valid_sequence) {
            safe.append(encoded, index, width);
            index += width;
        } else {
            append_escaped_byte(first);
            ++index;
        }
    }
    return safe;
}

[[nodiscard]] bool is_continuation(unsigned char value) noexcept { return (value & 0xC0U) == 0x80U; }

[[nodiscard]] bool validate_utf8(std::string_view text, std::size_t& invalid_offset,
                                 std::stop_token cancellation) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xBFU;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first == 0xE0U) {
            width = 3U;
            minimum_second = 0xA0U;
        } else if ((first >= 0xE1U && first <= 0xECU) || (first >= 0xEEU && first <= 0xEFU)) {
            width = 3U;
        } else if (first == 0xEDU) {
            width = 3U;
            maximum_second = 0x9FU;
        } else if (first == 0xF0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xF1U && first <= 0xF3U) {
            width = 4U;
        } else if (first == 0xF4U) {
            width = 4U;
            maximum_second = 0x8FU;
        } else {
            invalid_offset = index;
            return false;
        }
        if (width > text.size() - index) {
            invalid_offset = index;
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < minimum_second || second > maximum_second) {
            invalid_offset = index + 1U;
            return false;
        }
        for (std::size_t offset = 2U; offset < width; ++offset) {
            if (!is_continuation(static_cast<unsigned char>(text[index + offset]))) {
                invalid_offset = index + offset;
                return false;
            }
        }
        index += width;
    }
    return true;
}

[[nodiscard]] bool has_binary_bytes(std::string_view text) noexcept {
    for (const char byte : text) {
        const auto value = static_cast<unsigned char>(byte);
        if (value == 0U || (value < 0x09U) || (value > 0x0DU && value < 0x20U)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_reparse_point(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_symlink_or_reparse(const std::filesystem::path& path,
                                         const std::filesystem::file_status& status) noexcept {
    return std::filesystem::is_symlink(status) || is_reparse_point(path);
}

[[nodiscard]] ReadStatus map_open_error(int error) noexcept {
    if (error == EACCES || error == EPERM) {
        return ReadStatus::permission_denied;
    }
#if defined(ELOOP)
    if (error == ELOOP) {
        return ReadStatus::symbolic_link;
    }
#endif
    return ReadStatus::unreadable;
}

[[nodiscard]] ReadResult read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                           std::stop_token cancellation) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return {error == ERROR_ACCESS_DENIED ? ReadStatus::permission_denied : ReadStatus::unreadable, {}};
    }
    struct HandleGuard {
        HANDLE value;
        ~HandleGuard() { CloseHandle(value); }
    } guard{handle};
    BY_HANDLE_FILE_INFORMATION information{};
    if (GetFileInformationByHandle(handle, &information) == 0) {
        return {ReadStatus::unreadable, {}};
    }
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return {ReadStatus::symbolic_link, {}};
    }
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        return {ReadStatus::unreadable, {}};
    }
    const auto size = (static_cast<std::uint64_t>(information.nFileSizeHigh) << 32U) |
                      static_cast<std::uint64_t>(information.nFileSizeLow);
    if (size > maximum_bytes) {
        return {ReadStatus::too_large, {}};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            return {ReadStatus::cancelled, {}};
        }
        DWORD received = 0U;
        if (ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &received, nullptr) == 0) {
            return {ReadStatus::unreadable, {}};
        }
        if (received == 0U) {
            break;
        }
        const auto count = static_cast<std::size_t>(received);
        if (count > maximum_bytes - bytes.size()) {
            return {ReadStatus::too_large, {}};
        }
        bytes.append(buffer.data(), count);
    }
    return {ReadStatus::ok, std::move(bytes)};
#else
    int flags = O_RDONLY | O_NONBLOCK;
#if defined(O_CLOEXEC)
    flags |= O_CLOEXEC;
#endif
#if defined(O_NOFOLLOW)
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        return {map_open_error(errno), {}};
    }
    struct DescriptorGuard {
        int value;
        ~DescriptorGuard() { ::close(value); }
    } guard{descriptor};
    struct stat metadata{};
    if (::fstat(descriptor, &metadata) != 0) {
        return {ReadStatus::unreadable, {}};
    }
    if (!S_ISREG(metadata.st_mode)) {
        return {ReadStatus::unreadable, {}};
    }
    if (metadata.st_size < 0 || static_cast<std::uint64_t>(metadata.st_size) > maximum_bytes) {
        return {ReadStatus::too_large, {}};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(metadata.st_size));
    std::array<char, kReadChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            return {ReadStatus::cancelled, {}};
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
                return {ReadStatus::permission_denied, {}};
            }
            return {ReadStatus::unreadable, {}};
        }
        const auto count = static_cast<std::size_t>(received);
        if (count > maximum_bytes - bytes.size()) {
            return {ReadStatus::too_large, {}};
        }
        bytes.append(buffer.data(), count);
    }
    return {ReadStatus::ok, std::move(bytes)};
#endif
}

[[nodiscard]] SecretScanSkipReason skip_reason(ReadStatus status) noexcept {
    switch (status) {
    case ReadStatus::symbolic_link:
        return SecretScanSkipReason::symbolic_link;
    case ReadStatus::too_large:
        return SecretScanSkipReason::file_too_large;
    case ReadStatus::permission_denied:
        return SecretScanSkipReason::permission_denied;
    case ReadStatus::unreadable:
        return SecretScanSkipReason::unreadable;
    case ReadStatus::cancelled:
        break;
    case ReadStatus::ok:
        break;
    }
    return SecretScanSkipReason::unreadable;
}

[[nodiscard]] bool is_supported_text_file(const std::filesystem::path& path) {
    const auto filename = lower_ascii(path_utf8(path.filename()));
    if (filename == "dockerfile" || filename == "makefile" || filename == "justfile" ||
        filename == "procfile" || filename == "rakefile" || filename == "gemfile" ||
        filename == "cmakelists.txt" || filename == ".gitignore" || filename == ".gitattributes" ||
        filename == ".gitmodules" || filename == ".editorconfig" || filename == ".env" ||
        filename == "credentials" || filename == "secrets" || filename == "id_rsa" ||
        filename == "id_ed25519" || filename == "id_ecdsa" || filename == "id_dsa" ||
        filename.starts_with(".env.")) {
        return true;
    }
    constexpr std::array<std::string_view, 71U> kExtensions{
        ".txt",   ".md",   ".markdown", ".rst",   ".adoc",  ".log",        ".json", ".jsonc",  ".yaml",
        ".yml",   ".toml", ".ini",      ".cfg",   ".conf",  ".properties", ".xml",  ".html",   ".htm",
        ".css",   ".js",   ".jsx",      ".ts",    ".tsx",   ".mjs",        ".cjs",  ".py",     ".pyi",
        ".go",    ".rs",   ".java",     ".kt",    ".kts",   ".c",          ".h",    ".cc",     ".hh",
        ".cpp",   ".hpp",  ".cs",       ".php",   ".rb",    ".pl",         ".sh",   ".bash",   ".zsh",
        ".ps1",   ".bat",  ".cmd",      ".sql",   ".swift", ".scala",      ".vue",  ".svelte", ".cmake",
        ".proto", ".dart", ".gradle",   ".tf",    ".hcl",   ".lua",        ".ex",   ".exs",    ".erl",
        ".hrl",   ".r",    ".lock",     ".envrc", ".pem",   ".key",        ".crt",  ".env"};
    const auto extension = lower_ascii(path_utf8(path.extension()));
    if (std::find(kExtensions.begin(), kExtensions.end(), extension) != kExtensions.end()) {
        return true;
    }
    return filename == "go.mod" || filename == "go.sum" || filename == "cargo.toml" ||
           filename == "requirements.txt" || filename == "pyproject.toml" || filename == ".npmrc" ||
           filename == ".pypirc" || filename == ".netrc" || filename == ".yarnrc" || filename == ".bashrc" ||
           filename == ".zshrc";
}

[[nodiscard]] bool is_ascii_alphanumeric(unsigned char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9');
}

[[nodiscard]] bool is_value_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_' || value == '-' || value == '+' || value == '/' ||
           value == '=';
}

[[nodiscard]] bool is_entropy_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_' || value == '-' || value == '+' || value == '/' ||
           value == '=';
}

[[nodiscard]] bool is_word_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_';
}

[[nodiscard]] bool equals_at(std::string_view text, std::size_t position,
                             std::string_view expected) noexcept {
    return position <= text.size() && expected.size() <= text.size() - position &&
           text.substr(position, expected.size()) == expected;
}

[[nodiscard]] std::size_t consume_value(std::string_view line, std::size_t start,
                                        std::size_t maximum) noexcept {
    auto end = start;
    while (end < line.size() && end - start < maximum) {
        const auto value = static_cast<unsigned char>(line[end]);
        if (!is_value_byte(value)) {
            break;
        }
        ++end;
    }
    return end;
}

[[nodiscard]] bool is_ignored_value(std::string_view value, const SecretScannerOptions& options) noexcept {
    return std::find(options.ignored_values.begin(), options.ignored_values.end(), value) !=
           options.ignored_values.end();
}

[[nodiscard]] bool is_placeholder(std::string_view value) {
    const auto lowered = lower_ascii(value);
    constexpr std::array<std::string_view, 17U> kPlaceholders{
        "changeme",   "change-me", "change_me", "your_key",    "your_api_key", "your-token",
        "your_token", "example",   "sample",    "placeholder", "replace_me",   "replace-me",
        "redacted",   "undefined", "null",      "none",        "<secret>"};
    if (std::find(kPlaceholders.begin(), kPlaceholders.end(), lowered) != kPlaceholders.end()) {
        return true;
    }
    if (lowered.size() >= 3U && lowered.size() <= 32U &&
        std::all_of(lowered.begin(), lowered.end(),
                    [](char value) { return value == 'x' || value == '*'; })) {
        return true;
    }
    return lowered.starts_with("your-") || lowered.starts_with("your_") || lowered.starts_with("<your_");
}

void add_candidate(std::vector<Candidate>& candidates, std::string_view line, std::size_t start,
                   std::size_t end, SecretScanKind kind, SecretScanSeverity severity,
                   const SecretScannerOptions& options, bool& candidate_limit_reached,
                   bool private_key = false) {
    if (start >= end || end > line.size()) {
        return;
    }
    const auto value = line.substr(start, end - start);
    if (!private_key && (is_ignored_value(value, options) || is_placeholder(value))) {
        return;
    }
    if (candidates.size() >= kMaximumCandidatesPerLine) {
        candidate_limit_reached = true;
        return;
    }
    candidates.push_back(Candidate{start, end, kind, severity, private_key});
}

[[nodiscard]] std::optional<std::size_t>
find_ascii_case_insensitive(std::string_view text, std::string_view needle, std::size_t start) noexcept {
    if (needle.empty() || start > text.size() || needle.size() > text.size() - start) {
        return std::nullopt;
    }
    for (std::size_t index = start; index <= text.size() - needle.size(); ++index) {
        std::size_t offset = 0U;
        for (; offset < needle.size(); ++offset) {
            if (ascii_lower(static_cast<unsigned char>(text[index + offset])) !=
                ascii_lower(static_cast<unsigned char>(needle[offset]))) {
                break;
            }
        }
        if (offset == needle.size()) {
            return index;
        }
    }
    return std::nullopt;
}

struct CredentialLabel {
    std::string_view text;
    SecretScanKind kind;
};

void scan_labeled_credentials(std::string_view line, std::vector<Candidate>& candidates,
                              const SecretScannerOptions& options, bool& candidate_limit_reached) {
    constexpr std::array<CredentialLabel, 23U> kLabels{{{"api_key", SecretScanKind::api_key},
                                                        {"apikey", SecretScanKind::api_key},
                                                        {"api-key", SecretScanKind::api_key},
                                                        {"client_secret", SecretScanKind::credential},
                                                        {"secret_access_key", SecretScanKind::api_key},
                                                        {"aws_secret_access_key", SecretScanKind::api_key},
                                                        {"aws_access_key_id", SecretScanKind::api_key},
                                                        {"subscription_key", SecretScanKind::api_key},
                                                        {"account_key", SecretScanKind::api_key},
                                                        {"access_key", SecretScanKind::api_key},
                                                        {"secret_key", SecretScanKind::api_key},
                                                        {"secret", SecretScanKind::credential},
                                                        {"api_token", SecretScanKind::access_token},
                                                        {"access_token", SecretScanKind::access_token},
                                                        {"refresh_token", SecretScanKind::access_token},
                                                        {"aws_session_token", SecretScanKind::access_token},
                                                        {"auth_token", SecretScanKind::access_token},
                                                        {"token", SecretScanKind::access_token},
                                                        {"password", SecretScanKind::credential},
                                                        {"passwd", SecretScanKind::credential},
                                                        {"credential", SecretScanKind::credential},
                                                        {"private_key", SecretScanKind::private_key},
                                                        {"authorization", SecretScanKind::access_token}}};
    for (const auto& label : kLabels) {
        std::size_t cursor = 0U;
        while (const auto found = find_ascii_case_insensitive(line, label.text, cursor)) {
            const auto label_start = *found;
            cursor = label_start + label.text.size();
            if (label_start > 0U &&
                is_ascii_alphanumeric(static_cast<unsigned char>(line[label_start - 1U]))) {
                continue;
            }
            if (cursor < line.size() && is_ascii_alphanumeric(static_cast<unsigned char>(line[cursor]))) {
                continue;
            }
            auto value_start = cursor;
            while (value_start < line.size() && (line[value_start] == ' ' || line[value_start] == '\t' ||
                                                 line[value_start] == '"' || line[value_start] == '\'')) {
                ++value_start;
            }
            if (value_start < line.size() && (line[value_start] == '=' || line[value_start] == ':')) {
                ++value_start;
            } else {
                continue;
            }
            while (value_start < line.size() && (line[value_start] == ' ' || line[value_start] == '\t')) {
                ++value_start;
            }
            if (label.text == "authorization") {
                if (find_ascii_case_insensitive(line, "bearer ", value_start) == value_start) {
                    value_start += 7U;
                } else if (find_ascii_case_insensitive(line, "basic ", value_start) == value_start) {
                    value_start += 6U;
                }
            }
            if (value_start >= line.size()) {
                continue;
            }
            const char quote =
                line[value_start] == '"' || line[value_start] == '\'' ? line[value_start] : '\0';
            if (quote != '\0') {
                ++value_start;
                auto value_end = value_start;
                while (value_end < line.size() && line[value_end] != quote &&
                       value_end - value_start < 4'096U) {
                    ++value_end;
                }
                if (value_end > value_start && value_end < line.size()) {
                    add_candidate(candidates, line, value_start, value_end, label.kind,
                                  label.kind == SecretScanKind::private_key ? SecretScanSeverity::critical
                                                                            : SecretScanSeverity::high,
                                  options, candidate_limit_reached);
                }
            } else {
                const auto value_end = consume_value(line, value_start, 4'096U);
                if (value_end - value_start >= 4U) {
                    add_candidate(candidates, line, value_start, value_end, label.kind,
                                  label.kind == SecretScanKind::private_key ? SecretScanSeverity::critical
                                                                            : SecretScanSeverity::high,
                                  options, candidate_limit_reached);
                }
            }
        }
    }
}

struct PrefixRule {
    std::string_view prefix;
    std::size_t minimum_tail;
    SecretScanKind kind;
    SecretScanSeverity severity;
};

void scan_prefixed_tokens(std::string_view line, std::vector<Candidate>& candidates,
                          const SecretScannerOptions& options, bool& candidate_limit_reached) {
    constexpr std::array<PrefixRule, 19U> kRules{
        {{"github_pat_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"ghp_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"gho_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"ghu_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"ghs_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"ghr_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"sk_live_", 16U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"rk_live_", 16U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"sk_test_", 16U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"rk_test_", 16U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"sk-proj-", 24U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"ya29.", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"xoxb-", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"xoxp-", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"npm_", 30U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"pypi-", 20U, SecretScanKind::api_key, SecretScanSeverity::high},
         {"glpat-", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"dckr_pat_", 20U, SecretScanKind::access_token, SecretScanSeverity::high},
         {"dop_v1_", 20U, SecretScanKind::access_token, SecretScanSeverity::high}}};
    for (const auto& rule : kRules) {
        std::size_t cursor = 0U;
        for (;;) {
            const auto found = line.find(rule.prefix, cursor);
            if (found == std::string_view::npos) {
                break;
            }
            const auto start = found;
            cursor = start + rule.prefix.size();
            if (start > 0U && is_word_byte(static_cast<unsigned char>(line[start - 1U]))) {
                continue;
            }
            const auto end = consume_value(line, start, 4'096U);
            if (end - cursor >= rule.minimum_tail &&
                (end == line.size() || !is_word_byte(static_cast<unsigned char>(line[end])))) {
                add_candidate(candidates, line, start, end, rule.kind, rule.severity, options,
                              candidate_limit_reached);
            }
        }
    }

    for (std::size_t index = 0U; index + 20U <= line.size(); ++index) {
        if (equals_at(line, index, "AKIA") || equals_at(line, index, "ASIA")) {
            if (index > 0U && is_word_byte(static_cast<unsigned char>(line[index - 1U]))) {
                continue;
            }
            std::size_t end = index + 4U;
            while (end < line.size() && end - index < 20U) {
                const auto value = static_cast<unsigned char>(line[end]);
                if (!((value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9'))) {
                    break;
                }
                ++end;
            }
            if (end - index == 20U &&
                (end == line.size() || !is_word_byte(static_cast<unsigned char>(line[end])))) {
                add_candidate(candidates, line, index, end, SecretScanKind::api_key, SecretScanSeverity::high,
                              options, candidate_limit_reached);
            }
        }
        if (equals_at(line, index, "AIza") &&
            (index == 0U || !is_word_byte(static_cast<unsigned char>(line[index - 1U])))) {
            std::size_t end = index + 4U;
            while (end < line.size() && end - index < 39U) {
                const auto value = static_cast<unsigned char>(line[end]);
                if (!is_ascii_alphanumeric(value) && value != '_' && value != '-') {
                    break;
                }
                ++end;
            }
            if (end - index == 39U &&
                (end == line.size() || !is_word_byte(static_cast<unsigned char>(line[end])))) {
                add_candidate(candidates, line, index, end, SecretScanKind::api_key, SecretScanSeverity::high,
                              options, candidate_limit_reached);
            }
        }
        if (equals_at(line, index, "xox") && index + 5U < line.size() &&
            std::string_view("baprs").find(line[index + 3U]) != std::string_view::npos &&
            line[index + 4U] == '-') {
            if (index > 0U && is_word_byte(static_cast<unsigned char>(line[index - 1U]))) {
                continue;
            }
            const auto end = consume_value(line, index, 4'096U);
            if (end - (index + 5U) >= 20U) {
                add_candidate(candidates, line, index, end, SecretScanKind::access_token,
                              SecretScanSeverity::high, options, candidate_limit_reached);
            }
        }
        if (equals_at(line, index, "sk-") &&
            (index == 0U || !is_word_byte(static_cast<unsigned char>(line[index - 1U]))) &&
            !equals_at(line, index, "sk-proj-")) {
            const auto end = consume_value(line, index, 4'096U);
            if (end - (index + 3U) >= 24U) {
                add_candidate(candidates, line, index, end, SecretScanKind::api_key, SecretScanSeverity::high,
                              options, candidate_limit_reached);
            }
        }
        if (equals_at(line, index, "eyJ") &&
            (index == 0U || !is_word_byte(static_cast<unsigned char>(line[index - 1U])))) {
            auto first_end = index;
            while (first_end < line.size() && ((line[first_end] >= 'A' && line[first_end] <= 'Z') ||
                                               (line[first_end] >= 'a' && line[first_end] <= 'z') ||
                                               (line[first_end] >= '0' && line[first_end] <= '9') ||
                                               line[first_end] == '_' || line[first_end] == '-')) {
                ++first_end;
            }
            if (first_end > index + 6U && first_end < line.size() && line[first_end] == '.') {
                auto second_end = first_end + 1U;
                while (second_end < line.size() && ((line[second_end] >= 'A' && line[second_end] <= 'Z') ||
                                                    (line[second_end] >= 'a' && line[second_end] <= 'z') ||
                                                    (line[second_end] >= '0' && line[second_end] <= '9') ||
                                                    line[second_end] == '_' || line[second_end] == '-')) {
                    ++second_end;
                }
                if (second_end > first_end + 6U && second_end < line.size() && line[second_end] == '.') {
                    auto third_end = second_end + 1U;
                    while (third_end < line.size() && ((line[third_end] >= 'A' && line[third_end] <= 'Z') ||
                                                       (line[third_end] >= 'a' && line[third_end] <= 'z') ||
                                                       (line[third_end] >= '0' && line[third_end] <= '9') ||
                                                       line[third_end] == '_' || line[third_end] == '-')) {
                        ++third_end;
                    }
                    if (third_end > second_end + 8U) {
                        add_candidate(candidates, line, index, third_end, SecretScanKind::access_token,
                                      SecretScanSeverity::high, options, candidate_limit_reached);
                    }
                }
            }
        }
    }
}

void scan_private_key_marker(std::string_view line, std::vector<Candidate>& candidates,
                             const SecretScannerOptions& options, bool& in_private_key,
                             bool& candidate_limit_reached) {
    if (in_private_key) {
        if (line.find("-----END ") != std::string_view::npos &&
            line.find("PRIVATE KEY") != std::string_view::npos) {
            in_private_key = false;
        }
        return;
    }
    const auto begin = line.find("-----BEGIN ");
    if (begin == std::string_view::npos || line.find("PRIVATE KEY", begin) == std::string_view::npos) {
        return;
    }
    const auto end = line.find("-----", begin + 11U);
    const auto marker_end = end == std::string_view::npos ? line.size() : end + 5U;
    add_candidate(candidates, line, begin, marker_end, SecretScanKind::private_key,
                  SecretScanSeverity::critical, options, candidate_limit_reached, true);
    in_private_key = line.find("-----END ", marker_end) == std::string_view::npos;
}

[[nodiscard]] bool line_has_secret_context(std::string_view line) {
    const auto lowered = lower_ascii(line);
    constexpr std::array<std::string_view, 12U> kContext{
        "secret", "token",      "api_key", "apikey",      "access_key", "password",
        "passwd", "credential", "auth",    "private_key", "client_key", "bearer"};
    return std::any_of(kContext.begin(), kContext.end(),
                       [&](std::string_view word) { return lowered.find(word) != std::string::npos; });
}

[[nodiscard]] double shannon_entropy(std::string_view value) noexcept {
    if (value.empty()) {
        return 0.0;
    }
    std::array<std::size_t, 128U> counts{};
    for (const char byte : value) {
        const auto value_byte = static_cast<unsigned char>(byte);
        if (value_byte >= counts.size()) {
            return 0.0;
        }
        ++counts[value_byte];
    }
    double entropy = 0.0;
    const auto length = static_cast<double>(value.size());
    for (const auto count : counts) {
        if (count == 0U) {
            continue;
        }
        const auto probability = static_cast<double>(count) / length;
        entropy -= probability * std::log2(probability);
    }
    return entropy;
}

void scan_high_entropy(std::string_view line, std::vector<Candidate>& candidates,
                       const SecretScannerOptions& options, bool& candidate_limit_reached) {
    if (!options.detect_high_entropy || (options.require_secret_context && !line_has_secret_context(line))) {
        return;
    }
    for (std::size_t index = 0U; index < line.size();) {
        // '=' is only part of a value as trailing base64 padding, never as a separator or a
        // leading byte; otherwise a `label=value` prefix would be folded into the value.
        if (line[index] == '=' || !is_entropy_byte(static_cast<unsigned char>(line[index]))) {
            ++index;
            continue;
        }
        const auto start = index;
        while (index < line.size() && line[index] != '=' &&
               is_entropy_byte(static_cast<unsigned char>(line[index]))) {
            ++index;
        }
        auto padding_end = index;
        while (padding_end < line.size() && line[padding_end] == '=') {
            ++padding_end;
        }
        if (padding_end > index &&
            (padding_end == line.size() || !is_entropy_byte(static_cast<unsigned char>(line[padding_end])))) {
            index = padding_end;
        }
        const auto value = line.substr(start, index - start);
        if (value.size() >= options.minimum_high_entropy_value_bytes &&
            shannon_entropy(value) >= options.minimum_entropy_bits_per_character) {
            add_candidate(candidates, line, start, index, SecretScanKind::high_entropy,
                          SecretScanSeverity::medium, options, candidate_limit_reached);
        }
    }
}

[[nodiscard]] std::size_t codepoint_column(std::string_view line, std::size_t byte_offset) noexcept {
    const auto end = std::min(byte_offset, line.size());
    std::size_t column = 1U;
    for (std::size_t index = 0U; index < end; ++index) {
        if (!is_continuation(static_cast<unsigned char>(line[index]))) {
            ++column;
        }
    }
    return column;
}

[[nodiscard]] bool is_utf8_boundary(std::string_view text, std::size_t position) noexcept {
    return position == 0U || position >= text.size() ||
           !is_continuation(static_cast<unsigned char>(text[position]));
}

[[nodiscard]] std::string clipped_snippet(std::string_view redacted_line, std::size_t marker_start,
                                          std::size_t marker_end) {
    auto start = marker_start > kSnippetContextBytes ? marker_start - kSnippetContextBytes : 0U;
    auto end = std::min(redacted_line.size(), marker_end + kSnippetContextBytes);
    while (start < marker_start && !is_utf8_boundary(redacted_line, start)) {
        ++start;
    }
    while (end > marker_end && !is_utf8_boundary(redacted_line, end)) {
        --end;
    }
    if (end - start > kSecretScannerMaximumSnippetBytes) {
        end = start + kSecretScannerMaximumSnippetBytes;
        while (end > start && !is_utf8_boundary(redacted_line, end)) {
            --end;
        }
    }
    return std::string(redacted_line.substr(start, end - start));
}

struct LineScanResult {
    std::vector<LineFinding> findings;
    bool candidate_limit_reached{};
};

[[nodiscard]] LineScanResult scan_line(std::string_view line, const SecretScannerOptions& options,
                                       bool& in_private_key) {
    std::vector<Candidate> candidates;
    bool candidate_limit_reached = false;
    scan_private_key_marker(line, candidates, options, in_private_key, candidate_limit_reached);
    if (!in_private_key && candidates.empty()) {
        scan_labeled_credentials(line, candidates, options, candidate_limit_reached);
        scan_prefixed_tokens(line, candidates, options, candidate_limit_reached);
        scan_high_entropy(line, candidates, options, candidate_limit_reached);
    }
    if (candidates.empty()) {
        return {{}, candidate_limit_reached};
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right) {
        if (left.start != right.start) {
            return left.start < right.start;
        }
        return left.end > right.end;
    });
    std::vector<FindingSpan> spans;
    for (const auto& candidate : candidates) {
        if (spans.empty() || candidate.start >= spans.back().end) {
            spans.push_back({candidate.start, candidate.end, candidate.kind, candidate.severity,
                             candidate.private_key_block});
            continue;
        }
        auto& span = spans.back();
        span.end = std::max(span.end, candidate.end);
        if (candidate.severity > span.severity) {
            span.severity = candidate.severity;
        }
        if (candidate.kind < span.kind) {
            span.kind = candidate.kind;
        }
        span.private_key_block = span.private_key_block || candidate.private_key_block;
    }

    std::string redacted;
    redacted.reserve(std::min(line.size(), kSecretScannerMaximumSnippetBytes * spans.size()));
    std::vector<std::pair<std::size_t, std::size_t>> marker_ranges;
    marker_ranges.reserve(spans.size());
    std::size_t cursor = 0U;
    for (const auto& span : spans) {
        for (auto index = cursor; index < span.start; ++index) {
            const auto value = static_cast<unsigned char>(line[index]);
            redacted.push_back(value < 0x20U && value != '\t' ? ' ' : line[index]);
        }
        const auto marker = span.private_key_block ? kPrivateKeyRedaction : kRedaction;
        const auto marker_start = redacted.size();
        redacted.append(marker);
        marker_ranges.emplace_back(marker_start, redacted.size());
        cursor = span.end;
    }
    for (auto index = cursor; index < line.size(); ++index) {
        const auto value = static_cast<unsigned char>(line[index]);
        redacted.push_back(value < 0x20U && value != '\t' ? ' ' : line[index]);
    }

    std::vector<LineFinding> findings;
    findings.reserve(spans.size());
    for (std::size_t index = 0U; index < spans.size(); ++index) {
        const auto& span = spans[index];
        const auto [marker_start, marker_end] = marker_ranges[index];
        const auto snippet = span.private_key_block ? std::string(kPrivateKeyRedaction)
                                                    : clipped_snippet(redacted, marker_start, marker_end);
        findings.push_back({codepoint_column(line, span.start), span.kind, span.severity, snippet});
    }
    return {std::move(findings), candidate_limit_reached};
}

void add_skipped(SecretScanReport& report, std::string path, SecretScanSkipReason reason,
                 const SecretScannerOptions& options) {
    ++report.skipped_path_count;
    if (report.skipped_paths.size() >= kSecretScannerMaximumSkippedPaths) {
        report.skipped_paths_truncated = true;
        return;
    }
    const auto bytes = path.size() + 16U;
    if (report.result_bytes > options.maximum_result_bytes ||
        bytes > options.maximum_result_bytes - report.result_bytes) {
        report.skipped_paths_truncated = true;
        report.result_truncated = true;
        return;
    }
    report.result_bytes += bytes;
    report.skipped_paths.push_back({std::move(path), reason});
}

[[nodiscard]] bool append_finding(SecretScanReport& report, SecretScanFinding finding,
                                  const SecretScannerOptions& options) {
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        report.traversal_truncated = true;
        return false;
    }
    const auto serialized_bytes = finding.path.size() + finding.redacted_snippet.size() + 48U;
    if (report.result_bytes > options.maximum_result_bytes ||
        serialized_bytes > options.maximum_result_bytes - report.result_bytes) {
        report.result_truncated = true;
        report.findings_truncated = true;
        report.traversal_truncated = true;
        return false;
    }
    report.result_bytes += serialized_bytes;
    report.findings.push_back(std::move(finding));
    return true;
}

[[nodiscard]] OperationError invalid_options(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Secret Scanner operation was cancelled."};
}

[[nodiscard]] bool validate_options(const SecretScannerOptions& options, std::string& message) {
    if (options.maximum_depth > kSecretScannerMaximumDepth || options.maximum_files == 0U ||
        options.maximum_files > kSecretScannerMaximumFiles || options.maximum_directory_entries == 0U ||
        options.maximum_directory_entries > kSecretScannerMaximumDirectoryEntries ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kSecretScannerMaximumFileBytes ||
        options.maximum_total_bytes == 0U || options.maximum_total_bytes > kSecretScannerMaximumTotalBytes ||
        options.maximum_findings == 0U || options.maximum_findings > kSecretScannerMaximumFindings ||
        options.maximum_result_bytes == 0U ||
        options.maximum_result_bytes > kSecretScannerMaximumResultBytes) {
        message = "One or more Secret Scanner limits are zero or exceed their hard maximum.";
        return false;
    }
    if (options.minimum_high_entropy_value_bytes < 16U || options.minimum_high_entropy_value_bytes > 256U ||
        !std::isfinite(options.minimum_entropy_bits_per_character) ||
        options.minimum_entropy_bits_per_character < 0.0 ||
        options.minimum_entropy_bits_per_character > 8.0) {
        message = "High-entropy thresholds are outside their supported range.";
        return false;
    }
    const auto valid_names = [](const std::vector<std::string>& values, std::size_t maximum_bytes) {
        if (values.size() > kMaximumOptionNames) {
            return false;
        }
        return std::all_of(values.begin(), values.end(), [&](const std::string& value) {
            return !value.empty() && value.size() <= maximum_bytes && value.find('/') == std::string::npos &&
                   value.find('\\') == std::string::npos;
        });
    };
    if (!valid_names(options.excluded_directory_names, kMaximumOptionNameBytes) ||
        !valid_names(options.excluded_file_names, kMaximumOptionNameBytes)) {
        message = "Exclusion names must be bounded single path components.";
        return false;
    }
    if (options.ignored_values.size() > kMaximumOptionNames ||
        std::any_of(options.ignored_values.begin(), options.ignored_values.end(),
                    [](const std::string& value) {
                        return value.empty() || value.size() > kMaximumIgnoredValueBytes;
                    })) {
        message = "Ignored values exceed their supported count or size limit.";
        return false;
    }
    return true;
}

[[nodiscard]] std::set<std::string, std::less<>> built_in_excluded_directories() {
    return {".git",   ".svn",   ".hg",  "node_modules", "vendor",   "bower_components",
            "build",  "out",    "dist", "target",       "coverage", ".venv",
            "venv",   ".idea",  ".vs",  ".aws",         ".ssh",     ".gnupg",
            ".azure", ".config"};
}

[[nodiscard]] bool contains_name(const std::set<std::string, std::less<>>& built_in,
                                 const std::vector<std::string>& custom, std::string_view name) {
    const auto lowered = lower_ascii(name);
    return built_in.contains(lowered) ||
           std::any_of(custom.begin(), custom.end(),
                       [&](const std::string& value) { return lower_ascii(value) == lowered; });
}

[[nodiscard]] bool contains_custom_name(const std::vector<std::string>& custom, std::string_view name) {
    const auto lowered = lower_ascii(name);
    return std::any_of(custom.begin(), custom.end(),
                       [&](const std::string& value) { return lower_ascii(value) == lowered; });
}

[[nodiscard]] std::string relative_path(const std::filesystem::path& root,
                                        const std::filesystem::path& path) {
    return report_path_utf8(path.lexically_relative(root));
}

[[nodiscard]] bool has_symlink_component(const std::filesystem::path& path, std::error_code& error) {
    error.clear();
    std::error_code status_error;
    const auto is_link = [&](const std::filesystem::path& current) {
        const auto status = std::filesystem::symlink_status(current, status_error);
        if (status_error) {
            // A missing component is not a symlink; the caller's root checks report it.
            if (status_error != std::errc::no_such_file_or_directory) {
                error = status_error;
            }
            return false;
        }
        return is_symlink_or_reparse(current, status);
    };

    auto current = path.root_path();
    if (is_link(current)) {
        return true;
    }
    if (error) {
        return false;
    }
    for (const auto& component : path) {
        // The root name ("C:") and root directory ("/") are already part of current.
        if (component.empty() || component.has_root_name() || component.has_root_directory()) {
            continue;
        }
        current /= component;
        if (is_link(current)) {
            return true;
        }
        if (error) {
            return false;
        }
    }
    return false;
}

} // namespace

std::string_view to_string(SecretScanKind kind) noexcept {
    switch (kind) {
    case SecretScanKind::api_key:
        return "api_key";
    case SecretScanKind::access_token:
        return "access_token";
    case SecretScanKind::private_key:
        return "private_key";
    case SecretScanKind::credential:
        return "credential";
    case SecretScanKind::high_entropy:
        return "high_entropy";
    }
    return "unknown";
}

std::string_view to_string(SecretScanSeverity severity) noexcept {
    switch (severity) {
    case SecretScanSeverity::medium:
        return "medium";
    case SecretScanSeverity::high:
        return "high";
    case SecretScanSeverity::critical:
        return "critical";
    }
    return "unknown";
}

std::string_view to_string(SecretScanSkipReason reason) noexcept {
    switch (reason) {
    case SecretScanSkipReason::excluded_name:
        return "excluded_name";
    case SecretScanSkipReason::unsupported_file_type:
        return "unsupported_file_type";
    case SecretScanSkipReason::symbolic_link:
        return "symbolic_link";
    case SecretScanSkipReason::binary_file:
        return "binary_file";
    case SecretScanSkipReason::invalid_utf8:
        return "invalid_utf8";
    case SecretScanSkipReason::file_too_large:
        return "file_too_large";
    case SecretScanSkipReason::permission_denied:
        return "permission_denied";
    case SecretScanSkipReason::unreadable:
        return "unreadable";
    case SecretScanSkipReason::depth_limit:
        return "depth_limit";
    }
    return "unknown";
}

OperationResult<SecretScanReport> scan_secrets(const std::filesystem::path& root,
                                               const SecretScannerOptions& options,
                                               std::stop_token cancellation) {
    std::string options_error;
    if (!validate_options(options, options_error)) {
        return invalid_options(std::move(options_error));
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    std::error_code error;
    const auto absolute_root = std::filesystem::absolute(root, error);
    if (error || root.empty()) {
        return invalid_options("The scan root is empty or cannot be resolved.");
    }
    if (has_symlink_component(absolute_root, error)) {
        return invalid_options("The scan root cannot contain a symlink or reparse point.");
    }
    if (error) {
        const auto code = error == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                                : OperationErrorCode::invalid_input;
        return OperationError{code, "The scan root contains an inaccessible path component."};
    }
    const auto root_status = std::filesystem::symlink_status(absolute_root, error);
    if (error || !std::filesystem::is_directory(root_status)) {
        const auto code = error == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                                : OperationErrorCode::invalid_input;
        return OperationError{code, "The scan root must be an accessible directory."};
    }
    if (is_symlink_or_reparse(absolute_root, root_status)) {
        return invalid_options("The scan root cannot be a symlink or reparse point.");
    }

    const auto built_in_exclusions = built_in_excluded_directories();
    SecretScanReport report;
    struct Directory {
        std::filesystem::path path;
        std::size_t depth{};
    };
    std::vector<Directory> pending{{absolute_root, 0U}};
    bool stop_scanning = false;
    while (!pending.empty() && !stop_scanning) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        auto directory = std::move(pending.back());
        pending.pop_back();
        std::error_code status_error;
        const auto directory_status = std::filesystem::symlink_status(directory.path, status_error);
        if (status_error || !std::filesystem::is_directory(directory_status) ||
            is_symlink_or_reparse(directory.path, directory_status)) {
            add_skipped(report, relative_path(absolute_root, directory.path),
                        status_error == std::errc::permission_denied ? SecretScanSkipReason::permission_denied
                                                                     : SecretScanSkipReason::symbolic_link,
                        options);
            continue;
        }

        std::vector<std::filesystem::directory_entry> entries;
        std::filesystem::directory_iterator iterator(directory.path, std::filesystem::directory_options::none,
                                                     status_error);
        if (status_error) {
            const auto relative = relative_path(absolute_root, directory.path);
            if (relative.empty()) {
                const auto code = status_error == std::errc::permission_denied
                                      ? OperationErrorCode::permission_denied
                                      : OperationErrorCode::io_error;
                return OperationError{code, "The scan root cannot be enumerated."};
            }
            add_skipped(report, relative,
                        status_error == std::errc::permission_denied ? SecretScanSkipReason::permission_denied
                                                                     : SecretScanSkipReason::unreadable,
                        options);
            continue;
        }
        const std::filesystem::directory_iterator end;
        while (iterator != end) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            if (report.directory_entries_seen >= options.maximum_directory_entries) {
                report.traversal_truncated = true;
                stop_scanning = true;
                break;
            }
            ++report.directory_entries_seen;
            entries.push_back(*iterator);
            iterator.increment(status_error);
            if (status_error) {
                add_skipped(report, relative_path(absolute_root, directory.path),
                            status_error == std::errc::permission_denied
                                ? SecretScanSkipReason::permission_denied
                                : SecretScanSkipReason::unreadable,
                            options);
                report.traversal_truncated = true;
                status_error.clear();
                break;
            }
        }
        std::sort(entries.begin(), entries.end(), [](const auto& left, const auto& right) {
            return path_utf8(left.path().filename()) < path_utf8(right.path().filename());
        });

        std::vector<Directory> child_directories;
        for (const auto& entry : entries) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto path = entry.path();
            const auto name = path_utf8(path.filename());
            const auto relative = relative_path(absolute_root, path);
            std::error_code entry_error;
            const auto status = entry.symlink_status(entry_error);
            if (entry_error) {
                add_skipped(report, relative,
                            entry_error == std::errc::permission_denied
                                ? SecretScanSkipReason::permission_denied
                                : SecretScanSkipReason::unreadable,
                            options);
                continue;
            }
            if (is_symlink_or_reparse(path, status)) {
                add_skipped(report, relative, SecretScanSkipReason::symbolic_link, options);
                continue;
            }
            if (std::filesystem::is_directory(status)) {
                if (contains_name(built_in_exclusions, options.excluded_directory_names, name)) {
                    add_skipped(report, relative, SecretScanSkipReason::excluded_name, options);
                    continue;
                }
                if (directory.depth >= options.maximum_depth) {
                    add_skipped(report, relative, SecretScanSkipReason::depth_limit, options);
                } else {
                    child_directories.push_back({path, directory.depth + 1U});
                }
                continue;
            }
            if (!std::filesystem::is_regular_file(status)) {
                continue;
            }
            if (contains_custom_name(options.excluded_file_names, name)) {
                add_skipped(report, relative, SecretScanSkipReason::excluded_name, options);
                continue;
            }
            if (!is_supported_text_file(path)) {
                add_skipped(report, relative, SecretScanSkipReason::unsupported_file_type, options);
                continue;
            }
            if (report.scanned_file_count >= options.maximum_files) {
                report.traversal_truncated = true;
                stop_scanning = true;
                break;
            }
            const auto total_remaining = options.maximum_total_bytes - report.scanned_bytes;
            if (total_remaining == 0U) {
                report.traversal_truncated = true;
                stop_scanning = true;
                break;
            }
            const auto read_limit = std::min(options.maximum_file_bytes, total_remaining);
            auto read = read_bounded_file(path, read_limit, cancellation);
            if (read.status == ReadStatus::cancelled || cancellation.stop_requested()) {
                return cancelled_error();
            }
            if (read.status != ReadStatus::ok) {
                add_skipped(report, relative, skip_reason(read.status), options);
                if (read.status == ReadStatus::too_large && read_limit == total_remaining) {
                    report.traversal_truncated = true;
                    stop_scanning = true;
                    break;
                }
                continue;
            }
            ++report.scanned_file_count;
            report.scanned_bytes += read.bytes.size();
            if (has_binary_bytes(read.bytes)) {
                add_skipped(report, relative, SecretScanSkipReason::binary_file, options);
                continue;
            }
            std::size_t invalid_offset = 0U;
            if (!validate_utf8(read.bytes, invalid_offset, cancellation)) {
                if (cancellation.stop_requested()) {
                    return cancelled_error();
                }
                (void)invalid_offset;
                add_skipped(report, relative, SecretScanSkipReason::invalid_utf8, options);
                continue;
            }

            bool in_private_key = false;
            std::size_t line_number = 1U;
            std::size_t line_start = 0U;
            while (line_start < read.bytes.size()) {
                if (cancellation.stop_requested()) {
                    return cancelled_error();
                }
                const auto newline = read.bytes.find('\n', line_start);
                const auto physical_end = newline == std::string::npos ? read.bytes.size() : newline;
                auto line_end = physical_end;
                if (line_end > line_start && read.bytes[line_end - 1U] == '\r') {
                    --line_end;
                }
                const auto line = std::string_view(read.bytes).substr(line_start, line_end - line_start);
                auto line_scan = scan_line(line, options, in_private_key);
                for (const auto& finding : line_scan.findings) {
                    if (!append_finding(report,
                                        SecretScanFinding{relative, line_number, finding.column, finding.kind,
                                                          finding.severity, finding.snippet},
                                        options)) {
                        stop_scanning = true;
                        break;
                    }
                }
                if (line_scan.candidate_limit_reached) {
                    report.findings_truncated = true;
                    report.traversal_truncated = true;
                    stop_scanning = true;
                }
                if (stop_scanning || newline == std::string::npos) {
                    break;
                }
                line_start = newline + 1U;
                ++line_number;
            }
            if (stop_scanning) {
                break;
            }
        }
        for (auto child = child_directories.rbegin(); child != child_directories.rend(); ++child) {
            pending.push_back(std::move(*child));
        }
    }

    std::sort(report.findings.begin(), report.findings.end(),
              [](const SecretScanFinding& left, const SecretScanFinding& right) {
                  if (left.path != right.path) {
                      return left.path < right.path;
                  }
                  if (left.line_number != right.line_number) {
                      return left.line_number < right.line_number;
                  }
                  if (left.column_number != right.column_number) {
                      return left.column_number < right.column_number;
                  }
                  return left.kind < right.kind;
              });
    std::sort(report.skipped_paths.begin(), report.skipped_paths.end(),
              [](const SecretScanSkippedPath& left, const SecretScanSkippedPath& right) {
                  if (left.path != right.path) {
                      return left.path < right.path;
                  }
                  return left.reason < right.reason;
              });
    return report;
}

} // namespace nudglet::diagnostics
