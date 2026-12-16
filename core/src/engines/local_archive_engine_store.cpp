// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/local_archive_engine_store.h"

#include "nudglet/diagnostics/archive_inspector.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <initializer_list>
#include <limits>
#include <set>
#include <span>
#include <system_error>
#include <utility>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::engines {
namespace {

using Json = nlohmann::json;
constexpr std::string_view kManifestName = "manifest.json";
constexpr std::string_view kStoreMarkerName = ".nudglet-store.json";
constexpr std::string_view kManifestManager = "nudglet-local-archive-engine-store-v1";
constexpr std::size_t kMetadataTextMaximum = 4'096U;
constexpr std::size_t kMetadataCollectionMaximum = 1'024U;
constexpr std::size_t kManifestTreeMaximum = kLocalEngineMaximumArchiveEntries;
constexpr std::size_t kDigestHexSize = 64U;

[[nodiscard]] EngineManagerError failure(EngineManagerErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool regular_file_status(const std::filesystem::file_status& status) noexcept {
    return status.type() == std::filesystem::file_type::regular;
}

[[nodiscard]] bool directory_status(const std::filesystem::file_status& status) noexcept {
    return status.type() == std::filesystem::file_type::directory;
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::string lowercase_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char character) {
        return static_cast<char>(character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character);
    });
    return result;
}

[[nodiscard]] bool valid_hex_sha256(std::string_view value) noexcept {
    return value.size() == kDigestHexSize &&
           std::all_of(value.begin(), value.end(), [](unsigned char character) {
               return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') ||
                      (character >= 'A' && character <= 'F');
           });
}

[[nodiscard]] bool valid_checksum(const EngineChecksum& checksum) noexcept {
    return lowercase_ascii(checksum.algorithm) == "sha256" && valid_hex_sha256(checksum.hexadecimal_digest);
}

[[nodiscard]] bool text_valid(std::string_view value, std::size_t maximum = kMetadataTextMaximum) noexcept {
    return !value.empty() && value.size() <= maximum && value.find('\0') == std::string_view::npos;
}

[[nodiscard]] bool has_exact_keys(const Json& value, std::initializer_list<std::string_view> keys) {
    if (!value.is_object() || value.size() != keys.size()) return false;
    return std::all_of(keys.begin(), keys.end(), [&](std::string_view key) { return value.contains(key); });
}

[[nodiscard]] bool valid_identifier(std::string_view value) noexcept {
    return !value.empty() && value.size() <= 128U && value.front() >= 'a' && value.front() <= 'z' &&
           std::all_of(value.begin(), value.end(), [](unsigned char character) {
               return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                      character == '-' || character == '_' || character == '.';
           });
}

[[nodiscard]] bool digest(std::span<const std::byte> input, std::string& output) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned int written = 0U;
    if (EVP_Digest(input.data(), input.size(), bytes.data(), &written, EVP_sha256(), nullptr) != 1 || written != 32U) {
        return false;
    }
    constexpr char digits[] = "0123456789abcdef";
    output.resize(kDigestHexSize);
    for (std::size_t index = 0U; index < 32U; ++index) {
        output[index * 2U] = digits[bytes[index] >> 4U];
        output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
    }
    return true;
}

[[nodiscard]] std::string digest_text(std::string_view input) {
    std::string output;
    const auto bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(input.data()), input.size()};
    if (!digest(bytes, output)) return {};
    return output;
}

[[nodiscard]] bool digest_equal(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0U; index < left.size(); ++index) {
        const auto a = static_cast<unsigned char>(left[index]);
        const auto b = static_cast<unsigned char>(right[index]);
        const auto lower = [](unsigned char value) {
            return static_cast<unsigned char>(value >= 'A' && value <= 'F' ? value + ('a' - 'A') : value);
        };
        if (lower(a) != lower(b)) return false;
    }
    return true;
}

[[nodiscard]] bool no_reparse_ancestors(const std::filesystem::path& input) {
#ifdef _WIN32
    const auto absolute = std::filesystem::absolute(input).lexically_normal();
    std::filesystem::path current = absolute.root_path();
    for (const auto& component : absolute.relative_path()) {
        current /= component;
        const DWORD attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
            continue;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) return false;
    }
    return true;
#else
    const auto absolute = std::filesystem::absolute(input).lexically_normal();
    std::filesystem::path current = absolute.root_path();
    for (const auto& component : absolute.relative_path()) {
        current /= component;
        std::error_code error;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error == std::errc::no_such_file_or_directory) {
            error.clear();
            continue;
        }
        if (error || std::filesystem::is_symlink(status)) return false;
    }
    return true;
#endif
}

[[nodiscard]] EngineManagerResult<std::vector<std::byte>> read_regular_file_no_follow(
    const std::filesystem::path& path, std::size_t maximum_bytes) {
    if (path.empty() || !no_reparse_ancestors(path)) {
        return failure(EngineManagerErrorCode::invalid_request,
                       "The local artifact or manifest path contains a symbolic link or reparse point.");
    }
#ifdef _WIN32
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return failure(GetLastError() == ERROR_ACCESS_DENIED ? EngineManagerErrorCode::permission_denied
                                                              : EngineManagerErrorCode::io_error,
                       "The local file could not be opened safely.");
    }
    BY_HANDLE_FILE_INFORMATION information{};
    LARGE_INTEGER size{};
    const bool valid = GetFileInformationByHandle(handle, &information) != 0 &&
                       GetFileSizeEx(handle, &size) != 0 && GetFileType(handle) == FILE_TYPE_DISK &&
                       (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       size.QuadPart >= 0 && static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(handle);
        return failure(EngineManagerErrorCode::invalid_request,
                       "The local file is not a bounded regular file or exceeds its configured size limit.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD received = 0U;
        if (ReadFile(handle, bytes.data() + offset, requested, &received, nullptr) == 0 || received == 0U) {
            CloseHandle(handle);
            return failure(EngineManagerErrorCode::io_error, "The local file could not be read completely.");
        }
        offset += received;
    }
    LARGE_INTEGER final_size{};
    const bool unchanged = GetFileSizeEx(handle, &final_size) != 0 && final_size.QuadPart == size.QuadPart;
    CloseHandle(handle);
    if (!unchanged) {
        return failure(EngineManagerErrorCode::integrity_failure, "The local file changed while it was being read.");
    }
    return bytes;
#else
    const auto absolute = std::filesystem::absolute(path).lexically_normal();
    int directory = ::open(absolute.root_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        return failure(EngineManagerErrorCode::io_error, "The local file path could not be opened safely.");
    }
    std::vector<std::filesystem::path> components;
    for (const auto& component : absolute.relative_path()) components.push_back(component);
    if (components.empty()) {
        ::close(directory);
        return failure(EngineManagerErrorCode::invalid_request, "A regular local file path is required.");
    }
    for (std::size_t index = 0U; index + 1U < components.size(); ++index) {
        const int next = ::openat(directory, components[index].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(directory);
        directory = next;
        if (directory < 0) {
            return failure(EngineManagerErrorCode::invalid_request,
                           "The local file path contains a missing or linked parent directory.");
        }
    }
    const int file = ::openat(directory, components.back().c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    ::close(directory);
    if (file < 0) {
        return failure(errno == EACCES ? EngineManagerErrorCode::permission_denied : EngineManagerErrorCode::io_error,
                       "The local file could not be opened without following links.");
    }
    struct stat before {};
    if (::fstat(file, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(file);
        return failure(EngineManagerErrorCode::invalid_request,
                       "The local file is not a bounded regular file or exceeds its configured size limit.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto received = ::read(file, bytes.data() + offset, bytes.size() - offset);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) {
            ::close(file);
            return failure(EngineManagerErrorCode::io_error, "The local file could not be read completely.");
        }
        offset += static_cast<std::size_t>(received);
    }
    struct stat after {};
    const bool unchanged = ::fstat(file, &after) == 0 && before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
                           before.st_size == after.st_size;
    ::close(file);
    if (!unchanged) {
        return failure(EngineManagerErrorCode::integrity_failure, "The local file changed while it was being read.");
    }
    return bytes;
#endif
}

[[nodiscard]] bool write_new_file(const std::filesystem::path& path, std::string_view contents) {
#ifdef _WIN32
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const DWORD requested = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(handle, contents.data() + offset, requested, &written, nullptr) == 0 || written == 0U) {
            CloseHandle(handle);
            DeleteFileW(path.c_str());
            return false;
        }
        offset += written;
    }
    const bool flushed = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    if (!flushed) DeleteFileW(path.c_str());
    return flushed;
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0) return false;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto written = ::write(descriptor, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            ::close(descriptor);
            ::unlink(path.c_str());
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    const bool flushed = ::fsync(descriptor) == 0;
    ::close(descriptor);
    if (!flushed) ::unlink(path.c_str());
    return flushed;
#endif
}

[[nodiscard]] bool create_private_directory(const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::create_directory(path, error) || error) return false;
#ifndef _WIN32
    std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return false;
    }
#endif
    return true;
}

[[nodiscard]] bool ensure_store_root(const std::filesystem::path& root, bool create) {
    if (root.empty() || !root.is_absolute() || !no_reparse_ancestors(root)) return false;
    std::error_code error;
    auto status = std::filesystem::symlink_status(root, error);
    if (error == std::errc::no_such_file_or_directory && create) {
        error.clear();
        std::filesystem::create_directories(root, error);
        if (error) return false;
        status = std::filesystem::symlink_status(root, error);
    }
    if (error || !directory_status(status)) return false;
#ifndef _WIN32
    std::filesystem::permissions(root, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    if (error) return false;
#endif
    return true;
}

[[nodiscard]] std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> random(bytes);
    if (bytes == 0U || RAND_bytes(random.data(), static_cast<int>(random.size())) != 1) return {};
    constexpr char digits[] = "0123456789abcdef";
    std::string result(random.size() * 2U, '\0');
    for (std::size_t index = 0U; index < random.size(); ++index) {
        result[index * 2U] = digits[random[index] >> 4U];
        result[index * 2U + 1U] = digits[random[index] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::string version_directory(std::string_view version) {
    const auto hash = digest_text(version);
    return hash.empty() ? std::string{} : "v-" + hash;
}

[[nodiscard]] Json checksum_json(const EngineChecksum& checksum) {
    return Json{{"algorithm", checksum.algorithm}, {"hexadecimal_digest", checksum.hexadecimal_digest}};
}

[[nodiscard]] bool parse_checksum(const Json& value, EngineChecksum& output) {
    if (!value.is_object() || value.size() != 2U || !value.contains("algorithm") ||
        !value["algorithm"].is_string() || !value.contains("hexadecimal_digest") ||
        !value["hexadecimal_digest"].is_string()) return false;
    output = {value["algorithm"].get<std::string>(), value["hexadecimal_digest"].get<std::string>()};
    return valid_checksum(output);
}

[[nodiscard]] Json metadata_json(const EngineMetadata& metadata) {
    Json license = nullptr;
    if (metadata.license) {
        license = Json{{"identifier", metadata.license->identifier}, {"display_name", metadata.license->display_name},
                       {"full_text", metadata.license->full_text ? Json(*metadata.license->full_text) : Json(nullptr)},
                       {"information_url", metadata.license->information_url ? Json(*metadata.license->information_url)
                                                                             : Json(nullptr)}};
    }
    Json dependencies = nullptr;
    if (metadata.dependencies) {
        dependencies = Json::array();
        for (const auto& item : *metadata.dependencies) {
            dependencies.push_back(Json{{"engine_id", item.engine_id},
                                        {"exact_version", item.exact_version ? Json(*item.exact_version) : Json(nullptr)}});
        }
    }
    Json platforms = nullptr;
    if (metadata.supported_platforms) {
        platforms = Json::array();
        for (const auto value : *metadata.supported_platforms) platforms.push_back(to_string(value));
    }
    Json capabilities = nullptr;
    if (metadata.capabilities) capabilities = *metadata.capabilities;
    Json checksum = metadata.checksum ? checksum_json(*metadata.checksum) : Json(nullptr);
    Json signature = nullptr;
    if (metadata.signature) {
        signature = Json{{"format", metadata.signature->format}, {"expected_signer", metadata.signature->expected_signer},
                         {"expected_key_id", metadata.signature->expected_key_id ? Json(*metadata.signature->expected_key_id)
                                                                                : Json(nullptr)},
                         {"signature_sha256", metadata.signature->signature_sha256 ? Json(*metadata.signature->signature_sha256)
                                                                                    : Json(nullptr)}};
    }
    return Json{{"id", metadata.id},
                {"kind", to_string(metadata.kind)},
                {"display_name", metadata.display_name},
                {"description", metadata.description ? Json(*metadata.description) : Json(nullptr)},
                {"version", metadata.version ? Json(*metadata.version) : Json(nullptr)},
                {"package_size_bytes", metadata.package_size_bytes ? Json(*metadata.package_size_bytes) : Json(nullptr)},
                {"installed_size_bytes", metadata.installed_size_bytes ? Json(*metadata.installed_size_bytes) : Json(nullptr)},
                {"license", std::move(license)},
                {"dependencies", std::move(dependencies)},
                {"supported_platforms", std::move(platforms)},
                {"capabilities", std::move(capabilities)},
                {"checksum", std::move(checksum)},
                {"signature", std::move(signature)}};
}

[[nodiscard]] bool enum_value(std::string_view name, EngineKind& value) {
    constexpr std::array values{EngineKind::tesseract, EngineKind::ocr_language_pack, EngineKind::ffmpeg,
                                EngineKind::whisper_cpp, EngineKind::opencv_extensions, EngineKind::onnx_runtime,
                                EngineKind::local_ai_model, EngineKind::other};
    for (const auto candidate : values) if (to_string(candidate) == name) { value = candidate; return true; }
    return false;
}

[[nodiscard]] bool enum_value(std::string_view name, EnginePlatform& value) {
    constexpr std::array values{EnginePlatform::windows_x64, EnginePlatform::windows_arm64, EnginePlatform::macos_x64,
                                EnginePlatform::macos_arm64, EnginePlatform::linux_x64, EnginePlatform::linux_arm64};
    for (const auto candidate : values) if (to_string(candidate) == name) { value = candidate; return true; }
    return false;
}

[[nodiscard]] bool enum_value(std::string_view name, EngineSignatureState& value) {
    constexpr std::array values{EngineSignatureState::not_provided, EngineSignatureState::verified,
                                EngineSignatureState::verification_unavailable, EngineSignatureState::invalid};
    for (const auto candidate : values) if (to_string(candidate) == name) { value = candidate; return true; }
    return false;
}

[[nodiscard]] bool optional_text(const Json& object, std::string_view key, std::optional<std::string>& output,
                                 std::size_t maximum = kMetadataTextMaximum) {
    const auto& value = object.at(key);
    if (value.is_null()) { output.reset(); return true; }
    if (!value.is_string()) return false;
    auto text = value.get<std::string>();
    if (!text_valid(text, maximum)) return false;
    output = std::move(text);
    return true;
}

[[nodiscard]] bool optional_u64(const Json& object, std::string_view key, std::optional<std::uint64_t>& output) {
    const auto& value = object.at(key);
    if (value.is_null()) { output.reset(); return true; }
    if (!value.is_number_unsigned()) return false;
    output = value.get<std::uint64_t>();
    return true;
}

[[nodiscard]] bool parse_metadata(const Json& value, EngineMetadata& output) {
    if (!has_exact_keys(value, {"id", "kind", "display_name", "description", "version", "package_size_bytes",
                                "installed_size_bytes", "license", "dependencies", "supported_platforms",
                                "capabilities", "checksum", "signature"}) ||
        !value.contains("id") || !value["id"].is_string() ||
        !value.contains("kind") || !value["kind"].is_string() || !value.contains("display_name") ||
        !value["display_name"].is_string()) return false;
    output.id = value["id"].get<std::string>();
    output.display_name = value["display_name"].get<std::string>();
    if (!valid_identifier(output.id) || !text_valid(output.display_name)) return false;
    if (!enum_value(value["kind"].get<std::string>(), output.kind) ||
        !optional_text(value, "description", output.description) || !optional_text(value, "version", output.version, 128U) ||
        !optional_u64(value, "package_size_bytes", output.package_size_bytes) ||
        !optional_u64(value, "installed_size_bytes", output.installed_size_bytes)) return false;

    const auto& license = value.at("license");
    if (license.is_null()) output.license.reset();
    else {
        if (!has_exact_keys(license, {"identifier", "display_name", "full_text", "information_url"}) ||
            !license.contains("identifier") ||
            !license["identifier"].is_string() || !license.contains("display_name") ||
            !license["display_name"].is_string()) return false;
        EngineLicense parsed;
        parsed.identifier = license["identifier"].get<std::string>();
        parsed.display_name = license["display_name"].get<std::string>();
        if (!text_valid(parsed.identifier) || !text_valid(parsed.display_name) ||
            !optional_text(license, "full_text", parsed.full_text, 1U << 20U) ||
            !optional_text(license, "information_url", parsed.information_url, 2'048U)) return false;
        output.license = std::move(parsed);
    }

    const auto& dependencies = value.at("dependencies");
    if (dependencies.is_null()) output.dependencies.reset();
    else {
        if (!dependencies.is_array() || dependencies.size() > kMetadataCollectionMaximum) return false;
        std::vector<EngineDependency> parsed;
        parsed.reserve(dependencies.size());
        for (const auto& item : dependencies) {
            if (!has_exact_keys(item, {"engine_id", "exact_version"}) || !item.contains("engine_id") ||
                !item["engine_id"].is_string()) return false;
            EngineDependency dependency;
            dependency.engine_id = item["engine_id"].get<std::string>();
            if (!valid_identifier(dependency.engine_id) || !optional_text(item, "exact_version", dependency.exact_version, 128U))
                return false;
            parsed.push_back(std::move(dependency));
        }
        output.dependencies = std::move(parsed);
    }

    const auto& platforms = value.at("supported_platforms");
    if (platforms.is_null()) output.supported_platforms.reset();
    else {
        if (!platforms.is_array() || platforms.size() > 32U) return false;
        std::vector<EnginePlatform> parsed;
        for (const auto& item : platforms) {
            EnginePlatform platform{};
            if (!item.is_string() || !enum_value(item.get<std::string>(), platform)) return false;
            parsed.push_back(platform);
        }
        output.supported_platforms = std::move(parsed);
    }

    const auto& capabilities = value.at("capabilities");
    if (capabilities.is_null()) output.capabilities.reset();
    else {
        if (!capabilities.is_array() || capabilities.size() > kMetadataCollectionMaximum) return false;
        std::vector<std::string> parsed;
        for (const auto& item : capabilities) {
            if (!item.is_string()) return false;
            auto text = item.get<std::string>();
            if (!text_valid(text)) return false;
            parsed.push_back(std::move(text));
        }
        output.capabilities = std::move(parsed);
    }

    const auto& checksum = value.at("checksum");
    if (checksum.is_null()) output.checksum.reset();
    else {
        EngineChecksum parsed;
        if (!parse_checksum(checksum, parsed)) return false;
        output.checksum = std::move(parsed);
    }
    const auto& signature = value.at("signature");
    if (signature.is_null()) output.signature.reset();
    else {
        if (!has_exact_keys(signature, {"format", "expected_signer", "expected_key_id", "signature_sha256"}) ||
            !signature.contains("format") ||
            !signature["format"].is_string() || !signature.contains("expected_signer") ||
            !signature["expected_signer"].is_string()) return false;
        EngineSignatureMetadata parsed;
        parsed.format = signature["format"].get<std::string>();
        parsed.expected_signer = signature["expected_signer"].get<std::string>();
        if (!text_valid(parsed.format) || !text_valid(parsed.expected_signer) ||
            !optional_text(signature, "expected_key_id", parsed.expected_key_id) ||
            !optional_text(signature, "signature_sha256", parsed.signature_sha256, 64U) ||
            (parsed.signature_sha256 && !valid_hex_sha256(*parsed.signature_sha256))) return false;
        output.signature = std::move(parsed);
    }
    return true;
}

struct TreeEntry {
    std::string path;
    std::string kind;
    std::uint64_t size{};
    std::string sha256;

    friend bool operator==(const TreeEntry&, const TreeEntry&) = default;
};

[[nodiscard]] Json tree_json(const std::vector<TreeEntry>& tree) {
    Json result = Json::array();
    for (const auto& item : tree) {
        result.push_back(Json{{"path", item.path}, {"kind", item.kind}, {"size", item.size},
                              {"sha256", item.sha256.empty() ? Json(nullptr) : Json(item.sha256)}});
    }
    return result;
}

[[nodiscard]] bool safe_relative_member(std::string_view path) noexcept {
    if (path.empty() || path.size() > 4'096U || path.front() == '/' || path.find('\\') != std::string_view::npos ||
        path.find(':') != std::string_view::npos || path.find('\0') != std::string_view::npos) return false;
    std::size_t begin = 0U;
    while (begin <= path.size()) {
        const auto end = path.find('/', begin);
        const auto length = end == std::string_view::npos ? path.size() - begin : end - begin;
        const auto segment = path.substr(begin, length);
        if (segment.empty() || segment == "." || segment == ".." || segment.back() == '.' || segment.back() == ' ')
            return false;
        const auto dot = segment.find('.');
        const auto base = segment.substr(0U, dot);
        std::string lowered(base);
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char character) {
            return static_cast<char>(character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character);
        });
        if (lowered == "con" || lowered == "prn" || lowered == "aux" || lowered == "nul" ||
            (lowered.size() == 4U && (lowered.starts_with("com") || lowered.starts_with("lpt")) &&
             lowered[3] >= '1' && lowered[3] <= '9')) return false;
        for (const unsigned char character : segment) if (character < 0x20U || character == 0x7fU) return false;
        if (end == std::string_view::npos) break;
        begin = end + 1U;
    }
    return true;
}

[[nodiscard]] EngineManagerResult<std::vector<TreeEntry>> scan_tree(const std::filesystem::path& directory,
                                                                    bool include_root_manifest) {
    std::vector<TreeEntry> entries;
    std::uint64_t expanded = 0U;
    std::error_code error;
    std::filesystem::recursive_directory_iterator iterator(directory, std::filesystem::directory_options::none, error);
    if (error) return failure(EngineManagerErrorCode::io_error, "The installed engine tree could not be enumerated safely.");
    for (const auto end = std::filesystem::recursive_directory_iterator{}; iterator != end; iterator.increment(error)) {
        if (error || entries.size() >= kManifestTreeMaximum) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The installed engine tree could not be enumerated within its entry limit.");
        }
        const auto status = iterator->symlink_status(error);
        if (error || std::filesystem::is_symlink(status)) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The installed engine contains a symbolic link or unreadable path.");
        }
        const auto relative_path = iterator->path().lexically_relative(directory);
        const std::string relative = path_utf8(relative_path);
        if (!safe_relative_member(relative)) {
            return failure(EngineManagerErrorCode::integrity_failure, "The installed engine contains an unsafe relative path.");
        }
        if (!include_root_manifest && relative == kManifestName) continue;
        TreeEntry entry;
        entry.path = relative;
        if (directory_status(status)) {
            entry.kind = "directory";
        } else if (regular_file_status(status)) {
            entry.kind = "regular_file";
            auto file_bytes = read_regular_file_no_follow(iterator->path(), kLocalEngineMaximumEntryBytes);
            if (const auto* error_result = std::get_if<EngineManagerError>(&file_bytes)) return *error_result;
            const auto& bytes = std::get<std::vector<std::byte>>(file_bytes);
            entry.size = bytes.size();
            if (entry.size > kLocalEngineMaximumEntryBytes || entry.size > kLocalEngineMaximumExpandedBytes - expanded ||
                !digest(bytes, entry.sha256)) {
                return failure(EngineManagerErrorCode::integrity_failure,
                               "The installed engine file exceeds its limit or could not be hashed.");
            }
            expanded += entry.size;
        } else {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The installed engine contains a link, special file, or unsupported entry.");
        }
        entries.push_back(std::move(entry));
    }
    if (error) return failure(EngineManagerErrorCode::io_error, "The installed engine tree could not be enumerated safely.");
    std::sort(entries.begin(), entries.end(), [](const TreeEntry& left, const TreeEntry& right) {
        return left.path < right.path;
    });
    return entries;
}

[[nodiscard]] bool parse_tree(const Json& value, std::vector<TreeEntry>& output) {
    if (!value.is_array() || value.empty() || value.size() > kManifestTreeMaximum) return false;
    output.clear();
    output.reserve(value.size());
    std::string previous;
    std::uint64_t expanded = 0U;
    for (const auto& item : value) {
        if (!item.is_object() || item.size() != 4U || !item.contains("path") || !item["path"].is_string() ||
            !item.contains("kind") || !item["kind"].is_string() || !item.contains("size") ||
            !item["size"].is_number_unsigned() || !item.contains("sha256")) return false;
        TreeEntry parsed;
        parsed.path = item["path"].get<std::string>();
        parsed.kind = item["kind"].get<std::string>();
        parsed.size = item["size"].get<std::uint64_t>();
        if (!safe_relative_member(parsed.path) || (!previous.empty() && parsed.path <= previous)) return false;
        previous = parsed.path;
        if (parsed.kind == "directory") {
            if (parsed.size != 0U || !item["sha256"].is_null()) return false;
        } else if (parsed.kind == "regular_file") {
            if (!item["sha256"].is_string() || parsed.size > kLocalEngineMaximumEntryBytes ||
                parsed.size > kLocalEngineMaximumExpandedBytes - expanded) return false;
            parsed.sha256 = item["sha256"].get<std::string>();
            if (!valid_hex_sha256(parsed.sha256)) return false;
            expanded += parsed.size;
        } else return false;
        output.push_back(std::move(parsed));
    }
    return true;
}

[[nodiscard]] Json manifest_unsigned_json(std::string_view store_id, const EngineMetadata& metadata,
                                         std::uint64_t installed_size, const EngineVerificationRecord& verification,
                                         const std::vector<TreeEntry>& tree) {
    Json signer = verification.signer ? Json(*verification.signer) : Json(nullptr);
    return Json{{"schema_version", 1U},
                {"manager", std::string(kManifestManager)},
                {"store_id", store_id},
                {"engine", metadata_json(metadata)},
                {"installed_size_bytes", installed_size},
                {"verification", Json{{"checksum", checksum_json(verification.checksum)},
                                       {"signature_state", to_string(verification.signature_state)},
                                       {"signer", std::move(signer)}}},
                {"tree", tree_json(tree)}};
}

struct ParsedManifest {
    std::string store_id;
    InstalledEngineRecord record;
    std::vector<TreeEntry> tree;
};

[[nodiscard]] EngineManagerResult<ParsedManifest> read_manifest(const std::filesystem::path& install_path,
                                                                std::string_view expected_store_id,
                                                                bool verify_tree) {
    auto bytes_result = read_regular_file_no_follow(install_path / kManifestName, kLocalEngineMaximumManifestBytes);
    if (const auto* error_result = std::get_if<EngineManagerError>(&bytes_result)) return *error_result;
    const auto& bytes = std::get<std::vector<std::byte>>(bytes_result);
    if (bytes.empty()) return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest is empty.");
    Json manifest;
    try {
        const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        manifest = Json::parse(text, nullptr, false);
        if (manifest.is_discarded()) return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest is malformed.");
    } catch (...) {
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest could not be parsed.");
    }
    constexpr std::array<std::string_view, 8U> manifest_keys{
        "schema_version", "manager", "store_id", "engine", "installed_size_bytes", "verification", "tree", "manifest_sha256"};
    if (!manifest.is_object() || manifest.size() != manifest_keys.size())
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest has an unsupported schema.");
    for (const auto key : manifest_keys) if (!manifest.contains(key))
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest is incomplete.");
    if (!manifest["schema_version"].is_number_unsigned() || manifest["schema_version"] != 1U ||
        !manifest["manager"].is_string() || manifest["manager"].get<std::string>() != kManifestManager ||
        !manifest["store_id"].is_string() || !manifest["manifest_sha256"].is_string() ||
        !manifest["installed_size_bytes"].is_number_unsigned() || !manifest["verification"].is_object())
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest has invalid fields.");
    const auto store_id = manifest["store_id"].get<std::string>();
    if (store_id != expected_store_id) return failure(EngineManagerErrorCode::integrity_failure, "The manifest belongs to a different engine store.");
    const auto expected_manifest_digest = manifest["manifest_sha256"].get<std::string>();
    if (!valid_hex_sha256(expected_manifest_digest))
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest digest is invalid.");
    manifest.erase("manifest_sha256");
    const auto actual_manifest_digest = digest_text(manifest.dump());
    if (!digest_equal(actual_manifest_digest, expected_manifest_digest))
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest failed its integrity check.");

    ParsedManifest result;
    result.store_id = store_id;
    if (!parse_metadata(manifest["engine"], result.record.metadata) ||
        !result.record.metadata.version || !text_valid(*result.record.metadata.version, 128U) ||
        !result.record.metadata.package_size_bytes ||
        *result.record.metadata.package_size_bytes > kLocalEngineMaximumPackageBytes ||
        !result.record.metadata.installed_size_bytes ||
        !manifest["verification"].contains("checksum") || !manifest["verification"].contains("signature_state") ||
        !manifest["verification"].contains("signer") || manifest["verification"].size() != 3U ||
        !parse_checksum(manifest["verification"]["checksum"], result.record.verification.checksum) ||
        !manifest["verification"]["signature_state"].is_string())
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine metadata or verification record is invalid.");
    if (!enum_value(manifest["verification"]["signature_state"].get<std::string>(),
                    result.record.verification.signature_state))
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine signature state is invalid.");
    if (!manifest["verification"]["signer"].is_null()) {
        if (!manifest["verification"]["signer"].is_string())
            return failure(EngineManagerErrorCode::integrity_failure, "The installed engine signer field is invalid.");
        auto signer = manifest["verification"]["signer"].get<std::string>();
        if (!text_valid(signer)) return failure(EngineManagerErrorCode::integrity_failure, "The installed engine signer is invalid.");
        result.record.verification.signer = std::move(signer);
    }
    result.record.installed_size_bytes = manifest["installed_size_bytes"].get<std::uint64_t>();
    if (result.record.installed_size_bytes == 0U ||
        result.record.metadata.installed_size_bytes != result.record.installed_size_bytes ||
        !result.record.metadata.checksum ||
        lowercase_ascii(result.record.metadata.checksum->algorithm) !=
            lowercase_ascii(result.record.verification.checksum.algorithm) ||
        !digest_equal(result.record.metadata.checksum->hexadecimal_digest,
                      result.record.verification.checksum.hexadecimal_digest) ||
        result.record.verification.signature_state == EngineSignatureState::invalid ||
        result.record.verification.signature_state == EngineSignatureState::verification_unavailable ||
        (result.record.verification.signature_state == EngineSignatureState::verified &&
         !result.record.verification.signer) ||
        (result.record.verification.signature_state == EngineSignatureState::not_provided &&
         result.record.verification.signer) ||
        (result.record.metadata.signature &&
         (result.record.verification.signature_state != EngineSignatureState::verified ||
          !result.record.verification.signer ||
          *result.record.verification.signer != result.record.metadata.signature->expected_signer)) ||
        (!result.record.metadata.signature &&
         result.record.verification.signature_state == EngineSignatureState::verified) ||
        !parse_tree(manifest["tree"], result.tree))
        return failure(EngineManagerErrorCode::integrity_failure, "The installed engine manifest values are inconsistent.");
    result.record.install_path = install_path;
    if (verify_tree) {
        auto tree_result = scan_tree(install_path, false);
        if (const auto* error_result = std::get_if<EngineManagerError>(&tree_result)) return *error_result;
        if (std::get<std::vector<TreeEntry>>(tree_result) != result.tree)
            return failure(EngineManagerErrorCode::integrity_failure, "Installed engine files differ from the verified manifest tree.");
        std::uint64_t actual_size = 0U;
        for (const auto& item : result.tree) {
            if (item.kind == "regular_file") {
                if (item.size > std::numeric_limits<std::uint64_t>::max() - actual_size)
                    return failure(EngineManagerErrorCode::integrity_failure, "Installed engine size overflowed its limit.");
                actual_size += item.size;
            }
        }
        if (actual_size != result.record.installed_size_bytes)
            return failure(EngineManagerErrorCode::integrity_failure, "Installed engine size differs from its manifest.");
    }
    return result;
}

[[nodiscard]] EngineManagerResult<std::string> read_store_identity_file(const std::filesystem::path& root) {
    auto bytes_result = read_regular_file_no_follow(root / kStoreMarkerName, 4U << 10U);
    if (const auto* error_result = std::get_if<EngineManagerError>(&bytes_result)) return *error_result;
    const auto& bytes = std::get<std::vector<std::byte>>(bytes_result);
    try {
        const std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const auto marker = Json::parse(text);
        if (!has_exact_keys(marker, {"schema_version", "store_id"}) || !marker.contains("schema_version") ||
            !marker.contains("store_id") || !marker["schema_version"].is_number_unsigned() ||
            marker["schema_version"] != 1U || !marker["store_id"].is_string())
            return failure(EngineManagerErrorCode::integrity_failure, "The local engine store marker is malformed.");
        const auto identity = marker["store_id"].get<std::string>();
        if (!valid_hex_sha256(identity)) return failure(EngineManagerErrorCode::integrity_failure, "The local engine store identity is invalid.");
        return identity;
    } catch (...) {
        return failure(EngineManagerErrorCode::integrity_failure, "The local engine store marker could not be parsed.");
    }
}

[[nodiscard]] bool path_is_within(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    auto relative = candidate.lexically_normal().lexically_relative(root.lexically_normal());
    if (relative.empty() || relative.is_absolute()) return false;
    for (const auto& part : relative) if (part == "..") return false;
    return true;
}

[[nodiscard]] bool set_tree_permissions(const std::filesystem::path& root, bool writable) {
    std::error_code error;
    const auto permissions_for = [&](const std::filesystem::path& path, bool directory) {
        const auto permissions = writable ? std::filesystem::perms::owner_all
                                          : (std::filesystem::perms::owner_read |
                                             (directory ? std::filesystem::perms::owner_exec : std::filesystem::perms::none));
        std::filesystem::permissions(path, permissions, std::filesystem::perm_options::replace, error);
        return !error;
    };
    std::filesystem::recursive_directory_iterator iterator(root, std::filesystem::directory_options::none, error);
    if (error) return false;
    std::vector<std::pair<std::filesystem::path, bool>> entries;
    for (const auto end = std::filesystem::recursive_directory_iterator{}; iterator != end; iterator.increment(error)) {
        if (error) return false;
        const auto status = iterator->symlink_status(error);
        if (error || std::filesystem::is_symlink(status)) return false;
        const bool directory = directory_status(status);
        if (!directory && !regular_file_status(status)) return false;
        entries.emplace_back(iterator->path(), directory);
    }
    if (error) return false;
    for (auto iterator_entry = entries.rbegin(); iterator_entry != entries.rend(); ++iterator_entry) {
        if (!permissions_for(iterator_entry->first, iterator_entry->second)) return false;
    }
    return permissions_for(root, true);
}

[[nodiscard]] bool safe_remove_tree(const std::filesystem::path& root, const std::filesystem::path& target) {
    if (!path_is_within(root, target) || target == root || !no_reparse_ancestors(target)) return false;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(target, error);
    if (error || !directory_status(status) || std::filesystem::is_symlink(status)) return false;
    if (!set_tree_permissions(target, true)) return false;
    std::filesystem::remove_all(target, error);
    return !error;
}

[[nodiscard]] EngineManagerResult<std::vector<InstalledEngineRecord>> list_records(
    const std::filesystem::path& root, std::string_view store_id) {
    std::vector<InstalledEngineRecord> records;
    std::error_code error;
    std::filesystem::directory_iterator engines(root, std::filesystem::directory_options::none, error);
    if (error) return failure(EngineManagerErrorCode::io_error, "The local engine store could not be enumerated.");
    std::set<std::string> identifiers;
    for (const auto end = std::filesystem::directory_iterator{}; engines != end; engines.increment(error)) {
        if (error) return failure(EngineManagerErrorCode::io_error, "The local engine store could not be enumerated.");
        const auto status = engines->symlink_status(error);
        if (error) return failure(EngineManagerErrorCode::io_error, "A local engine store entry could not be inspected.");
        if (!directory_status(status) || std::filesystem::is_symlink(status)) continue;
        const auto id = path_utf8(engines->path().filename());
        if (!valid_identifier(id)) continue;
        std::filesystem::directory_iterator versions(engines->path(), std::filesystem::directory_options::none, error);
        if (error) return failure(EngineManagerErrorCode::io_error, "An engine installation directory could not be enumerated.");
        std::vector<InstalledEngineRecord> engine_records;
        for (const auto version_end = std::filesystem::directory_iterator{}; versions != version_end; versions.increment(error)) {
            if (error) return failure(EngineManagerErrorCode::io_error, "An engine installation directory could not be enumerated.");
            const auto version_status = versions->symlink_status(error);
            if (error) return failure(EngineManagerErrorCode::io_error, "An engine version path could not be inspected.");
            if (!directory_status(version_status) || std::filesystem::is_symlink(version_status)) continue;
            const auto version_name = path_utf8(versions->path().filename());
            if (version_name.size() != 66U || !version_name.starts_with("v-") || !valid_hex_sha256(version_name.substr(2U)))
                continue;
            auto manifest_result = read_manifest(versions->path(), store_id, true);
            if (const auto* parsed = std::get_if<ParsedManifest>(&manifest_result)) {
                if (parsed->record.metadata.id == id && version_directory(*parsed->record.metadata.version) == version_name)
                    engine_records.push_back(parsed->record);
            }
        }
        if (engine_records.size() > 1U) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The local engine store contains multiple installed versions for one engine identifier.");
        }
        if (!engine_records.empty()) {
            if (!identifiers.insert(id).second)
                return failure(EngineManagerErrorCode::integrity_failure, "The local engine store contains duplicate identifiers.");
            records.push_back(std::move(engine_records.front()));
        }
    }
    if (error) return failure(EngineManagerErrorCode::io_error, "The local engine store could not be enumerated.");
    std::sort(records.begin(), records.end(), [](const InstalledEngineRecord& left, const InstalledEngineRecord& right) {
        return left.metadata.id < right.metadata.id;
    });
    return records;
}

} // namespace

InstalledEngineDirectoryLease::InstalledEngineDirectoryLease(std::filesystem::path path, EngineMetadata metadata)
    : path_(std::move(path)), metadata_(std::move(metadata)) {}

LocalArchiveEngineStore::LocalArchiveEngineStore(std::filesystem::path root) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(std::move(root), error);
    if (error || absolute.empty()) return;
    absolute = absolute.lexically_normal();
    const auto parent = std::filesystem::weakly_canonical(absolute.parent_path(), error);
    if (!error && !absolute.filename().empty()) root_ = (parent / absolute.filename()).lexically_normal();
}

std::filesystem::path LocalArchiveEngineStore::install_root() const { return root_; }

EngineManagerResult<std::string> LocalArchiveEngineStore::store_identity(bool create_if_missing) const {
    if (!ensure_store_root(root_, create_if_missing))
        return failure(EngineManagerErrorCode::permission_denied,
                       "The configured engine root is missing, linked, or not a private directory.");
    const auto marker = root_ / kStoreMarkerName;
    std::error_code error;
    auto status = std::filesystem::symlink_status(marker, error);
    if (!error && regular_file_status(status)) return read_store_identity_file(root_);
    if (!error && status.type() != std::filesystem::file_type::not_found)
        return failure(EngineManagerErrorCode::integrity_failure, "The local engine store marker is not a regular file.");
    if (error != std::errc::no_such_file_or_directory && error)
        return failure(EngineManagerErrorCode::io_error, "The local engine store marker could not be inspected.");
    if (!create_if_missing)
        return failure(EngineManagerErrorCode::not_found, "The local engine store has not been initialized yet.");
    const auto identity = random_hex(32U);
    if (identity.empty()) return failure(EngineManagerErrorCode::internal_error, "A local engine store identity could not be generated.");
    const auto serialized = Json{{"schema_version", 1U}, {"store_id", identity}}.dump();
    if (!write_new_file(marker, serialized)) {
        auto raced = read_store_identity_file(root_);
        if (std::holds_alternative<std::string>(raced)) return raced;
        return failure(EngineManagerErrorCode::io_error, "The local engine store marker could not be created safely.");
    }
    return identity;
}

EngineManagerResult<std::vector<InstalledEngineRecord>> LocalArchiveEngineStore::list_installed() const {
    std::lock_guard lock(mutex_);
    if (!ensure_store_root(root_, false))
        return failure(EngineManagerErrorCode::permission_denied, "The configured engine root is missing or unsafe.");
    auto identity_result = store_identity(false);
    if (const auto* error_result = std::get_if<EngineManagerError>(&identity_result)) {
        if (error_result->code == EngineManagerErrorCode::not_found) return std::vector<InstalledEngineRecord>{};
        return *error_result;
    }
    return list_records(root_, std::get<std::string>(identity_result));
}

EngineManagerResult<InstalledEngineRecord> LocalArchiveEngineStore::install(const EngineInstallPlan& plan,
                                                                             const EngineMetadata& metadata) {
    std::lock_guard lock(mutex_);
    if (!ensure_store_root(root_, true))
        return failure(EngineManagerErrorCode::permission_denied, "The configured engine root could not be created safely.");
    if (!valid_identifier(plan.engine_id) || metadata.id != plan.engine_id || !metadata.version ||
        !text_valid(*metadata.version, 128U) || *metadata.version != plan.version || !valid_checksum(plan.checksum) ||
        !metadata.checksum || !valid_checksum(*metadata.checksum) ||
        plan.signature_state == EngineSignatureState::invalid ||
        plan.signature_state == EngineSignatureState::verification_unavailable ||
        (plan.signature_state == EngineSignatureState::verified &&
         (!plan.verified_signer || !text_valid(*plan.verified_signer))) ||
        (plan.signature_state == EngineSignatureState::not_provided && plan.verified_signer) ||
        (metadata.signature &&
         (plan.signature_state != EngineSignatureState::verified || !plan.verified_signer ||
          *plan.verified_signer != metadata.signature->expected_signer)) ||
        (!metadata.signature && plan.signature_state == EngineSignatureState::verified) ||
        plan.artifact_size_bytes == 0U || plan.artifact_size_bytes > kLocalEngineMaximumPackageBytes) {
        return failure(EngineManagerErrorCode::invalid_request, "The local archive installation plan is incomplete or invalid.");
    }
    // A planned digest that disagrees with the engine metadata cannot describe the same artifact;
    // treat it as an integrity problem and reject it before any staging or commit.
    if (!digest_equal(metadata.checksum->hexadecimal_digest, plan.checksum.hexadecimal_digest))
        return failure(EngineManagerErrorCode::integrity_failure,
                       "The planned artifact checksum disagrees with the engine metadata.");
    auto package_result = read_regular_file_no_follow(plan.local_artifact, kLocalEngineMaximumPackageBytes);
    if (const auto* error_result = std::get_if<EngineManagerError>(&package_result)) return *error_result;
    const auto& package = std::get<std::vector<std::byte>>(package_result);
    if (package.size() != plan.artifact_size_bytes)
        return failure(EngineManagerErrorCode::integrity_failure, "The local package size changed after planning.");
    std::string package_digest;
    if (!digest(package, package_digest) || !digest_equal(package_digest, plan.checksum.hexadecimal_digest))
        return failure(EngineManagerErrorCode::integrity_failure,
                       "The exact bounded package bytes consumed by the engine store do not match the planned checksum.");

    auto identity_result = store_identity(true);
    if (const auto* error_result = std::get_if<EngineManagerError>(&identity_result)) return *error_result;
    const auto& identity = std::get<std::string>(identity_result);

    diagnostics::ArchiveInspectorOptions inspection_options;
    inspection_options.maximum_input_bytes = kLocalEngineMaximumPackageBytes;
    inspection_options.maximum_entries = kLocalEngineMaximumArchiveEntries;
    inspection_options.maximum_entry_bytes = kLocalEngineMaximumEntryBytes;
    inspection_options.maximum_expanded_bytes = kLocalEngineMaximumExpandedBytes;
    inspection_options.maximum_report_bytes = 16U << 20U;
    auto inspection = diagnostics::inspect_archive(package, inspection_options);
    const auto* report = std::get_if<diagnostics::ArchiveInspectorReport>(&inspection);
    if (report == nullptr)
        return failure(EngineManagerErrorCode::invalid_request,
                       "The local package is not a supported, fully readable archive within configured limits.");
    if (!report->integrity_verified || report->entries.empty() || report->entries.size() > kLocalEngineMaximumArchiveEntries ||
        report->total_verified_bytes > kLocalEngineMaximumExpandedBytes) {
        return failure(EngineManagerErrorCode::integrity_failure, "The local package archive did not pass integrity and size checks.");
    }
    std::vector<std::size_t> indexes;
    indexes.reserve(report->entries.size());
    bool contains_file = false;
    for (std::size_t index = 0U; index < report->entries.size(); ++index) {
        const auto& entry = report->entries[index];
        const bool regular = entry.kind == diagnostics::ArchiveEntryKind::regular_file;
        const bool directory = entry.kind == diagnostics::ArchiveEntryKind::directory;
        if ((!regular && !directory) || entry.encrypted || !entry.safe_relative_path || !entry.extractable ||
            (regular && (entry.integrity != diagnostics::ArchiveIntegrity::verified ||
                         entry.verified_size != entry.declared_size)) ||
            (directory && (entry.integrity != diagnostics::ArchiveIntegrity::not_applicable ||
                           entry.declared_size != 0U || entry.verified_size != 0U))) {
            return failure(EngineManagerErrorCode::integrity_failure,
                           "The local package contains an unsafe, encrypted, linked, special, or unverifiable member.");
        }
        if (regular) contains_file = true;
        indexes.push_back(index);
    }
    if (!contains_file) return failure(EngineManagerErrorCode::invalid_request, "The engine archive contains no regular files.");

    const auto name = version_directory(plan.version);
    if (name.empty()) return failure(EngineManagerErrorCode::internal_error, "The engine version path could not be derived.");
    const auto engine_root = root_ / plan.engine_id;
    std::error_code error;
    const auto engine_status = std::filesystem::symlink_status(engine_root, error);
    const bool replacing = !error && directory_status(engine_status) && !std::filesystem::is_symlink(engine_status);
    if (error != std::errc::no_such_file_or_directory && error)
        return failure(EngineManagerErrorCode::io_error, "The engine installation path could not be inspected.");
    if (!error && engine_status.type() != std::filesystem::file_type::not_found && !replacing)
        return failure(EngineManagerErrorCode::conflict, "The engine installation identifier is occupied by an unmanaged path.");
    if (replacing) {
        const auto key_prefix = path_utf8(engine_root);
        for (auto iterator = active_leases_.begin(); iterator != active_leases_.end();) {
            if (iterator->second.expired()) iterator = active_leases_.erase(iterator);
            else if (iterator->first.starts_with(key_prefix))
                return failure(EngineManagerErrorCode::conflict, "An active engine directory lease prevents replacement.");
            else ++iterator;
        }
        auto existing = list_records(root_, identity);
        if (const auto* error_result = std::get_if<EngineManagerError>(&existing)) return *error_result;
        const auto& existing_records = std::get<std::vector<InstalledEngineRecord>>(existing);
        const auto existing_record = std::find_if(existing_records.begin(), existing_records.end(),
                                                  [&](const auto& item) { return item.metadata.id == plan.engine_id; });
        if (existing_record == existing_records.end())
            return failure(EngineManagerErrorCode::conflict,
                           "An unmanaged or invalid directory already occupies this engine identifier.");
        std::filesystem::directory_iterator existing_children(engine_root, std::filesystem::directory_options::none, error);
        if (error) return failure(EngineManagerErrorCode::io_error, "The existing engine directory could not be inspected safely.");
        std::size_t child_count = 0U;
        for (const auto end = std::filesystem::directory_iterator{}; existing_children != end;
             existing_children.increment(error)) {
            if (error) return failure(EngineManagerErrorCode::io_error, "The existing engine directory could not be inspected safely.");
            ++child_count;
            const auto child_status = existing_children->symlink_status(error);
            if (error || !directory_status(child_status) || std::filesystem::is_symlink(child_status) ||
                existing_children->path().lexically_normal() != existing_record->install_path.lexically_normal())
                return failure(EngineManagerErrorCode::conflict,
                               "The existing engine directory contains an unmanaged or unexpected path.");
        }
        if (error || child_count != 1U)
            return failure(EngineManagerErrorCode::conflict,
                           "The existing engine directory is not a single manager-owned installation.");
    }

    const auto stage_name = ".stage-" + random_hex(16U);
    if (stage_name.size() < 16U) return failure(EngineManagerErrorCode::internal_error, "A private staging identifier could not be generated.");
    const auto stage = root_ / stage_name;
    if (!create_private_directory(stage))
        return failure(EngineManagerErrorCode::io_error, "A new private engine staging directory could not be created.");
    const auto cleanup_stage = [&] {
        std::error_code ignored;
        (void)set_tree_permissions(stage, true);
        ignored.clear();
        std::filesystem::permissions(stage, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, ignored);
        std::filesystem::remove_all(stage, ignored);
    };
    const auto new_engine_root = stage / "new-engine";
    const auto staged_install = new_engine_root / name;
    if (!create_private_directory(new_engine_root) || !create_private_directory(staged_install)) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::io_error, "The private engine staging tree could not be created.");
    }

    diagnostics::ArchiveExtractionOptions extraction_options;
    extraction_options.maximum_input_bytes = kLocalEngineMaximumPackageBytes;
    extraction_options.maximum_entries = kLocalEngineMaximumArchiveEntries;
    extraction_options.maximum_entry_bytes = kLocalEngineMaximumEntryBytes;
    extraction_options.maximum_expanded_bytes = kLocalEngineMaximumExpandedBytes;
    extraction_options.maximum_report_bytes = 16U << 20U;
    auto extraction = diagnostics::extract_archive_entries(package, indexes, staged_install, extraction_options);
    const auto* extraction_report = std::get_if<diagnostics::ArchiveExtractionReport>(&extraction);
    if (extraction_report == nullptr || extraction_report->bytes_written != report->total_verified_bytes) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::integrity_failure,
                       "The local engine archive could not be extracted transactionally within configured limits.");
    }
    auto tree_result = scan_tree(staged_install, false);
    if (const auto* error_result = std::get_if<EngineManagerError>(&tree_result)) {
        cleanup_stage();
        return *error_result;
    }
    auto tree = std::get<std::vector<TreeEntry>>(std::move(tree_result));
    std::uint64_t installed_size = 0U;
    for (const auto& item : tree) {
        if (item.kind == "regular_file") {
            if (item.size > std::numeric_limits<std::uint64_t>::max() - installed_size) {
                cleanup_stage();
                return failure(EngineManagerErrorCode::integrity_failure, "The extracted engine size overflowed.");
            }
            installed_size += item.size;
        }
    }
    if (installed_size == 0U || installed_size != extraction_report->bytes_written) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::integrity_failure, "The extracted engine file inventory is inconsistent.");
    }
    EngineMetadata installed_metadata = metadata;
    installed_metadata.package_size_bytes = plan.artifact_size_bytes;
    installed_metadata.installed_size_bytes = installed_size;
    EngineVerificationRecord verification{plan.checksum, plan.signature_state, plan.verified_signer};
    Json manifest = manifest_unsigned_json(identity, installed_metadata, installed_size, verification, tree);
    const auto manifest_digest = digest_text(manifest.dump());
    if (!valid_hex_sha256(manifest_digest)) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::internal_error, "The installed engine manifest integrity value could not be generated.");
    }
    manifest["manifest_sha256"] = manifest_digest;
    const auto manifest_text = manifest.dump();
    if (manifest_text.size() > kLocalEngineMaximumManifestBytes ||
        !write_new_file(staged_install / kManifestName, manifest_text)) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::io_error, "The bounded installed engine manifest could not be written safely.");
    }
    if (!set_tree_permissions(staged_install, false)) {
        cleanup_stage();
        return failure(EngineManagerErrorCode::io_error, "The installed engine tree could not be made immutable to normal writes.");
    }

    const auto old_engine_root = stage / "old-engine";
    bool old_moved = false;
    if (replacing) {
        std::filesystem::rename(engine_root, old_engine_root, error);
        if (error) {
            cleanup_stage();
            return failure(EngineManagerErrorCode::io_error, "The previous managed engine could not be staged for replacement.");
        }
        old_moved = true;
    }
    std::filesystem::rename(new_engine_root, engine_root, error);
    if (error) {
        if (old_moved) {
            std::error_code rollback_error;
            std::filesystem::rename(old_engine_root, engine_root, rollback_error);
            if (rollback_error) {
                return failure(EngineManagerErrorCode::io_error,
                               "The new engine commit failed and its previous installation remains preserved in private staging.");
            }
        }
        cleanup_stage();
        return failure(EngineManagerErrorCode::io_error, "The new engine directory could not be committed atomically.");
    }
    bool preserve_stage = false;
    if (old_moved) {
        if (!safe_remove_tree(root_, old_engine_root)) {
            // The new installation is already committed. Keep the old tree in an ignored private
            // staging directory rather than reporting failure after changing the installed state.
            preserve_stage = true;
        }
    }
    if (!preserve_stage) cleanup_stage();

    InstalledEngineRecord result{std::move(installed_metadata), engine_root / name, installed_size, std::move(verification)};
    auto persisted = read_manifest(result.install_path, identity, true);
    if (const auto* error_result = std::get_if<EngineManagerError>(&persisted)) return *error_result;
    return result;
}

EngineManagerResult<bool> LocalArchiveEngineStore::remove(const EngineRemovePlan& plan) {
    std::lock_guard lock(mutex_);
    if (!ensure_store_root(root_, false))
        return failure(EngineManagerErrorCode::permission_denied, "The configured engine root is missing or unsafe.");
    if (!valid_identifier(plan.engine_id)) return failure(EngineManagerErrorCode::invalid_request, "The engine identifier is invalid.");
    const auto identity_result = store_identity(false);
    if (const auto* error_result = std::get_if<EngineManagerError>(&identity_result)) return *error_result;
    const auto engine_root = root_ / plan.engine_id;
    if (!plan.install_path.is_absolute() || plan.install_path.lexically_normal() != plan.install_path ||
        !path_is_within(root_, plan.install_path) || plan.install_path.parent_path() != engine_root ||
        !no_reparse_ancestors(plan.install_path))
        return failure(EngineManagerErrorCode::permission_denied, "The removal path is not a manager-owned engine path.");
    const auto parsed = read_manifest(plan.install_path, std::get<std::string>(identity_result), true);
    if (const auto* error_result = std::get_if<EngineManagerError>(&parsed)) return *error_result;
    const auto& record = std::get<ParsedManifest>(parsed).record;
    if (record.metadata.id != plan.engine_id || !record.metadata.version || *record.metadata.version != plan.installed_version ||
        plan.install_path.filename() != version_directory(plan.installed_version) ||
        plan.reclaimable_bytes != record.installed_size_bytes)
        return failure(EngineManagerErrorCode::conflict, "The selected engine installation changed after removal was planned.");
    const auto key_prefix = path_utf8(plan.install_path);
    for (auto iterator = active_leases_.begin(); iterator != active_leases_.end();) {
        if (iterator->second.expired()) iterator = active_leases_.erase(iterator);
        else if (iterator->first == key_prefix)
            return failure(EngineManagerErrorCode::conflict, "An active engine directory lease prevents removal.");
        else ++iterator;
    }
    if (!safe_remove_tree(root_, plan.install_path))
        return failure(EngineManagerErrorCode::io_error, "The manager-owned engine directory could not be removed safely.");
    std::error_code error;
    const auto parent_status = std::filesystem::symlink_status(engine_root, error);
    if (!error && directory_status(parent_status)) {
        std::filesystem::directory_iterator children(engine_root, std::filesystem::directory_options::none, error);
        if (!error && children == std::filesystem::directory_iterator{}) std::filesystem::remove(engine_root, error);
    }
    if (error) return failure(EngineManagerErrorCode::io_error, "The empty engine identifier directory could not be removed.");
    return true;
}

EngineManagerResult<std::shared_ptr<void>> LocalArchiveEngineStore::activate(const InstalledEngineRecord& installed) {
    std::lock_guard lock(mutex_);
    if (!ensure_store_root(root_, false))
        return failure(EngineManagerErrorCode::permission_denied, "The configured engine root is missing or unsafe.");
    const auto identity_result = store_identity(false);
    if (const auto* error_result = std::get_if<EngineManagerError>(&identity_result)) return *error_result;
    auto records_result = list_records(root_, std::get<std::string>(identity_result));
    if (const auto* error_result = std::get_if<EngineManagerError>(&records_result)) return *error_result;
    const auto& records = std::get<std::vector<InstalledEngineRecord>>(records_result);
    const auto match = std::find_if(records.begin(), records.end(), [&](const InstalledEngineRecord& record) {
        return record.metadata.id == installed.metadata.id && record.metadata.version == installed.metadata.version &&
               record.install_path == installed.install_path &&
               digest_equal(record.verification.checksum.hexadecimal_digest,
                            installed.verification.checksum.hexadecimal_digest);
    });
    if (match == records.end())
        return failure(EngineManagerErrorCode::integrity_failure,
                       "The requested activation does not match a valid installed engine manifest.");
    const auto key = path_utf8(match->install_path);
    const auto existing = active_leases_.find(key);
    if (existing != active_leases_.end()) {
        if (auto shared = existing->second.lock()) return shared;
        active_leases_.erase(existing);
    }
    auto lease = std::make_shared<InstalledEngineDirectoryLease>(match->install_path, match->metadata);
    std::shared_ptr<void> handle = std::static_pointer_cast<void>(lease);
    active_leases_.emplace(key, handle);
    return handle;
}

} // namespace nudglet::engines
