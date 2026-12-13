// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/release_artifact_preflight.h"

#include "nudglet/utility/utf8.h"

#include <nlohmann/json.hpp>
#include <pugixml.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
using NativeRootHandle = HANDLE;
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
using NativeRootHandle = int;
#endif

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;
constexpr std::size_t kMaximumRetainedPathBytes = 32U << 20U;
constexpr std::size_t kArchitectureHeaderBytesPerFile = 4U << 10U;

struct FileRecord {
    std::filesystem::path package_root;
    std::filesystem::path relative_path_native;
    std::string relative_path;
    std::uintmax_t size{};
    NativeRootHandle root_handle{};
};

struct PackageRootHandle {
#ifdef _WIN32
    HANDLE value{INVALID_HANDLE_VALUE};
    ~PackageRootHandle() {
        if (value != INVALID_HANDLE_VALUE) {
            CloseHandle(value);
        }
    }
#else
    int value{-1};
    ~PackageRootHandle() {
        if (value >= 0) {
            ::close(value);
        }
    }
#endif
};

[[nodiscard]] std::optional<std::vector<unsigned char>> read_file_bytes(const FileRecord& file,
                                                                        std::size_t maximum_bytes,
                                                                        bool allow_prefix = false,
                                                                        bool validate_size = true,
                                                                        std::uintmax_t* actual_file_size = nullptr) {
    if (validate_size && !allow_prefix && file.size > maximum_bytes) {
        return std::nullopt;
    }
    std::vector<unsigned char> contents;
#ifdef _WIN32
    const auto full_path = file.package_root / file.relative_path_native;
    HANDLE handle = CreateFileW(full_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct HandleCloser {
        HANDLE value;
        ~HandleCloser() { CloseHandle(value); }
    } closer{handle};
    BY_HANDLE_FILE_INFORMATION information{};
    LARGE_INTEGER actual_size{};
    if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &information) ||
        (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U ||
        !GetFileSizeEx(handle, &actual_size) || actual_size.QuadPart < 0) {
        return std::nullopt;
    }
    const auto size = static_cast<std::uintmax_t>(actual_size.QuadPart);
    if ((validate_size && size != file.size) || size > std::numeric_limits<std::size_t>::max() ||
        (!allow_prefix && size > maximum_bytes)) {
        return std::nullopt;
    }
    if (actual_file_size != nullptr) {
        *actual_file_size = size;
    }
    contents.resize(std::min(static_cast<std::size_t>(size), maximum_bytes));
    std::wstring final_path(32768U, L'\0');
    const auto final_length = GetFinalPathNameByHandleW(handle, final_path.data(),
                                                         static_cast<DWORD>(final_path.size()),
                                                         FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (final_length == 0U || final_length >= final_path.size()) {
        return std::nullopt;
    }
    final_path.resize(final_length);
    std::wstring expected_path(32768U, L'\0');
    const auto expected_length = GetFullPathNameW(full_path.c_str(), static_cast<DWORD>(expected_path.size()),
                                                  expected_path.data(), nullptr);
    if (expected_length == 0U || expected_length >= expected_path.size()) {
        return std::nullopt;
    }
    expected_path.resize(expected_length);
    if (final_path.starts_with(L"\\\\?\\")) {
        final_path.erase(0U, 4U);
    }
    if (expected_path.starts_with(L"\\\\?\\")) {
        expected_path.erase(0U, 4U);
    }
    if (CompareStringOrdinal(final_path.data(), static_cast<int>(final_path.size()), expected_path.data(),
                             static_cast<int>(expected_path.size()), TRUE) != CSTR_EQUAL) {
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset,
                                                                       std::numeric_limits<DWORD>::max()));
        DWORD received = 0U;
        if (!ReadFile(handle, contents.data() + offset, request, &received, nullptr) || received != request) {
            return std::nullopt;
        }
        offset += received;
    }
#else
    const auto root_handle = file.root_handle;
    if (root_handle < 0) {
        return std::nullopt;
    }
    int current_handle = root_handle;
    bool owns_current_handle = false;
    const auto fail = [&]() {
        if (owns_current_handle) {
            ::close(current_handle);
        }
        return std::optional<std::vector<unsigned char>>{};
    };
    std::vector<std::string> components;
    for (const auto& component : file.relative_path_native) {
        const auto text = component.native();
        if (text.empty() || text == "." || text == "..") {
            return fail();
        }
        components.push_back(text);
    }
    if (components.empty()) {
        return fail();
    }
    for (std::size_t index = 0U; index + 1U < components.size(); ++index) {
        const auto next = ::openat(current_handle, components[index].c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            return fail();
        }
        if (owns_current_handle) {
            ::close(current_handle);
        }
        current_handle = next;
        owns_current_handle = true;
    }
    const auto file_handle = ::openat(current_handle, components.back().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (owns_current_handle) {
        ::close(current_handle);
        owns_current_handle = false;
    }
    if (file_handle < 0) {
        return std::nullopt;
    }
    struct FileCloser {
        int value;
        ~FileCloser() { ::close(value); }
    } closer{file_handle};
    struct stat before{};
    if (::fstat(file_handle, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        (validate_size && static_cast<std::uintmax_t>(before.st_size) != file.size)) {
        return std::nullopt;
    }
    const auto size = static_cast<std::uintmax_t>(before.st_size);
    if (size > std::numeric_limits<std::size_t>::max() || (!allow_prefix && size > maximum_bytes)) {
        return std::nullopt;
    }
    if (actual_file_size != nullptr) {
        *actual_file_size = size;
    }
    contents.resize(std::min(static_cast<std::size_t>(size), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto received = ::read(file_handle, contents.data() + offset, contents.size() - offset);
        if (received < 0 && errno == EINTR) {
            continue;
        }
        if (received <= 0) {
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(received);
    }
    struct stat after{};
    if (::fstat(file_handle, &after) != 0 || before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        before.st_size != after.st_size || before.st_mtime != after.st_mtime || before.st_ctime != after.st_ctime) {
        return std::nullopt;
    }
#endif
    return contents;
}

struct Fingerprint {
    std::uint64_t first{14695981039346656037ULL};
    std::uint64_t second{1099511628211ULL};

    friend bool operator==(const Fingerprint&, const Fingerprint&) = default;
};

struct FingerprintKey {
    std::uintmax_t size{};
    Fingerprint fingerprint;

    friend bool operator==(const FingerprintKey&, const FingerprintKey&) = default;
};

struct FingerprintKeyHash {
    [[nodiscard]] std::size_t operator()(const FingerprintKey& key) const noexcept {
        const auto first = static_cast<std::size_t>(key.fingerprint.first);
        const auto second = static_cast<std::size_t>(key.fingerprint.second);
        return first ^ (second + 0x9e3779b9U + (first << 6U) + (first >> 2U)) ^
               static_cast<std::size_t>(key.size);
    }
};

enum class BinaryFormat { pe, elf, macho_thin, macho_fat };

struct BinaryArchitecture {
    bool recognized{};
    bool malformed{};
    BinaryFormat format{BinaryFormat::elf};
    std::vector<ReleaseArtifactArchitecture> architectures;
};

[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    return utility::to_utf8(path.generic_u8string());
}

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        if (character >= 'A' && character <= 'Z') {
            return static_cast<char>(character - 'A' + 'a');
        }
        return static_cast<char>(character);
    });
    return value;
}

[[nodiscard]] std::size_t utf16_length(std::string_view text) noexcept {
    std::size_t count = 0U;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte < 0x80U) {
            ++count;
        } else if (byte >= 0xF0U && byte <= 0xF4U && index + 3U < text.size() &&
                   (static_cast<unsigned char>(text[index + 1U]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 2U]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 3U]) & 0xC0U) == 0x80U) {
            count += 2U;
            index += 3U;
        } else if (byte >= 0xE0U && byte <= 0xEFU && index + 2U < text.size() &&
                   (static_cast<unsigned char>(text[index + 1U]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 2U]) & 0xC0U) == 0x80U) {
            ++count;
            index += 2U;
        } else if (byte >= 0xC2U && byte <= 0xDFU && index + 1U < text.size() &&
                   (static_cast<unsigned char>(text[index + 1U]) & 0xC0U) == 0x80U) {
            ++count;
            ++index;
        } else {
            ++count;
        }
    }
    return count;
}

[[nodiscard]] bool valid_version(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128U) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '.' || character == '+' ||
               character == '-' || character == '_';
    });
}

[[nodiscard]] bool valid_project_relative_path(std::string_view value, std::size_t max_bytes) noexcept {
    if (value.empty() || value.size() > max_bytes || value.front() == '/' || value.find('\\') != value.npos ||
        value.find(':') != value.npos) {
        return false;
    }
    std::size_t component_start = 0U;
    for (std::size_t index = 0U; index <= value.size(); ++index) {
        if (index < value.size() && static_cast<unsigned char>(value[index]) < 0x20U) {
            return false;
        }
        if (index == value.size() || value[index] == '/') {
            const auto component = value.substr(component_start, index - component_start);
            if (component.empty() || component == "." || component == "..") {
                return false;
            }
            component_start = index + 1U;
        }
    }
    return true;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string native;
    native.reserve(value.size());
    for (const auto character : value) {
        native.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return std::filesystem::path(native);
}

[[nodiscard]] std::string normalize_package_path(std::string value, ReleaseArtifactPlatform platform) {
    if (platform != ReleaseArtifactPlatform::linux) {
        value = lowercase_ascii(std::move(value));
    }
    if (platform == ReleaseArtifactPlatform::windows) {
        std::string normalized;
        normalized.reserve(value.size());
        std::size_t component_start = 0U;
        for (std::size_t index = 0U; index <= value.size(); ++index) {
            if (index == value.size() || value[index] == '/') {
                auto component = value.substr(component_start, index - component_start);
                while (!component.empty() && (component.back() == '.' || component.back() == ' ')) {
                    component.pop_back();
                }
                normalized += component;
                if (index != value.size()) {
                    normalized.push_back('/');
                }
                component_start = index + 1U;
            }
        }
        return normalized;
    }
    return value;
}

void add_finding(ReleaseArtifactPreflightReport& report, const ReleaseArtifactPreflightOptions& options,
                 ReleaseArtifactFindingKind kind, ReleaseArtifactFindingSeverity severity,
                 std::string relative_path, std::string message, std::string related_path = {}) {
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(
        {kind, severity, std::move(relative_path), std::move(related_path), std::move(message)});
}

void add_limitation(ReleaseArtifactPreflightReport& report, std::string text) {
    if (std::find(report.limitations.begin(), report.limitations.end(), text) == report.limitations.end()) {
        report.limitations.push_back(std::move(text));
    }
}

[[nodiscard]] bool is_windows_reserved_name(std::string_view component) {
    auto name = lowercase_ascii(std::string(component));
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
        name.pop_back();
    }
    const auto dot = name.find('.');
    if (dot != std::string::npos) {
        name.resize(dot);
    }
    if (name == "con" || name == "prn" || name == "aux" || name == "nul") {
        return true;
    }
    return name.size() == 4U && (name.starts_with("com") || name.starts_with("lpt")) &&
           name[3] >= '1' && name[3] <= '9';
}

[[nodiscard]] bool has_platform_name_problem(std::string_view relative_path,
                                             ReleaseArtifactPlatform platform) {
    if (platform == ReleaseArtifactPlatform::windows) {
        if (utf16_length(relative_path) > 240U || relative_path.find('\\') != relative_path.npos) {
            return true;
        }
    } else if (relative_path.size() > 4096U) {
        return true;
    }

    std::size_t component_start = 0U;
    for (std::size_t index = 0U; index <= relative_path.size(); ++index) {
        if (index == relative_path.size() || relative_path[index] == '/') {
            const auto component = relative_path.substr(component_start, index - component_start);
            if (component.size() > 255U || (platform == ReleaseArtifactPlatform::windows &&
                                            utf16_length(component) > 255U)) {
                return true;
            }
            if (platform == ReleaseArtifactPlatform::windows) {
                if (component.empty() || component.back() == '.' || component.back() == ' ' ||
                    is_windows_reserved_name(component) ||
                    std::any_of(component.begin(), component.end(), [](unsigned char character) {
                        return character < 0x20U || character == '<' || character == '>' || character == ':' ||
                               character == '"' || character == '|' || character == '?' || character == '*';
                    })) {
                    return true;
                }
            } else if (platform == ReleaseArtifactPlatform::macos && component.find(':') != component.npos) {
                return true;
            }
            component_start = index + 1U;
        }
    }
    return false;
}

[[nodiscard]] bool is_debug_artifact(std::string_view relative_path, ReleaseArtifactPlatform platform) {
    const auto lowered = lowercase_ascii(std::string(relative_path));
    std::size_t component_start = 0U;
    while (component_start <= lowered.size()) {
        const auto separator = lowered.find('/', component_start);
        const auto component = std::string_view(lowered).substr(
            component_start, separator == std::string::npos ? lowered.size() - component_start
                                                            : separator - component_start);
        if (component == "debug" || component == "debugging" || component.ends_with(".pdb") ||
            component.ends_with(".ilk") || component.ends_with(".dsym") ||
            component.ends_with(".debug") || component.ends_with("-debug") ||
            component.ends_with("_debug") || component.ends_with("-dbg") ||
            component.ends_with("_dbg")) {
            return true;
        }
        if (platform == ReleaseArtifactPlatform::windows &&
            (component.ends_with("-d.dll") || component.ends_with("_d.dll") ||
             component.ends_with("-d.exe") || component.ends_with("_d.exe") ||
             component.ends_with(".exp"))) {
            return true;
        }
        if (separator == std::string::npos) {
            break;
        }
        component_start = separator + 1U;
    }
    return false;
}

[[nodiscard]] std::uint16_t read_u16(const std::vector<unsigned char>& bytes, std::size_t offset,
                                     bool little_endian) {
    if (offset + 2U > bytes.size()) {
        return 0U;
    }
    if (little_endian) {
        return static_cast<std::uint16_t>(bytes[offset]) |
               static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset + 1U]) << 8U);
    }
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[offset]) << 8U) |
           static_cast<std::uint16_t>(bytes[offset + 1U]);
}

[[nodiscard]] std::uint32_t read_u32(const std::vector<unsigned char>& bytes, std::size_t offset,
                                     bool little_endian) {
    if (offset + 4U > bytes.size()) {
        return 0U;
    }
    std::uint32_t value = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        const auto shift_index = little_endian ? index : 3U - index;
        value |= static_cast<std::uint32_t>(bytes[offset + index]) << (shift_index * 8U);
    }
    return value;
}

[[nodiscard]] std::optional<ReleaseArtifactArchitecture> architecture_from_macho_cpu(std::uint32_t cpu) {
    switch (cpu) {
    case 7U:
        return ReleaseArtifactArchitecture::x86;
    case 0x01000007U:
        return ReleaseArtifactArchitecture::x86_64;
    case 0x0100000CU:
        return ReleaseArtifactArchitecture::arm64;
    default:
        return std::nullopt;
    }
}

[[nodiscard]] BinaryArchitecture identify_binary(const std::vector<unsigned char>& bytes) {
    BinaryArchitecture result;
    if (bytes.size() >= 20U && bytes[0] == 0x7FU && bytes[1] == 'E' && bytes[2] == 'L' &&
        bytes[3] == 'F') {
        result.recognized = true;
        result.format = BinaryFormat::elf;
        if (bytes[5] != 1U && bytes[5] != 2U) {
            result.malformed = true;
            return result;
        }
        const bool little = bytes[5] == 1U;
        const auto machine = read_u16(bytes, 18U, little);
        if (machine == 3U) {
            result.architectures.push_back(ReleaseArtifactArchitecture::x86);
        } else if (machine == 62U) {
            result.architectures.push_back(ReleaseArtifactArchitecture::x86_64);
        } else if (machine == 183U) {
            result.architectures.push_back(ReleaseArtifactArchitecture::arm64);
        } else {
            result.malformed = true;
        }
        return result;
    }

    if (bytes.size() >= 64U && bytes[0] == 'M' && bytes[1] == 'Z') {
        result.recognized = true;
        result.format = BinaryFormat::pe;
        const auto pe_offset = static_cast<std::size_t>(read_u32(bytes, 0x3CU, true));
        if (pe_offset + 6U > bytes.size() || bytes[pe_offset] != 'P' || bytes[pe_offset + 1U] != 'E' ||
            bytes[pe_offset + 2U] != 0U || bytes[pe_offset + 3U] != 0U) {
            result.malformed = true;
            return result;
        }
        const auto machine = read_u16(bytes, pe_offset + 4U, true);
        if (machine == 0x014CU) {
            result.architectures.push_back(ReleaseArtifactArchitecture::x86);
        } else if (machine == 0x8664U) {
            result.architectures.push_back(ReleaseArtifactArchitecture::x86_64);
        } else if (machine == 0xAA64U) {
            result.architectures.push_back(ReleaseArtifactArchitecture::arm64);
        } else {
            result.malformed = true;
        }
        return result;
    }

    if (bytes.size() >= 8U) {
        const std::array<unsigned char, 4U> magic{bytes[0], bytes[1], bytes[2], bytes[3]};
        const bool macho_little = magic == std::array<unsigned char, 4U>{0xCEU, 0xFAU, 0xEDU, 0xFEU} ||
                                  magic == std::array<unsigned char, 4U>{0xCFU, 0xFAU, 0xEDU, 0xFEU};
        const bool macho_big = magic == std::array<unsigned char, 4U>{0xFEU, 0xEDU, 0xFAU, 0xCEU} ||
                               magic == std::array<unsigned char, 4U>{0xFEU, 0xEDU, 0xFAU, 0xCFU};
        if (macho_little || macho_big) {
            result.recognized = true;
            result.format = BinaryFormat::macho_thin;
            const auto architecture = architecture_from_macho_cpu(read_u32(bytes, 4U, macho_little));
            if (architecture) {
                result.architectures.push_back(*architecture);
            } else {
                result.malformed = true;
            }
            return result;
        }

        const bool fat_big = magic == std::array<unsigned char, 4U>{0xCAU, 0xFEU, 0xBAU, 0xBEU} ||
                             magic == std::array<unsigned char, 4U>{0xCAU, 0xFEU, 0xBAU, 0xBFU};
        const bool fat_little = magic == std::array<unsigned char, 4U>{0xBEU, 0xBAU, 0xFEU, 0xCAU} ||
                                magic == std::array<unsigned char, 4U>{0xBFU, 0xBAU, 0xFEU, 0xCAU};
        if (fat_big || fat_little) {
            result.recognized = true;
            result.format = BinaryFormat::macho_fat;
            const auto count = static_cast<std::size_t>(read_u32(bytes, 4U, fat_little));
            const auto stride = magic[3] == 0xBFU || magic[0] == 0xBFU ? 32U : 20U;
            if (count == 0U || count > 32U || 8U + count * stride > bytes.size()) {
                result.malformed = true;
                return result;
            }
            for (std::size_t index = 0U; index < count; ++index) {
                const auto cpu = read_u32(bytes, 8U + index * stride, fat_little);
                const auto architecture = architecture_from_macho_cpu(cpu);
                if (architecture && std::find(result.architectures.begin(), result.architectures.end(),
                                               *architecture) == result.architectures.end()) {
                    result.architectures.push_back(*architecture);
                }
            }
            result.malformed = result.architectures.empty();
            return result;
        }
    }
    return result;
}

[[nodiscard]] bool format_matches_platform(BinaryFormat format, ReleaseArtifactPlatform platform) {
    switch (platform) {
    case ReleaseArtifactPlatform::windows:
        return format == BinaryFormat::pe;
    case ReleaseArtifactPlatform::macos:
        return format == BinaryFormat::macho_thin || format == BinaryFormat::macho_fat;
    case ReleaseArtifactPlatform::linux:
        return format == BinaryFormat::elf;
    }
    return false;
}

[[nodiscard]] bool binary_matches_expected(const BinaryArchitecture& binary,
                                           const ReleaseArtifactPreflightOptions& options) {
    if (binary.malformed || !format_matches_platform(binary.format, options.platform)) {
        return false;
    }
    const auto contains = [&](ReleaseArtifactArchitecture architecture) {
        return std::find(binary.architectures.begin(), binary.architectures.end(), architecture) !=
               binary.architectures.end();
    };
    if (options.architecture == ReleaseArtifactArchitecture::universal) {
        return binary.format == BinaryFormat::macho_fat && contains(ReleaseArtifactArchitecture::x86_64) &&
               contains(ReleaseArtifactArchitecture::arm64);
    }
    return contains(options.architecture);
}

[[nodiscard]] std::optional<Fingerprint> fingerprint_file(const FileRecord& file, std::size_t& bytes_read,
                                                          std::size_t byte_limit) {
    if (file.size > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max()) ||
        static_cast<std::size_t>(file.size) > byte_limit - std::min(bytes_read, byte_limit)) {
        return std::nullopt;
    }
    const auto contents = read_file_bytes(file, byte_limit - std::min(bytes_read, byte_limit));
    if (!contents) {
        return std::nullopt;
    }
    Fingerprint fingerprint;
    for (const auto byte : *contents) {
        fingerprint.first = (fingerprint.first ^ byte) * 1099511628211ULL;
        fingerprint.second = (fingerprint.second ^ (byte + 0x9DU)) * 14029467366897019727ULL;
    }
    bytes_read += contents->size();
    return fingerprint;
}

[[nodiscard]] bool files_equal(const FileRecord& left, const FileRecord& right, std::size_t& bytes_read,
                               std::size_t byte_limit) {
    if (left.size != right.size || left.size > static_cast<std::uintmax_t>(
                                                    std::numeric_limits<std::size_t>::max()) ||
        left.size > static_cast<std::uintmax_t>(byte_limit - std::min(bytes_read, byte_limit)) / 2U) {
        return false;
    }
    const auto comparison_bytes = static_cast<std::size_t>(left.size) * 2U;
    bytes_read += comparison_bytes;
    const auto first = read_file_bytes(left, static_cast<std::size_t>(left.size));
    const auto second = read_file_bytes(right, static_cast<std::size_t>(right.size));
    if (!first || !second) {
        return false;
    }
    return *first == *second;
}

[[nodiscard]] std::string trim_ascii(std::string value) {
    const auto is_space = [](unsigned char character) {
        return character == ' ' || character == '\t' || character == '\r' || character == '\n';
    };
    while (!value.empty() && is_space(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && is_space(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

[[nodiscard]] std::optional<std::string> extract_plist_version(std::string_view text) {
    pugi::xml_document document;
    const auto parsed = document.load_buffer(text.data(), text.size(), pugi::parse_default);
    if (!parsed) {
        return std::nullopt;
    }
    const auto dictionary = document.child("plist").child("dict");
    if (!dictionary) {
        return std::nullopt;
    }
    for (const auto key : {std::string_view{"CFBundleShortVersionString"},
                           std::string_view{"CFBundleVersion"}}) {
        for (auto key_node = dictionary.child("key"); key_node;
             key_node = key_node.next_sibling("key")) {
            if (std::string_view(key_node.text().as_string()) != key) {
                continue;
            }
            auto value_node = key_node.next_sibling();
            while (value_node && value_node.type() != pugi::node_element) {
                value_node = value_node.next_sibling();
            }
            if (!value_node || std::string_view(value_node.name()) != "string") {
                return std::nullopt;
            }
            return std::string(value_node.text().as_string());
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> read_version_metadata(const FileRecord& file,
                                                                ReleaseArtifactVersionFormat format,
                                                                std::size_t maximum_bytes) {
    const auto bytes = read_file_bytes(file, maximum_bytes);
    if (!bytes) {
        return std::nullopt;
    }
    const std::string contents(bytes->begin(), bytes->end());

    if (format == ReleaseArtifactVersionFormat::plain_text) {
        const auto first_line_end = contents.find_first_of("\r\n");
        auto value = trim_ascii(contents.substr(0U, first_line_end));
        if (value.starts_with("version=") || value.starts_with("version:")) {
            value = trim_ascii(value.substr(8U));
        }
        if (valid_version(value)) {
            return value;
        }
        return std::nullopt;
    }
    if (format == ReleaseArtifactVersionFormat::json) {
        try {
            const auto parsed = Json::parse(contents);
            if (!parsed.is_object() || !parsed.contains("version") || !parsed["version"].is_string()) {
                return std::nullopt;
            }
            const auto value = parsed["version"].get<std::string>();
            if (valid_version(value)) {
                return value;
            }
        } catch (const Json::exception&) {
            return std::nullopt;
        }
        return std::nullopt;
    }
    const auto value = extract_plist_version(contents);
    if (value && valid_version(*value)) {
        return value;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<BinaryArchitecture> read_binary_header(const FileRecord& file,
                                                                   std::size_t& bytes_read,
                                                                   std::size_t byte_limit) {
    const auto request_size = static_cast<std::size_t>(
        std::min<std::uintmax_t>(file.size, kArchitectureHeaderBytesPerFile));
    if (request_size == 0U) {
        return BinaryArchitecture{};
    }
    if (request_size > byte_limit - std::min(bytes_read, byte_limit)) {
        return std::nullopt;
    }
    const auto bytes = read_file_bytes(file, request_size, true);
    if (!bytes) {
        return std::nullopt;
    }
    bytes_read += bytes->size();
    return identify_binary(*bytes);
}

[[nodiscard]] OperationErrorCode filesystem_error_code(const std::error_code& error) {
    if (error == std::errc::no_such_file_or_directory) {
        return OperationErrorCode::not_found;
    }
    if (error == std::errc::permission_denied) {
        return OperationErrorCode::permission_denied;
    }
    return OperationErrorCode::io_error;
}

[[nodiscard]] OperationResult<ReleaseArtifactPreflightReport>
validate_options(const ReleaseArtifactPreflightOptions& options) {
    if (!valid_version(options.expected_version)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "A valid expected application version is required."};
    }
    if (options.architecture == ReleaseArtifactArchitecture::universal &&
        options.platform != ReleaseArtifactPlatform::macos) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Universal architecture is supported only for macOS packages."};
    }
    if (options.version_metadata.empty() || options.version_metadata.size() > 100U) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Supply between one and one hundred version metadata files."};
    }
    if (options.required_runtime_libraries.size() > 10'000U || options.required_resources.size() > 10'000U ||
        options.required_license_paths.size() > 10'000U) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The expected package inventory exceeds the supported limit."};
    }
    if (options.maximum_entries == 0U || options.maximum_entries > kReleaseArtifactMaximumEntries ||
        options.maximum_depth == 0U || options.maximum_depth > kReleaseArtifactMaximumDepth ||
        options.maximum_findings == 0U || options.maximum_findings > kReleaseArtifactMaximumFindings ||
        options.maximum_path_bytes == 0U || options.maximum_path_bytes > kReleaseArtifactMaximumPathBytes ||
        options.maximum_metadata_bytes == 0U ||
        options.maximum_metadata_bytes > kReleaseArtifactMaximumMetadataBytes ||
        options.maximum_duplicate_hash_bytes > kReleaseArtifactMaximumDuplicateHashBytes ||
        options.maximum_duplicate_file_bytes > kReleaseArtifactMaximumDuplicateFileBytes ||
        options.maximum_duplicate_comparisons > kReleaseArtifactMaximumDuplicateComparisons ||
        options.maximum_duplicate_comparison_bytes > kReleaseArtifactMaximumDuplicateComparisonBytes ||
        options.maximum_architecture_bytes > kReleaseArtifactMaximumArchitectureBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "A processing limit is zero or exceeds the supported maximum."};
    }

    for (const auto& metadata : options.version_metadata) {
        if (!valid_project_relative_path(metadata.relative_path, options.maximum_path_bytes)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A version metadata path is not a safe project-relative path."};
        }
    }
    for (const auto& resource : options.required_resources) {
        if (!valid_project_relative_path(resource, options.maximum_path_bytes)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A required resource path is not a safe project-relative path."};
        }
    }
    for (const auto& license : options.required_license_paths) {
        if (!valid_project_relative_path(license, options.maximum_path_bytes)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A required license path is not a safe project-relative path."};
        }
    }
    for (const auto& library : options.required_runtime_libraries) {
        if (library.empty() || library.size() > options.maximum_path_bytes || library == "." ||
            library == ".." || library.find_first_of("/\\:") != std::string::npos ||
            std::any_of(library.begin(), library.end(), [](unsigned char character) {
                return character < 0x20U;
            })) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A required runtime library must be a safe basename."};
        }
    }
    return ReleaseArtifactPreflightReport{};
}

[[nodiscard]] bool same_platform_name(std::string_view left, std::string_view right,
                                      ReleaseArtifactPlatform platform) {
    if (platform == ReleaseArtifactPlatform::linux) {
        return left == right;
    }
    return normalize_package_path(std::string(left), platform) ==
           normalize_package_path(std::string(right), platform);
}

} // namespace

OperationResult<ReleaseArtifactPreflightReport>
preflight_release_artifact(const std::filesystem::path& package_root,
                           const ReleaseArtifactPreflightOptions& options,
                           std::stop_token cancellation) {
    const auto validated = validate_options(options);
    if (const auto* error = std::get_if<OperationError>(&validated)) {
        return *error;
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The package preflight was canceled."};
    }

    std::error_code filesystem_error;
    const auto root_status = std::filesystem::symlink_status(package_root, filesystem_error);
    if (filesystem_error) {
        return OperationError{filesystem_error_code(filesystem_error), "Could not inspect the package directory."};
    }
    if (std::filesystem::is_symlink(root_status)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The package root must not be a symbolic link."};
    }
    if (!std::filesystem::is_directory(root_status)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The package root must be an existing directory."};
    }
    const auto package_root_path = std::filesystem::canonical(package_root, filesystem_error);
    if (filesystem_error) {
        return OperationError{filesystem_error_code(filesystem_error),
                              "The package directory could not be resolved safely."};
    }
    PackageRootHandle package_root_handle;
#ifdef _WIN32
    package_root_handle.value = CreateFileW(package_root_path.c_str(), FILE_READ_ATTRIBUTES,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    BY_HANDLE_FILE_INFORMATION root_information{};
    if (package_root_handle.value == INVALID_HANDLE_VALUE ||
        !GetFileInformationByHandle(package_root_handle.value, &root_information) ||
        (root_information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        (root_information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return OperationError{OperationErrorCode::io_error,
                              "The package directory could not be opened without following reparse points."};
    }
#else
    package_root_handle.value = ::open(package_root_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (package_root_handle.value < 0) {
        return OperationError{OperationErrorCode::io_error,
                              "The package directory could not be opened without following symbolic links."};
    }
#endif

    ReleaseArtifactPreflightReport report;
    report.platform = options.platform;
    report.architecture = options.architecture;
    report.expected_version = options.expected_version;
    report.limitations.emplace_back(
        "Runtime library presence is checked against the caller's explicit basename list; dynamic-link dependencies are not inferred.");
    report.limitations.emplace_back(
        "Resource presence is checked against the caller's explicit relative-path list.");
    report.limitations.emplace_back(
        "Architecture checks recognize PE, ELF, and Mach-O headers; scripts and other binary formats are not classified.");
    report.limitations.emplace_back(
        "Debug-binary detection uses conservative filename and directory markers and may need project-specific review.");

    std::unordered_set<std::string> expected_resources;
    std::unordered_set<std::string> found_resources;
    for (const auto& path : options.required_resources) {
        expected_resources.insert(normalize_package_path(path, options.platform));
    }
    std::unordered_set<std::string> expected_licenses;
    std::unordered_set<std::string> found_licenses;
    for (const auto& path : options.required_license_paths) {
        expected_licenses.insert(normalize_package_path(path, options.platform));
    }
    std::unordered_set<std::string> expected_libraries;
    std::unordered_set<std::string> found_libraries;
    for (const auto& name : options.required_runtime_libraries) {
        expected_libraries.insert(options.platform == ReleaseArtifactPlatform::linux ? name
                                                                                     : lowercase_ascii(name));
    }
    std::unordered_map<std::string, std::size_t> metadata_by_path;
    for (std::size_t index = 0U; index < options.version_metadata.size(); ++index) {
        const auto key = normalize_package_path(options.version_metadata[index].relative_path, options.platform);
        if (!metadata_by_path.emplace(key, index).second) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Version metadata paths must be unique for the selected platform."};
        }
    }
    std::vector<bool> metadata_seen(options.version_metadata.size(), false);
    std::unordered_map<std::string, std::string> first_path_by_platform_key;
    std::unordered_map<FingerprintKey, std::vector<FileRecord>, FingerprintKeyHash> duplicate_candidates;
    std::size_t retained_path_bytes = 0U;
    std::size_t duplicate_hash_bytes = 0U;
    std::size_t duplicate_compare_bytes = 0U;
    std::size_t duplicate_comparisons = 0U;
    std::size_t architecture_bytes = 0U;
    bool has_root_license = false;
    std::filesystem::recursive_directory_iterator iterator(package_root_path, filesystem_error);
    const std::filesystem::recursive_directory_iterator end;
    if (filesystem_error) {
        return OperationError{filesystem_error_code(filesystem_error), "Could not enumerate the package directory."};
    }

    while (iterator != end) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The package preflight was canceled."};
        }
        if (report.entries_scanned >= options.maximum_entries) {
            report.scan_truncated = true;
            add_limitation(report, "The package scan stopped at the configured entry limit.");
            break;
        }

        const auto entry = *iterator;
        ++report.entries_scanned;
        const auto relative = entry.path().lexically_relative(package_root_path);
        const auto relative_text = path_text(relative);
        if (relative_text.size() > options.maximum_path_bytes ||
            retained_path_bytes > kMaximumRetainedPathBytes -
                                     std::min(relative_text.size(), kMaximumRetainedPathBytes)) {
            report.scan_truncated = true;
            add_limitation(report, "The package scan stopped at the retained-path memory limit.");
            break;
        }
        retained_path_bytes += relative_text.size();

        if (has_platform_name_problem(relative_text, options.platform)) {
            add_finding(report, options, ReleaseArtifactFindingKind::invalid_platform_name,
                        ReleaseArtifactFindingSeverity::error, relative_text,
                        "The path contains a name that is invalid or exceeds a limit on the target platform.");
        }
        const auto normalized_path = normalize_package_path(relative_text, options.platform);
        const auto [known_name, inserted_name] = first_path_by_platform_key.emplace(normalized_path, relative_text);
        if (!inserted_name && known_name->second != relative_text) {
            add_finding(report, options, ReleaseArtifactFindingKind::platform_name_collision,
                        ReleaseArtifactFindingSeverity::error, relative_text,
                        "This path collides with another package path on the target platform.", known_name->second);
        }

        const auto status = entry.symlink_status(filesystem_error);
        if (filesystem_error) {
            add_finding(report, options, ReleaseArtifactFindingKind::unreadable_entry,
                        ReleaseArtifactFindingSeverity::warning, relative_text,
                        "The package entry metadata could not be read.");
            filesystem_error.clear();
        } else if (std::filesystem::is_symlink(status)) {
            add_finding(report, options, ReleaseArtifactFindingKind::symbolic_link,
                        ReleaseArtifactFindingSeverity::warning, relative_text,
                        "Symbolic links are not inspected or followed during package preflight.");
        } else if (std::filesystem::is_directory(status)) {
            ++report.directories_scanned;
            if (iterator.depth() >= static_cast<int>(options.maximum_depth)) {
                iterator.disable_recursion_pending();
                report.scan_truncated = true;
                add_limitation(report, "Subdirectories deeper than the configured depth were skipped.");
            }
        } else if (std::filesystem::is_regular_file(status)) {
            FileRecord record{package_root_path, relative, relative_text, 0U, package_root_handle.value};
            std::uintmax_t file_size = 0U;
            const auto file_probe = read_file_bytes(record, 0U, true, false, &file_size);
            if (!file_probe) {
                add_finding(report, options, ReleaseArtifactFindingKind::unreadable_entry,
                            ReleaseArtifactFindingSeverity::warning, relative_text,
                            "The file could not be opened safely as a regular package file.");
            } else {
                ++report.files_scanned;
                record.size = file_size;
                if (file_size > std::numeric_limits<std::uintmax_t>::max() - report.package_size_bytes) {
                    report.package_size_bytes = std::numeric_limits<std::uintmax_t>::max();
                    add_finding(report, options, ReleaseArtifactFindingKind::excessive_package_size,
                                ReleaseArtifactFindingSeverity::error, {},
                                "The package size exceeded the representable size range.");
                } else {
                    report.package_size_bytes += file_size;
                }

                const auto basename = path_text(entry.path().filename());
                const auto normalized_basename = options.platform == ReleaseArtifactPlatform::linux
                                                     ? basename
                                                     : lowercase_ascii(basename);
                if (expected_libraries.contains(normalized_basename)) {
                    found_libraries.insert(normalized_basename);
                }
                if (expected_resources.contains(normalized_path)) {
                    found_resources.insert(normalized_path);
                }
                if (expected_licenses.contains(normalized_path)) {
                    found_licenses.insert(normalized_path);
                }
                const auto parent = relative.parent_path();
                const auto parent_text = path_text(parent);
                const auto folded_basename = lowercase_ascii(basename);
                if (parent.empty() && (folded_basename == "license" || folded_basename == "license.txt" ||
                                       folded_basename == "copying" || folded_basename == "copying.txt" ||
                                       folded_basename == "notice" || folded_basename == "notice.txt")) {
                    has_root_license = true;
                }

                const auto metadata_position = metadata_by_path.find(normalized_path);
                if (metadata_position != metadata_by_path.end()) {
                    const auto metadata_index = metadata_position->second;
                    metadata_seen[metadata_index] = true;
                    const auto version = read_version_metadata(record, options.version_metadata[metadata_index].format,
                                                               options.maximum_metadata_bytes);
                    if (!version || *version != options.expected_version) {
                        add_finding(report, options, ReleaseArtifactFindingKind::incorrect_version_metadata,
                                    ReleaseArtifactFindingSeverity::error, relative_text,
                                    "The version metadata is unreadable, malformed, or differs from the expected application version.");
                    }
                }

                if (is_debug_artifact(relative_text, options.platform)) {
                    add_finding(report, options, ReleaseArtifactFindingKind::unexpected_debug_binary,
                                ReleaseArtifactFindingSeverity::warning, relative_text,
                                "The path matches a common debug-artifact naming pattern.");
                }

                if (file_size <= kArchitectureHeaderBytesPerFile) {
                    const auto binary = read_binary_header(record, architecture_bytes,
                                                           options.maximum_architecture_bytes);
                    if (!binary) {
                        report.architecture_checks_truncated = true;
                        add_limitation(report, "Some binary headers could not be read within the architecture scan limit.");
                    } else if (binary->recognized && !binary_matches_expected(*binary, options)) {
                        add_finding(report, options, ReleaseArtifactFindingKind::incorrect_architecture,
                                    ReleaseArtifactFindingSeverity::error, relative_text,
                                    "The binary format or architecture does not match the target package profile.");
                    }
                } else {
                    const auto binary = read_binary_header(record, architecture_bytes,
                                                           options.maximum_architecture_bytes);
                    if (!binary) {
                        report.architecture_checks_truncated = true;
                        add_limitation(report, "Some binary headers could not be read within the architecture scan limit.");
                    } else if (binary->recognized && !binary_matches_expected(*binary, options)) {
                        add_finding(report, options, ReleaseArtifactFindingKind::incorrect_architecture,
                                    ReleaseArtifactFindingSeverity::error, relative_text,
                                    "The binary format or architecture does not match the target package profile.");
                    }
                }

                const auto& duplicate_record = record;
                if (file_size <= options.maximum_duplicate_file_bytes &&
                    file_size <= options.maximum_duplicate_hash_bytes) {
                    const auto fingerprint = fingerprint_file(duplicate_record, duplicate_hash_bytes,
                                                               options.maximum_duplicate_hash_bytes);
                    if (!fingerprint) {
                        report.duplicate_checks_truncated = true;
                        add_limitation(report, "Some duplicate-file fingerprints were skipped at the configured byte limit.");
                    } else {
                        auto& candidates = duplicate_candidates[{file_size, *fingerprint}];
                        bool duplicate_found = false;
                        for (const auto& candidate : candidates) {
                            if (duplicate_comparisons >= options.maximum_duplicate_comparisons ||
                                file_size > static_cast<std::uintmax_t>(
                                                (options.maximum_duplicate_comparison_bytes -
                                                 std::min(duplicate_compare_bytes,
                                                          options.maximum_duplicate_comparison_bytes)) /
                                                2U)) {
                                report.duplicate_checks_truncated = true;
                                add_limitation(report,
                                               "Exact duplicate checks stopped at the configured comparison limit.");
                                break;
                            }
                            ++duplicate_comparisons;
                            if (files_equal(duplicate_record, candidate, duplicate_compare_bytes,
                                            options.maximum_duplicate_comparison_bytes)) {
                                add_finding(report, options, ReleaseArtifactFindingKind::duplicate_file_contents,
                                            ReleaseArtifactFindingSeverity::warning, relative_text,
                                            "This file has identical contents to another package file.",
                                            candidate.relative_path);
                                duplicate_found = true;
                                break;
                            }
                        }
                        if (!duplicate_found) {
                            candidates.push_back(duplicate_record);
                        }
                    }
                } else {
                    report.duplicate_checks_truncated = true;
                    add_limitation(report, "Files above the duplicate-scan size limit were not compared.");
                }
            }
        } else {
            add_finding(report, options, ReleaseArtifactFindingKind::unreadable_entry,
                        ReleaseArtifactFindingSeverity::warning, relative_text,
                        "The package entry is not a regular file or directory and was not inspected.");
        }

        iterator.increment(filesystem_error);
        if (filesystem_error) {
            return OperationError{filesystem_error_code(filesystem_error),
                                  "The package directory could not be scanned completely."};
        }
    }

    if (report.package_size_bytes > options.maximum_package_size_bytes) {
        add_finding(report, options, ReleaseArtifactFindingKind::excessive_package_size,
                    ReleaseArtifactFindingSeverity::error, {},
                    "The package exceeds the configured maximum size.");
    }
    if (!report.scan_truncated) {
    for (const auto& library : options.required_runtime_libraries) {
        const auto normalized = options.platform == ReleaseArtifactPlatform::linux ? library
                                                                                    : lowercase_ascii(library);
        if (!found_libraries.contains(normalized)) {
            add_finding(report, options, ReleaseArtifactFindingKind::missing_runtime_library,
                        ReleaseArtifactFindingSeverity::error, library,
                        "A required runtime library was not found in the package.");
        }
    }
    for (std::size_t index = 0U; index < options.required_resources.size(); ++index) {
        const auto& path = options.required_resources[index];
        if (!found_resources.contains(normalize_package_path(path, options.platform))) {
            add_finding(report, options, ReleaseArtifactFindingKind::missing_resource,
                        ReleaseArtifactFindingSeverity::error, path,
                        "A required package resource was not found.");
        }
    }
    for (const auto& path : options.required_license_paths) {
        const auto normalized = normalize_package_path(path, options.platform);
        if (!found_licenses.contains(normalized)) {
            add_finding(report, options, ReleaseArtifactFindingKind::missing_license,
                        ReleaseArtifactFindingSeverity::error, path,
                        "A required license file was not found.");
        }
    }
    if (options.required_license_paths.empty() && !has_root_license) {
        add_finding(report, options, ReleaseArtifactFindingKind::missing_license,
                    ReleaseArtifactFindingSeverity::error, {},
                    "No recognized root-level license or notice file was found.");
    }
    for (std::size_t index = 0U; index < options.version_metadata.size(); ++index) {
        if (!metadata_seen[index]) {
            add_finding(report, options, ReleaseArtifactFindingKind::missing_version_metadata,
                        ReleaseArtifactFindingSeverity::error, options.version_metadata[index].relative_path,
                        "A required version metadata file was not found.");
        }
    }
    } else {
        add_limitation(report, "Required-content absence checks were skipped because the package scan was incomplete.");
    }
    if (report.findings_truncated) {
        add_limitation(report, "The findings list reached its configured limit and was truncated.");
    }
    return report;
}

std::string_view to_string(ReleaseArtifactPlatform value) noexcept {
    switch (value) {
    case ReleaseArtifactPlatform::windows:
        return "windows";
    case ReleaseArtifactPlatform::macos:
        return "macos";
    case ReleaseArtifactPlatform::linux:
        return "linux";
    }
    return "unknown";
}

std::string_view to_string(ReleaseArtifactArchitecture value) noexcept {
    switch (value) {
    case ReleaseArtifactArchitecture::x86:
        return "x86";
    case ReleaseArtifactArchitecture::x86_64:
        return "x86_64";
    case ReleaseArtifactArchitecture::arm64:
        return "arm64";
    case ReleaseArtifactArchitecture::universal:
        return "universal";
    }
    return "unknown";
}

std::string_view to_string(ReleaseArtifactVersionFormat value) noexcept {
    switch (value) {
    case ReleaseArtifactVersionFormat::plain_text:
        return "plain_text";
    case ReleaseArtifactVersionFormat::json:
        return "json";
    case ReleaseArtifactVersionFormat::plist_xml:
        return "plist_xml";
    }
    return "unknown";
}

std::string_view to_string(ReleaseArtifactFindingKind value) noexcept {
    switch (value) {
    case ReleaseArtifactFindingKind::missing_runtime_library:
        return "missing_runtime_library";
    case ReleaseArtifactFindingKind::missing_resource:
        return "missing_resource";
    case ReleaseArtifactFindingKind::incorrect_architecture:
        return "incorrect_architecture";
    case ReleaseArtifactFindingKind::unexpected_debug_binary:
        return "unexpected_debug_binary";
    case ReleaseArtifactFindingKind::missing_license:
        return "missing_license";
    case ReleaseArtifactFindingKind::missing_version_metadata:
        return "missing_version_metadata";
    case ReleaseArtifactFindingKind::incorrect_version_metadata:
        return "incorrect_version_metadata";
    case ReleaseArtifactFindingKind::duplicate_file_contents:
        return "duplicate_file_contents";
    case ReleaseArtifactFindingKind::excessive_package_size:
        return "excessive_package_size";
    case ReleaseArtifactFindingKind::invalid_platform_name:
        return "invalid_platform_name";
    case ReleaseArtifactFindingKind::platform_name_collision:
        return "platform_name_collision";
    case ReleaseArtifactFindingKind::symbolic_link:
        return "symbolic_link";
    case ReleaseArtifactFindingKind::unreadable_entry:
        return "unreadable_entry";
    }
    return "unknown";
}

std::string_view to_string(ReleaseArtifactFindingSeverity value) noexcept {
    switch (value) {
    case ReleaseArtifactFindingSeverity::warning:
        return "warning";
    case ReleaseArtifactFindingSeverity::error:
        return "error";
    }
    return "warning";
}

} // namespace nudglet::diagnostics
