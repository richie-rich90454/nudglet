// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/verified_file_splitter.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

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

using Json = nlohmann::ordered_json;
constexpr std::size_t kReadBufferBytes = 64U << 10U;
constexpr std::size_t kMaximumPathBytes = 4'096U;
constexpr std::size_t kMaximumOriginalNameBytes = 1'024U;
constexpr std::size_t kMaximumManifestFilenameBytes = 128U;
constexpr std::string_view kManifestFormat = "nudglet-verified-file-split";

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return error(OperationErrorCode::cancelled, "Verified file splitting or joining was cancelled.");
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
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if (continuation < 0x80U || continuation > 0xbfU) {
                return false;
            }
        }
        index += width;
    }
    return true;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
#else
    return path.string();
#endif
}

[[nodiscard]] bool path_is_bounded(const std::filesystem::path& path) {
    return !path.empty() && path.native().size() <= kMaximumPathBytes &&
           path_to_utf8(path).size() <= kMaximumPathBytes;
}

[[nodiscard]] bool safe_manifest_filename(std::string_view filename) noexcept {
    if (filename.empty() || filename.size() > kMaximumManifestFilenameBytes || filename == "." ||
        filename == "..") {
        return false;
    }
    for (const unsigned char byte : filename) {
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool safe_original_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > kMaximumOriginalNameBytes || name == "." || name == ".." ||
        !valid_utf8(name)) {
        return false;
    }
    for (const unsigned char byte : name) {
        if (byte == 0U || byte == '/' || byte == '\\' || byte < 0x20U || byte == 0x7fU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_sha256(std::string_view text) noexcept {
    if (text.size() != 64U) {
        return false;
    }
    for (const char byte : text) {
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'))) {
            return false;
        }
    }
    return true;
}

class Sha256 final {
  public:
    Sha256() : context_(EVP_MD_CTX_new(), &EVP_MD_CTX_free) {
        valid_ = context_ != nullptr && EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) == 1;
    }

    [[nodiscard]] bool valid() const noexcept { return valid_; }

    [[nodiscard]] bool update(const void* bytes, std::size_t size) noexcept {
        return valid_ && (size == 0U || EVP_DigestUpdate(context_.get(), bytes, size) == 1);
    }

    [[nodiscard]] bool finish(std::string& hex) noexcept {
        std::array<unsigned char, 32U> digest{};
        unsigned int digest_size = 0U;
        if (!valid_ || EVP_DigestFinal_ex(context_.get(), digest.data(), &digest_size) != 1 ||
            digest_size != digest.size()) {
            return false;
        }
        constexpr char alphabet[] = "0123456789abcdef";
        hex.resize(digest.size() * 2U);
        for (std::size_t index = 0U; index < digest.size(); ++index) {
            hex[index * 2U] = alphabet[digest[index] >> 4U];
            hex[index * 2U + 1U] = alphabet[digest[index] & 0x0fU];
        }
        valid_ = false;
        return true;
    }

  private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_;
    bool valid_{};
};

[[nodiscard]] std::string chunk_identifier(std::uint64_t order, std::uint64_t size,
                                           std::string_view chunk_sha256) {
    Sha256 digest;
    constexpr std::string_view domain{"nudglet-chunk-v1\0", 17U};
    std::array<unsigned char, 16U> integers{};
    for (unsigned int byte = 0U; byte < 8U; ++byte) {
        integers[byte] = static_cast<unsigned char>((order >> (byte * 8U)) & 0xffU);
        integers[8U + byte] = static_cast<unsigned char>((size >> (byte * 8U)) & 0xffU);
    }
    std::string result;
    if (!digest.valid() || !digest.update(domain.data(), domain.size()) ||
        !digest.update(integers.data(), integers.size()) ||
        !digest.update(chunk_sha256.data(), chunk_sha256.size()) || !digest.finish(result)) {
        return {};
    }
    return result;
}

struct FileMetadata {
    std::uint64_t size{};
    std::int64_t modified_time{};
    std::uint32_t permissions{};
};

class SafeFile final {
  public:
#if defined(_WIN32)
    SafeFile(HANDLE handle, FileMetadata metadata = {}) noexcept : handle_(handle), metadata_(metadata) {}
#else
    SafeFile(int descriptor, FileMetadata metadata = {}) noexcept : descriptor_(descriptor), metadata_(metadata) {}
#endif
    SafeFile() = default;
    SafeFile(const SafeFile&) = delete;
    SafeFile& operator=(const SafeFile&) = delete;
    SafeFile(SafeFile&& other) noexcept : metadata_(other.metadata_) {
#if defined(_WIN32)
        handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
        descriptor_ = std::exchange(other.descriptor_, -1);
#endif
    }
    SafeFile& operator=(SafeFile&& other) noexcept {
        if (this != &other) {
            close();
            metadata_ = other.metadata_;
#if defined(_WIN32)
            handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
#else
            descriptor_ = std::exchange(other.descriptor_, -1);
#endif
        }
        return *this;
    }
    ~SafeFile() { close(); }

    [[nodiscard]] bool is_open() const noexcept {
#if defined(_WIN32)
        return handle_ != INVALID_HANDLE_VALUE;
#else
        return descriptor_ >= 0;
#endif
    }
    [[nodiscard]] const FileMetadata& metadata() const noexcept { return metadata_; }

    void close() noexcept {
#if defined(_WIN32)
        if (is_open()) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (is_open()) {
            ::close(descriptor_);
            descriptor_ = -1;
        }
#endif
    }

    [[nodiscard]] bool read(void* buffer, std::size_t capacity, std::size_t& received) noexcept {
#if defined(_WIN32)
        DWORD count = 0U;
        if (!ReadFile(handle_, buffer, static_cast<DWORD>(capacity), &count, nullptr)) {
            received = 0U;
            return false;
        }
        received = static_cast<std::size_t>(count);
        return true;
#else
        for (;;) {
            const auto count = ::read(descriptor_, buffer, capacity);
            if (count >= 0) {
                received = static_cast<std::size_t>(count);
                return true;
            }
            if (errno != EINTR) {
                received = 0U;
                return false;
            }
        }
#endif
    }

    [[nodiscard]] bool write_all(const void* buffer, std::size_t size) noexcept {
        const auto* bytes = static_cast<const unsigned char*>(buffer);
        std::size_t written = 0U;
        while (written < size) {
#if defined(_WIN32)
            const auto remaining = std::min<std::size_t>(size - written, std::numeric_limits<DWORD>::max());
            DWORD count = 0U;
            if (!WriteFile(handle_, bytes + written, static_cast<DWORD>(remaining), &count, nullptr) || count == 0U) {
                return false;
            }
            written += static_cast<std::size_t>(count);
#else
            const auto count = ::write(descriptor_, bytes + written, size - written);
            if (count > 0) {
                written += static_cast<std::size_t>(count);
            } else if (count < 0 && errno == EINTR) {
                continue;
            } else {
                return false;
            }
#endif
        }
        return true;
    }

    [[nodiscard]] bool flush() noexcept {
#if defined(_WIN32)
        return FlushFileBuffers(handle_) != 0;
#else
        return ::fsync(descriptor_) == 0;
#endif
    }

  private:
#if defined(_WIN32)
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    int descriptor_{-1};
#endif
    FileMetadata metadata_{};
};

[[nodiscard]] OperationResult<SafeFile> open_read_file(const std::filesystem::path& path) {
    if (!path_is_bounded(path)) {
        return error(OperationErrorCode::invalid_input, "A selected file path is empty or oversized.");
    }
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return error(code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? OperationErrorCode::not_found
                      : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                    : OperationErrorCode::io_error,
                     "A selected file could not be opened safely.");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U || GetFileType(handle) != FILE_TYPE_DISK) {
        CloseHandle(handle);
        return error(OperationErrorCode::unsupported,
                     "The selected input must be an ordinary file, not a link or special file.");
    }
    const auto size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow;
    const auto modified = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32U) |
                          info.ftLastWriteTime.dwLowDateTime;
    return SafeFile(handle, FileMetadata{size, static_cast<std::int64_t>(modified), info.dwFileAttributes});
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        return error(errno == ENOENT ? OperationErrorCode::not_found
                      : errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                         : errno == ELOOP ? OperationErrorCode::unsupported
                                                                          : OperationErrorCode::io_error,
                     "A selected file could not be opened safely.");
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0) {
        ::close(descriptor);
        return error(OperationErrorCode::io_error, "A selected file could not be inspected safely.");
    }
    if (!S_ISREG(info.st_mode)) {
        ::close(descriptor);
        return error(OperationErrorCode::unsupported,
                     "The selected input must be an ordinary file, not a link or special file.");
    }
    if (info.st_size < 0) {
        ::close(descriptor);
        return error(OperationErrorCode::invalid_input, "The selected input has an invalid file size.");
    }
    return SafeFile(descriptor, FileMetadata{static_cast<std::uint64_t>(info.st_size),
                                             static_cast<std::int64_t>(info.st_mtime),
                                             static_cast<std::uint32_t>(info.st_mode & 07777)});
#endif
}

[[nodiscard]] OperationResult<SafeFile> create_new_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return error(code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS ? OperationErrorCode::invalid_input
                      : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                    : OperationErrorCode::io_error,
                     "An output file could not be created without replacing an existing file.");
    }
    return SafeFile(handle);
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
        return error(errno == EEXIST ? OperationErrorCode::invalid_input
                      : errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                         : OperationErrorCode::io_error,
                     "An output file could not be created without replacing an existing file.");
    }
    return SafeFile(descriptor);
#endif
}

[[nodiscard]] bool commit_no_replace(const std::filesystem::path& temporary,
                                     const std::filesystem::path& destination) noexcept {
#if defined(_WIN32)
    return MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
    if (::link(temporary.c_str(), destination.c_str()) != 0) {
        return false;
    }
    // The destination is committed once link succeeds. A failed best-effort unlink only leaves
    // a redundant temporary name; it must not turn a successful commit into a false failure.
    (void)::unlink(temporary.c_str());
    return true;
#endif
}

[[nodiscard]] bool read_unsigned_integer(const Json& value, std::uint64_t& result) noexcept {
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto integer = value.get<std::int64_t>();
        if (integer < 0) {
            return false;
        }
        result = static_cast<std::uint64_t>(integer);
        return true;
    }
    return false;
}

[[nodiscard]] bool read_signed_integer(const Json& value, std::int64_t& result) noexcept {
    if (!value.is_number_integer()) {
        return false;
    }
    if (value.is_number_unsigned()) {
        const auto integer = value.get<std::uint64_t>();
        if (integer > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        result = static_cast<std::int64_t>(integer);
        return true;
    }
    result = value.get<std::int64_t>();
    return true;
}

[[nodiscard]] bool is_ordinary_directory(const std::filesystem::path& path) {
    if (!path_is_bounded(path)) {
        return false;
    }
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ordinary_directory = GetFileInformationByHandle(handle, &info) != 0 &&
                                    (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U &&
                                    (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U;
    CloseHandle(handle);
    return ordinary_directory;
#else
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    return !filesystem_error && std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status);
#endif
}

[[nodiscard]] OperationResult<bool> validate_parent_directory(const std::filesystem::path& path) {
    const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::current_path();
    if (!is_ordinary_directory(parent)) {
        return error(OperationErrorCode::invalid_input,
                     "The explicit output destination must be inside an existing ordinary directory.");
    }
    return true;
}

[[nodiscard]] std::string chunk_filename(std::string_view id) {
    return "chunk-" + std::string(id) + ".part";
}

[[nodiscard]] std::string unique_temporary_name(std::string_view prefix, std::uint64_t index) {
    static std::atomic_uint64_t sequence{};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    return ".nudglet-" + std::string(prefix) + "-" + std::to_string(tick) + "-" +
           std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) + "-" + std::to_string(index) + ".tmp";
}

void cleanup_created(const std::vector<std::filesystem::path>& files) noexcept {
    for (const auto& path : files) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

[[nodiscard]] OperationResult<bool> validate_manifest(const VerifiedFileManifest& manifest,
                                                       std::size_t maximum_chunks,
                                                       std::stop_token cancellation) {
    if (manifest.version != 1U || !safe_original_name(manifest.original_name) ||
        manifest.original_size > kVerifiedFileSplitterMaximumFileBytes || !valid_sha256(manifest.original_sha256) ||
        manifest.chunk_size == 0U || manifest.chunk_size > kVerifiedFileSplitterMaximumChunkBytes ||
        maximum_chunks == 0U || maximum_chunks > kVerifiedFileSplitterMaximumChunks ||
        manifest.chunks.size() > maximum_chunks) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest fields or limits are invalid.");
    }
    const std::uint64_t expected_count = manifest.original_size == 0U
                                             ? 0U
                                             : 1U + (manifest.original_size - 1U) / manifest.chunk_size;
    if (expected_count != manifest.chunks.size()) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest has an invalid chunk count.");
    }
    std::uint64_t total = 0U;
    for (std::size_t index = 0U; index < manifest.chunks.size(); ++index) {
        if ((index & 0x3ffU) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto& chunk = manifest.chunks[index];
        const auto expected_size = std::min(manifest.chunk_size, manifest.original_size - total);
        if (chunk.order != index || chunk.size != expected_size || chunk.size == 0U ||
            !valid_sha256(chunk.sha256) || !valid_sha256(chunk.id) ||
            chunk_identifier(chunk.order, chunk.size, chunk.sha256) != chunk.id) {
            return error(OperationErrorCode::invalid_input,
                         "The verified file manifest contains an invalid chunk or identifier.");
        }
        if (chunk.size > std::numeric_limits<std::uint64_t>::max() - total) {
            return error(OperationErrorCode::invalid_input, "The verified file manifest size overflows.");
        }
        total += chunk.size;
    }
    if (total != manifest.original_size) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest size does not match its chunks.");
    }
    return true;
}

[[nodiscard]] OperationResult<std::string> read_manifest_file(const std::filesystem::path& path,
                                                              std::size_t maximum_bytes,
                                                              std::stop_token cancellation) {
    auto opened = open_read_file(path);
    if (std::holds_alternative<OperationError>(opened)) {
        return std::get<OperationError>(std::move(opened));
    }
    auto input = std::get<SafeFile>(std::move(opened));
    if (input.metadata().size > maximum_bytes) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest exceeds its size limit.");
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(input.metadata().size));
    std::array<char, kReadBufferBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        std::size_t received = 0U;
        if (!input.read(buffer.data(), buffer.size(), received)) {
            return error(OperationErrorCode::io_error, "The verified file manifest could not be read.");
        }
        if (received == 0U) {
            break;
        }
        if (received > maximum_bytes - bytes.size()) {
            return error(OperationErrorCode::invalid_input, "The verified file manifest exceeds its size limit.");
        }
        bytes.append(buffer.data(), received);
    }
    return bytes;
}

[[nodiscard]] OperationResult<std::filesystem::path> create_temporary_destination(
    const std::filesystem::path& parent, SafeFile& output) {
    for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
        const auto path = parent / unique_temporary_name("join", attempt);
        auto created = create_new_file(path);
        if (std::holds_alternative<SafeFile>(created)) {
            output = std::get<SafeFile>(std::move(created));
            return path;
        }
        const auto& failure = std::get<OperationError>(created);
        if (failure.code != OperationErrorCode::invalid_input) {
            return failure;
        }
    }
    return error(OperationErrorCode::io_error, "A unique temporary output file could not be created.");
}

} // namespace

OperationResult<std::string> serialize_verified_file_manifest(const VerifiedFileManifest& manifest,
                                                               std::size_t maximum_bytes,
                                                               std::size_t maximum_chunks,
                                                               std::stop_token cancellation) {
    if (maximum_bytes == 0U || maximum_bytes > kVerifiedFileSplitterMaximumManifestBytes) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest output limit is invalid.");
    }
    auto validated = validate_manifest(manifest, maximum_chunks, cancellation);
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    try {
        Json root = Json::object();
        root["format"] = kManifestFormat;
        root["version"] = manifest.version;
        Json original = Json::object();
        original["name"] = manifest.original_name;
        original["size"] = manifest.original_size;
        original["modified_time"] = manifest.original_modified_time;
        original["permissions"] = manifest.original_permissions;
        original["sha256"] = manifest.original_sha256;
        root["original"] = std::move(original);
        root["chunk_size"] = manifest.chunk_size;
        Json chunks = Json::array();
        for (std::size_t index = 0U; index < manifest.chunks.size(); ++index) {
            if ((index & 0x3ffU) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto& chunk = manifest.chunks[index];
            Json item = Json::object();
            item["id"] = chunk.id;
            item["order"] = chunk.order;
            item["size"] = chunk.size;
            item["sha256"] = chunk.sha256;
            chunks.push_back(std::move(item));
        }
        root["chunks"] = std::move(chunks);
        std::string serialized = root.dump(-1, ' ', false, Json::error_handler_t::strict);
        if (serialized.size() > maximum_bytes) {
            return error(OperationErrorCode::invalid_input, "The verified file manifest exceeds its output limit.");
        }
        return serialized;
    } catch (const std::exception&) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest could not be serialized safely.");
    }
}

OperationResult<VerifiedFileManifest> parse_verified_file_manifest(std::string_view json,
                                                                   std::size_t maximum_chunks,
                                                                   std::stop_token cancellation) {
    if (json.empty() || json.size() > kVerifiedFileSplitterMaximumManifestBytes ||
        maximum_chunks == 0U || maximum_chunks > kVerifiedFileSplitterMaximumChunks) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest size or limits are invalid.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    try {
        const auto root = Json::parse(json.begin(), json.end(), nullptr, true, false);
        std::uint64_t version = 0U;
        std::uint64_t chunk_size = 0U;
        if (!root.is_object() || root.size() != 6U || root.value("format", std::string{}) != kManifestFormat ||
            !root.contains("version") || !read_unsigned_integer(root["version"], version) || version != 1U ||
            !root.contains("original") ||
            !root["original"].is_object() || root["original"].size() != 5U ||
            !root.contains("chunk_size") || !read_unsigned_integer(root["chunk_size"], chunk_size) ||
            !root.contains("chunks") || !root["chunks"].is_array() || root["chunks"].size() > maximum_chunks) {
            return error(OperationErrorCode::invalid_input, "The verified file manifest structure is invalid.");
        }
        const auto& original = root["original"];
        std::uint64_t original_size = 0U;
        std::int64_t original_modified_time = 0;
        std::uint64_t original_permissions = 0U;
        if (!original.contains("name") || !original["name"].is_string() || !original.contains("size") ||
            !read_unsigned_integer(original["size"], original_size) || !original.contains("modified_time") ||
            !read_signed_integer(original["modified_time"], original_modified_time) ||
            !original.contains("permissions") ||
            !read_unsigned_integer(original["permissions"], original_permissions) ||
            original_permissions > std::numeric_limits<std::uint32_t>::max() || !original.contains("sha256") ||
            !original["sha256"].is_string()) {
            return error(OperationErrorCode::invalid_input, "The verified file manifest metadata is invalid.");
        }
        VerifiedFileManifest manifest;
        manifest.version = 1U;
        manifest.original_name = original["name"].get<std::string>();
        manifest.original_size = original_size;
        manifest.original_modified_time = original_modified_time;
        manifest.original_permissions = static_cast<std::uint32_t>(original_permissions);
        manifest.original_sha256 = original["sha256"].get<std::string>();
        manifest.chunk_size = chunk_size;
        manifest.chunks.reserve(root["chunks"].size());
        for (std::size_t index = 0U; index < root["chunks"].size(); ++index) {
            if ((index & 0x3ffU) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto& item = root["chunks"][index];
            std::uint64_t order = 0U;
            std::uint64_t size = 0U;
            if (!item.is_object() || item.size() != 4U || !item.contains("id") || !item["id"].is_string() ||
                !item.contains("order") || !read_unsigned_integer(item["order"], order) || !item.contains("size") ||
                !read_unsigned_integer(item["size"], size) || !item.contains("sha256") ||
                !item["sha256"].is_string()) {
                return error(OperationErrorCode::invalid_input,
                             "The verified file manifest contains an invalid chunk record.");
            }
            manifest.chunks.push_back(VerifiedFileChunk{item["id"].get<std::string>(),
                                                         order,
                                                         size,
                                                         item["sha256"].get<std::string>()});
        }
        auto validated = validate_manifest(manifest, maximum_chunks, cancellation);
        if (std::holds_alternative<OperationError>(validated)) {
            return std::get<OperationError>(std::move(validated));
        }
        return manifest;
    } catch (const std::exception&) {
        return error(OperationErrorCode::invalid_input, "The verified file manifest is malformed or out of range.");
    }
}

OperationResult<VerifiedFileSplitResult> split_file_verified(const std::filesystem::path& input_path,
                                                              const VerifiedFileSplitOptions& options,
                                                              std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (options.chunk_size == 0U || options.chunk_size > kVerifiedFileSplitterMaximumChunkBytes ||
        options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kVerifiedFileSplitterMaximumFileBytes || options.maximum_chunks == 0U ||
        options.maximum_chunks > kVerifiedFileSplitterMaximumChunks || options.maximum_manifest_bytes == 0U ||
        options.maximum_manifest_bytes > kVerifiedFileSplitterMaximumManifestBytes ||
        !safe_manifest_filename(options.manifest_filename) || !is_ordinary_directory(options.output_directory)) {
        return error(OperationErrorCode::invalid_input, "The verified file split destinations or limits are invalid.");
    }
    auto source_result = open_read_file(input_path);
    if (std::holds_alternative<OperationError>(source_result)) {
        return std::get<OperationError>(std::move(source_result));
    }
    auto source = std::get<SafeFile>(std::move(source_result));
    if (source.metadata().size > options.maximum_input_bytes ||
        source.metadata().size > kVerifiedFileSplitterMaximumFileBytes) {
        return error(OperationErrorCode::invalid_input, "The selected input exceeds the verified split size limit.");
    }
    const auto source_name = path_to_utf8(input_path.filename());
    if (!safe_original_name(source_name)) {
        return error(OperationErrorCode::invalid_input, "The selected input filename is not a safe UTF-8 basename.");
    }
    const auto count = source.metadata().size == 0U ? 0U : 1U + (source.metadata().size - 1U) / options.chunk_size;
    if (count > options.maximum_chunks) {
        return error(OperationErrorCode::invalid_input, "The selected input requires too many output chunks.");
    }

    VerifiedFileManifest manifest;
    manifest.original_name = source_name;
    manifest.original_size = source.metadata().size;
    manifest.original_modified_time = source.metadata().modified_time;
    manifest.original_permissions = source.metadata().permissions;
    manifest.chunk_size = options.chunk_size;
    manifest.chunks.reserve(static_cast<std::size_t>(count));
    std::vector<std::filesystem::path> created_files;
    created_files.reserve(static_cast<std::size_t>(count) + 1U);
    Sha256 full_hash;
    if (!full_hash.valid()) {
        return error(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
    }
    std::array<unsigned char, kReadBufferBytes> buffer{};
    std::uint64_t total_read = 0U;
    for (std::uint64_t index = 0U; index < count; ++index) {
        if (cancellation.stop_requested()) {
            cleanup_created(created_files);
            return cancelled_error();
        }
        const auto expected_chunk_size = std::min(options.chunk_size, source.metadata().size - total_read);
        const auto temporary_path = options.output_directory / unique_temporary_name("split", index);
        auto temporary_result = create_new_file(temporary_path);
        if (std::holds_alternative<OperationError>(temporary_result)) {
            cleanup_created(created_files);
            return std::get<OperationError>(std::move(temporary_result));
        }
        created_files.push_back(temporary_path);
        auto chunk_output = std::get<SafeFile>(std::move(temporary_result));
        Sha256 chunk_hash;
        if (!chunk_hash.valid()) {
            cleanup_created(created_files);
            return error(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
        }
        std::uint64_t chunk_read = 0U;
        while (chunk_read < expected_chunk_size) {
            if (cancellation.stop_requested()) {
                chunk_output.close();
                cleanup_created(created_files);
                return cancelled_error();
            }
            const auto capacity = static_cast<std::size_t>(
                std::min<std::uint64_t>(buffer.size(), expected_chunk_size - chunk_read));
            std::size_t received = 0U;
            if (!source.read(buffer.data(), capacity, received)) {
                chunk_output.close();
                cleanup_created(created_files);
                return error(OperationErrorCode::io_error, "The selected input could not be read completely.");
            }
            if (received == 0U) {
                chunk_output.close();
                cleanup_created(created_files);
                return error(OperationErrorCode::io_error, "The selected input changed while it was being split.");
            }
            if (!full_hash.update(buffer.data(), received) || !chunk_hash.update(buffer.data(), received) ||
                !chunk_output.write_all(buffer.data(), received)) {
                chunk_output.close();
                cleanup_created(created_files);
                return error(OperationErrorCode::io_error, "A verified chunk could not be written completely.");
            }
            chunk_read += received;
            total_read += received;
        }
        if (!chunk_output.flush()) {
            chunk_output.close();
            cleanup_created(created_files);
            return error(OperationErrorCode::io_error, "A verified chunk could not be flushed to storage.");
        }
        chunk_output.close();
        std::string chunk_digest;
        if (!chunk_hash.finish(chunk_digest)) {
            cleanup_created(created_files);
            return error(OperationErrorCode::internal_error, "A chunk SHA-256 checksum could not be computed.");
        }
        const auto chunk_id = chunk_identifier(index, chunk_read, chunk_digest);
        if (chunk_id.empty()) {
            cleanup_created(created_files);
            return error(OperationErrorCode::internal_error, "A stable chunk identifier could not be computed.");
        }
        const auto final_path = options.output_directory / chunk_filename(chunk_id);
        if (!commit_no_replace(temporary_path, final_path)) {
            cleanup_created(created_files);
            return error(OperationErrorCode::invalid_input,
                         "A chunk output already exists or could not be committed without replacement.");
        }
        created_files.back() = final_path;
        manifest.chunks.push_back(VerifiedFileChunk{chunk_id, index, chunk_read, std::move(chunk_digest)});
    }
    std::array<unsigned char, 1U> extra{};
    std::size_t extra_count = 0U;
    if (!source.read(extra.data(), extra.size(), extra_count) || extra_count != 0U) {
        cleanup_created(created_files);
        return error(OperationErrorCode::io_error, "The selected input changed while it was being split.");
    }
    if (!full_hash.finish(manifest.original_sha256)) {
        cleanup_created(created_files);
        return error(OperationErrorCode::internal_error, "The original file SHA-256 checksum could not be computed.");
    }
    if (cancellation.stop_requested()) {
        cleanup_created(created_files);
        return cancelled_error();
    }
    auto serialized = serialize_verified_file_manifest(manifest, options.maximum_manifest_bytes,
                                                       options.maximum_chunks, cancellation);
    if (std::holds_alternative<OperationError>(serialized)) {
        cleanup_created(created_files);
        return std::get<OperationError>(std::move(serialized));
    }
    const auto manifest_path = options.output_directory / options.manifest_filename;
    auto manifest_output_result = create_new_file(manifest_path);
    if (std::holds_alternative<OperationError>(manifest_output_result)) {
        cleanup_created(created_files);
        return std::get<OperationError>(std::move(manifest_output_result));
    }
    created_files.push_back(manifest_path);
    auto manifest_output = std::get<SafeFile>(std::move(manifest_output_result));
    const auto& manifest_bytes = std::get<std::string>(serialized);
    if (cancellation.stop_requested()) {
        manifest_output.close();
        cleanup_created(created_files);
        return cancelled_error();
    }
    if (!manifest_output.write_all(manifest_bytes.data(), manifest_bytes.size()) || !manifest_output.flush()) {
        manifest_output.close();
        cleanup_created(created_files);
        return error(OperationErrorCode::io_error, "The verified file manifest could not be written completely.");
    }
    manifest_output.close();
    return VerifiedFileSplitResult{std::move(manifest), manifest_path};
}

OperationResult<std::filesystem::path> join_file_verified(const std::filesystem::path& manifest_path,
                                                          const std::filesystem::path& destination_path,
                                                          const VerifiedFileJoinOptions& options,
                                                          std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kVerifiedFileSplitterMaximumFileBytes || options.maximum_chunks == 0U ||
        options.maximum_chunks > kVerifiedFileSplitterMaximumChunks || options.maximum_manifest_bytes == 0U ||
        options.maximum_manifest_bytes > kVerifiedFileSplitterMaximumManifestBytes ||
        !path_is_bounded(destination_path)) {
        return error(OperationErrorCode::invalid_input, "The verified file join destination or limits are invalid.");
    }
    if (destination_path.filename().empty() || destination_path.filename() == "." ||
        destination_path.filename() == "..") {
        return error(OperationErrorCode::invalid_input, "The verified file join destination must name a file.");
    }
    auto parent_valid = validate_parent_directory(destination_path);
    if (std::holds_alternative<OperationError>(parent_valid)) {
        return std::get<OperationError>(std::move(parent_valid));
    }
    auto manifest_bytes_result = read_manifest_file(manifest_path, options.maximum_manifest_bytes, cancellation);
    if (std::holds_alternative<OperationError>(manifest_bytes_result)) {
        return std::get<OperationError>(std::move(manifest_bytes_result));
    }
    auto manifest_result = parse_verified_file_manifest(std::get<std::string>(manifest_bytes_result),
                                                        options.maximum_chunks, cancellation);
    if (std::holds_alternative<OperationError>(manifest_result)) {
        return std::get<OperationError>(std::move(manifest_result));
    }
    auto manifest = std::get<VerifiedFileManifest>(std::move(manifest_result));
    if (manifest.original_size > options.maximum_output_bytes) {
        return error(OperationErrorCode::invalid_input, "The reconstructed file exceeds its output size limit.");
    }

    SafeFile temporary_output;
    const auto destination_parent = destination_path.has_parent_path() ? destination_path.parent_path()
                                                                        : std::filesystem::current_path();
    auto temporary_path_result = create_temporary_destination(destination_parent, temporary_output);
    if (std::holds_alternative<OperationError>(temporary_path_result)) {
        return std::get<OperationError>(std::move(temporary_path_result));
    }
    const auto temporary_path = std::get<std::filesystem::path>(std::move(temporary_path_result));
    bool temporary_exists = true;
    auto remove_temporary = [&]() noexcept {
        if (temporary_exists) {
            temporary_output.close();
            std::error_code ignored;
            std::filesystem::remove(temporary_path, ignored);
            temporary_exists = false;
        }
    };

    Sha256 full_hash;
    if (!full_hash.valid()) {
        remove_temporary();
        return error(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
    }
    std::array<unsigned char, kReadBufferBytes> buffer{};
    const auto chunk_directory = manifest_path.parent_path().empty() ? std::filesystem::current_path()
                                                                      : manifest_path.parent_path();
    std::uint64_t total = 0U;
    for (const auto& chunk : manifest.chunks) {
        if (cancellation.stop_requested()) {
            remove_temporary();
            return cancelled_error();
        }
        const auto chunk_path = chunk_directory / chunk_filename(chunk.id);
        auto chunk_result = open_read_file(chunk_path);
        if (std::holds_alternative<OperationError>(chunk_result)) {
            remove_temporary();
            return error(OperationErrorCode::invalid_input, "A chunk is missing, linked, or cannot be opened safely.");
        }
        auto chunk_input = std::get<SafeFile>(std::move(chunk_result));
        if (chunk_input.metadata().size != chunk.size) {
            remove_temporary();
            return error(OperationErrorCode::invalid_input, "A chunk size does not match its manifest record.");
        }
        Sha256 chunk_hash;
        if (!chunk_hash.valid()) {
            remove_temporary();
            return error(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
        }
        std::uint64_t chunk_total = 0U;
        while (chunk_total < chunk.size) {
            if (cancellation.stop_requested()) {
                remove_temporary();
                return cancelled_error();
            }
            const auto capacity = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), chunk.size - chunk_total));
            std::size_t received = 0U;
            if (!chunk_input.read(buffer.data(), capacity, received) || received == 0U) {
                remove_temporary();
                return error(OperationErrorCode::io_error, "A chunk could not be read completely.");
            }
            if (!chunk_hash.update(buffer.data(), received) || !full_hash.update(buffer.data(), received) ||
                !temporary_output.write_all(buffer.data(), received)) {
                remove_temporary();
                return error(OperationErrorCode::io_error, "A chunk could not be verified or reconstructed.");
            }
            chunk_total += received;
            total += received;
        }
        std::array<unsigned char, 1U> extra_chunk_byte{};
        std::size_t extra_received = 0U;
        std::string actual_chunk_hash;
        if (!chunk_input.read(extra_chunk_byte.data(), extra_chunk_byte.size(), extra_received) || extra_received != 0U ||
            !chunk_hash.finish(actual_chunk_hash) || actual_chunk_hash != chunk.sha256) {
            remove_temporary();
            return error(OperationErrorCode::invalid_input, "A chunk failed its size or SHA-256 integrity check.");
        }
    }
    std::string actual_full_hash;
    if (total != manifest.original_size || !full_hash.finish(actual_full_hash) ||
        actual_full_hash != manifest.original_sha256) {
        remove_temporary();
        return error(OperationErrorCode::invalid_input,
                     "The reconstructed file does not match the original size and SHA-256 checksum.");
    }
    if (cancellation.stop_requested()) {
        remove_temporary();
        return cancelled_error();
    }
    if (!temporary_output.flush()) {
        remove_temporary();
        return error(OperationErrorCode::io_error, "The reconstructed file could not be flushed to storage.");
    }
    temporary_output.close();
    if (!commit_no_replace(temporary_path, destination_path)) {
        remove_temporary();
        return error(OperationErrorCode::invalid_input,
                     "The output destination already exists or could not be committed without replacement.");
    }
    temporary_exists = false;
    return destination_path;
}

} // namespace nudglet::diagnostics
