// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/searchable_pdf_workflow.h"

#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/process.h"
#include "nudglet/workers/podofo_searchable_pdf_worker_protocol.h"
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

namespace fs = std::filesystem;
using workers::PdfiumDocumentInfo;
using workers::PdfiumRenderedPage;
using workers::PodofoSearchablePdfWorkerRequest;
using workers::PodofoSearchablePdfPage;
using workers::PodofoSearchablePdfPageState;
using workers::TesseractOcrWorkerAvailability;

inline constexpr std::size_t kMaximumWorkflowSourceBytes =
    workers::kPdfiumWorkerMaximumInputBytes;
inline constexpr std::size_t kMaximumWorkflowFontBytes =
    workers::kPodofoSearchablePdfWorkerMaximumFontBytes;
inline constexpr std::uint32_t kMinimumOcrDpi = 36U;
inline constexpr std::uint32_t kMaximumOcrDpi = 600U;
inline constexpr std::size_t kDigestBytes = 32U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError io_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Searchable PDF creation was cancelled."};
}

[[nodiscard]] std::string path_to_utf8(const fs::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] fs::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return fs::path(encoded);
}

[[nodiscard]] bool valid_explicit_path(const fs::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    try {
        const auto encoded = path_to_utf8(path);
        return !encoded.empty() && encoded.size() <= workers::kPodofoSearchablePdfWorkerMaximumPathBytes &&
               encoded.find('\0') == std::string::npos;
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

[[nodiscard]] bool is_local_directory_without_following(const fs::path& path) noexcept {
#if defined(_WIN32)
    const auto directory = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                         OPEN_EXISTING,
                                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool valid = ::GetFileInformationByHandle(directory, &info) != 0 &&
                       (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U &&
                       (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U;
    ::CloseHandle(directory);
    return valid;
#else
#if !defined(O_NOFOLLOW) || !defined(O_DIRECTORY)
    (void)path;
    return false;
#else
    const auto descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    if (descriptor < 0) return false;
    struct stat info {};
    const bool valid = ::fstat(descriptor, &info) == 0 && S_ISDIR(info.st_mode);
    ::close(descriptor);
    return valid;
#endif
#endif
}

[[nodiscard]] bool is_pdf_path(const fs::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
    });
    return extension == ".pdf";
}

[[nodiscard]] std::string lower_ascii(std::string value) {
    for (char& character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'Z') character = static_cast<char>(byte + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] bool normalize_bcp47(std::string_view input, std::string& output) {
    if (input.empty() || input.size() > kSearchablePdfMakerMaximumLanguageTagBytes) return false;
    std::size_t component = 0U;
    std::size_t component_length = 0U;
    output.clear();
    output.reserve(input.size());
    for (const char character : input) {
        if (character == '-') {
            if ((component == 0U && (component_length < 2U || component_length > 3U)) ||
                (component != 0U && (component_length == 0U || component_length > 8U))) return false;
            ++component;
            component_length = 0U;
            output.push_back('-');
            continue;
        }
        const auto byte = static_cast<unsigned char>(character);
        const bool alpha = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';
        if ((component == 0U && !alpha) || (component != 0U && !alpha && !digit)) return false;
        ++component_length;
        output.push_back(static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte));
    }
    return (component == 0U && component_length >= 2U && component_length <= 3U) ||
           (component != 0U && component_length > 0U && component_length <= 8U);
}

[[nodiscard]] bool valid_tesseract_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes) return false;
    for (const auto character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) return false;
    }
    return true;
}

[[nodiscard]] bool language_mapping(const std::vector<SearchablePdfLanguageSelection>& selections,
                                    std::vector<std::string>& tesseract_ids,
                                    std::vector<std::string>& bcp47_tags,
                                    std::vector<std::pair<std::string, std::string>>& mapping) {
    if (selections.empty() || selections.size() > workers::kTesseractOcrWorkerMaximumLanguages) return false;
    tesseract_ids.clear();
    bcp47_tags.clear();
    mapping.clear();
    for (const auto& selection : selections) {
        std::string tag;
        if (!valid_tesseract_id(selection.tesseract_language_id) || selection.bcp47_tag.empty() ||
            !normalize_bcp47(selection.bcp47_tag, tag) ||
            std::find(tesseract_ids.begin(), tesseract_ids.end(), selection.tesseract_language_id) !=
                tesseract_ids.end()) return false;
        tesseract_ids.push_back(selection.tesseract_language_id);
        if (std::find(bcp47_tags.begin(), bcp47_tags.end(), tag) == bcp47_tags.end()) {
            bcp47_tags.push_back(tag);
        }
        mapping.emplace_back(selection.tesseract_language_id, std::move(tag));
    }
    return true;
}

[[nodiscard]] std::optional<std::string> bcp47_for_model(
    std::string_view tesseract_id,
    const std::vector<std::pair<std::string, std::string>>& mapping) {
    const auto found = std::find_if(mapping.begin(), mapping.end(), [tesseract_id](const auto& item) {
        return item.first == tesseract_id;
    });
    if (found == mapping.end()) return std::nullopt;
    return found->second;
}

[[nodiscard]] std::string make_request_id(std::string_view stage, std::size_t index = 0U) {
    static std::atomic<std::uint64_t> sequence{0U};
    const auto tick = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    return "spdf-" + std::string(stage) + "-" + std::to_string(tick) + "-" +
           std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) + "-" + std::to_string(index);
}

[[nodiscard]] OperationResult<bool> emit_progress(
    const SearchablePdfWorkflowProgressCallback& callback, SearchablePdfWorkflowStage stage,
    std::size_t completed, std::size_t total, std::uint32_t percent) {
    if (!callback) return true;
    try {
        callback({stage, completed, total, std::min<std::uint32_t>(percent, 100U)});
        return true;
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error,
                              "The searchable-PDF progress callback could not complete."};
    }
}

class TemporaryDirectory final {
  public:
    explicit TemporaryDirectory(fs::path path) : path_(std::move(path)) {}
    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
    TemporaryDirectory(TemporaryDirectory&& other) noexcept : path_(std::move(other.path_)) {
        other.path_.clear();
    }
    TemporaryDirectory& operator=(TemporaryDirectory&& other) noexcept {
        if (this != &other) {
            cleanup();
            path_ = std::move(other.path_);
            other.path_.clear();
        }
        return *this;
    }
    ~TemporaryDirectory() { cleanup(); }
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

  private:
    void cleanup() noexcept {
        if (path_.empty()) return;
        std::error_code ignored;
        fs::remove_all(path_, ignored);
        path_.clear();
    }
    fs::path path_;
};

[[nodiscard]] OperationResult<TemporaryDirectory> create_private_workspace(const fs::path* requested_parent = nullptr) {
#if defined(_WIN32)
    fs::path parent;
    if (requested_parent != nullptr) {
        parent = *requested_parent;
    } else {
        std::array<wchar_t, 32'768U> temporary_buffer{};
        const auto length = ::GetTempPathW(static_cast<DWORD>(temporary_buffer.size()), temporary_buffer.data());
        if (length == 0U || length >= temporary_buffer.size()) {
            return io_error("A local temporary directory could not be resolved.");
        }
        parent = fs::path(std::wstring(temporary_buffer.data(), length));
    }
    const auto parent_status = ::GetFileAttributesW(parent.c_str());
    if (parent_status == INVALID_FILE_ATTRIBUTES || (parent_status & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        (parent_status & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return io_error("The local temporary directory is not a regular non-reparse directory.");
    }

    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return io_error("A private temporary directory security descriptor could not be created.");
    }
    DWORD user_size = 0U;
    static_cast<void>(::GetTokenInformation(token, TokenUser, nullptr, 0U, &user_size));
    if (user_size == 0U || user_size > (64U << 10U)) {
        ::CloseHandle(token);
        return io_error("A private temporary directory security descriptor could not be created.");
    }
    std::vector<std::byte> user_buffer(user_size);
    if (!::GetTokenInformation(token, TokenUser, user_buffer.data(), user_size, &user_size)) {
        ::CloseHandle(token);
        return io_error("A private temporary directory security descriptor could not be created.");
    }
    ::CloseHandle(token);
    auto* user = reinterpret_cast<TOKEN_USER*>(user_buffer.data());
    const auto sid_bytes = ::GetLengthSid(user->User.Sid);
    const auto acl_bytes = static_cast<DWORD>(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + sid_bytes);
    std::vector<std::byte> acl_buffer(acl_bytes);
    auto* acl = reinterpret_cast<PACL>(acl_buffer.data());
    SECURITY_DESCRIPTOR descriptor{};
    if (!::InitializeAcl(acl, acl_bytes, ACL_REVISION) ||
        !::AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, user->User.Sid) ||
        !::InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !::SetSecurityDescriptorOwner(&descriptor, user->User.Sid, FALSE) ||
        !::SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !::SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        return io_error("A private temporary directory security descriptor could not be created.");
    }
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};
    try {
        std::random_device random;
        for (unsigned attempt = 0U; attempt < 64U; ++attempt) {
            const auto suffix = std::to_wstring(::GetCurrentProcessId()) + L"-" +
                                std::to_wstring(::GetTickCount64()) + L"-" +
                                std::to_wstring(random()) + L"-" + std::to_wstring(attempt);
            const auto candidate = parent / (L"nudglet-searchable-" + suffix);
            if (::CreateDirectoryW(candidate.c_str(), &attributes)) return TemporaryDirectory(candidate);
            if (::GetLastError() != ERROR_ALREADY_EXISTS) break;
        }
    } catch (...) {
        return io_error("A private temporary directory could not be created.");
    }
    return io_error("A unique private temporary directory could not be created.");
#else
    std::error_code error;
    const auto temporary_root = requested_parent == nullptr ? fs::temp_directory_path(error) : *requested_parent;
    const auto temporary = fs::canonical(temporary_root, error);
    if (error || !fs::is_directory(temporary, error) || error) {
        return io_error("A local temporary directory could not be resolved safely.");
    }
    auto pattern = (temporary / "nudglet-searchable-XXXXXX").string();
    std::vector<char> writable_pattern(pattern.begin(), pattern.end());
    writable_pattern.push_back('\0');
    const auto* created = ::mkdtemp(writable_pattern.data());
    if (created == nullptr) return io_error("A private temporary directory could not be created.");
    return TemporaryDirectory(fs::path(created));
#endif
}

[[nodiscard]] OperationResult<std::vector<std::byte>> read_bounded_regular_file(
    const fs::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (!valid_explicit_path(path)) return invalid("A required local file path is not absolute and normalized.");
#if defined(_WIN32)
    const auto file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = ::GetLastError();
        return OperationError{code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                                   ? OperationErrorCode::not_found
                                   : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                                : OperationErrorCode::io_error,
                               "A required local file could not be opened safely."};
    }
    BY_HANDLE_FILE_INFORMATION before{};
    if (!::GetFileInformationByHandle(file, &before) ||
        (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        ::CloseHandle(file);
        return invalid("A required local input must be a regular file without a reparse point.");
    }
    const auto size = (static_cast<std::uint64_t>(before.nFileSizeHigh) << 32U) | before.nFileSizeLow;
    if (size == 0U || size > maximum_bytes || size > std::numeric_limits<std::size_t>::max()) {
        ::CloseHandle(file);
        return invalid("A required local file is empty or exceeds its configured byte limit.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::CloseHandle(file);
            return cancelled();
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read = 0U;
        if (!::ReadFile(file, bytes.data() + offset, amount, &read, nullptr) || read == 0U) {
            ::CloseHandle(file);
            return io_error("A required local file changed or ended while being read.");
        }
        offset += read;
    }
    char extra{};
    DWORD extra_read = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ::ReadFile(file, &extra, 1U, &extra_read, nullptr) && extra_read == 0U &&
                        ::GetFileInformationByHandle(file, &after) &&
                        before.dwVolumeSerialNumber == after.dwVolumeSerialNumber &&
                        before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow &&
                        before.nFileSizeHigh == after.nFileSizeHigh && before.nFileSizeLow == after.nFileSizeLow &&
                        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
                        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    ::CloseHandle(file);
    if (!stable) return io_error("A required local file changed while being read.");
    return bytes;
#else
#if !defined(O_NOFOLLOW)
    (void)maximum_bytes;
    return unsupported("This platform cannot open searchable-PDF inputs without following symbolic links.");
#else
    const auto descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        const auto code = errno;
        return {code == ENOENT ? OperationErrorCode::not_found
                : code == EACCES || code == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                "A required local file could not be opened safely."};
    }
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode)) {
        ::close(descriptor);
        return invalid("A required local input must be a regular non-symlink file.");
    }
    if (before.st_size <= 0 || static_cast<std::uintmax_t>(before.st_size) > maximum_bytes ||
        static_cast<std::uintmax_t>(before.st_size) > std::numeric_limits<std::size_t>::max()) {
        ::close(descriptor);
        return invalid("A required local file is empty or exceeds its configured byte limit.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            return cancelled();
        }
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            return io_error("A required local file changed or ended while being read.");
        }
        offset += static_cast<std::size_t>(count);
    }
    char extra{};
    ssize_t extra_count{};
    do {
        extra_count = ::read(descriptor, &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    struct stat after {};
    const bool after_read = ::fstat(descriptor, &after) == 0;
#if defined(__APPLE__)
    const bool same_times = before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec &&
                            before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
                            before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec &&
                            before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    const bool same_times = before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
                            before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
                            before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
                            before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
    const bool stable = extra_count == 0 && after_read &&
                        before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
                        before.st_size == after.st_size && same_times;
    ::close(descriptor);
    if (!stable) return io_error("A required local file changed while being read.");
    return bytes;
#endif
#endif
}

[[nodiscard]] OperationResult<bool> write_private_file_exclusive(
    const fs::path& path, std::span<const std::byte> bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (!valid_explicit_path(path) || bytes.empty()) return invalid("A private searchable-PDF artifact path or body is invalid.");
#if defined(_WIN32)
    const auto file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = ::GetLastError();
        return OperationError{code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                                   ? OperationErrorCode::invalid_input
                                   : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                                : OperationErrorCode::io_error,
                               "A new private searchable-PDF artifact could not be created."};
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (!::WriteFile(file, bytes.data() + offset, amount, &written, nullptr) || written == 0U) {
            okay = false;
            break;
        }
        offset += written;
    }
    if (okay && !::FlushFileBuffers(file)) okay = false;
    ::CloseHandle(file);
    if (!okay) {
        static_cast<void>(::DeleteFileW(path.c_str()));
        return cancellation.stop_requested() ? OperationResult<bool>{cancelled()}
                                             : OperationResult<bool>{io_error("A private searchable-PDF artifact could not be written completely.")};
    }
    return true;
#else
#if !defined(O_NOFOLLOW)
    return unsupported("This platform cannot create private artifacts without following symbolic links.");
#else
    const auto descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                   S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        const auto code = errno;
        return {code == EEXIST ? OperationErrorCode::invalid_input
                : code == EACCES || code == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                "A new private searchable-PDF artifact could not be created."};
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto written = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && ::fsync(descriptor) != 0) okay = false;
    ::close(descriptor);
    if (!okay) {
        static_cast<void>(::unlink(path.c_str()));
        return cancellation.stop_requested() ? OperationResult<bool>{cancelled()}
                                             : OperationResult<bool>{io_error("A private searchable-PDF artifact could not be written completely.")};
    }
    return true;
#endif
#endif
}

[[nodiscard]] OperationResult<bool> verify_file_matches_bytes(
    const fs::path& path, std::span<const std::byte> expected, std::size_t maximum_bytes,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (!valid_explicit_path(path) || expected.empty() || expected.size() > maximum_bytes) {
        return invalid("A persisted searchable-PDF artifact is outside its byte or path bounds.");
    }
#if defined(_WIN32)
    const auto file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return io_error("A persisted searchable-PDF artifact could not be reopened safely.");
    BY_HANDLE_FILE_INFORMATION before{};
    if (!::GetFileInformationByHandle(file, &before) ||
        (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        ::CloseHandle(file);
        return invalid("A persisted searchable-PDF artifact is not a regular file without a reparse point.");
    }
    const auto size = (static_cast<std::uint64_t>(before.nFileSizeHigh) << 32U) | before.nFileSizeLow;
    if (size != expected.size() || size > maximum_bytes) {
        ::CloseHandle(file);
        return io_error("Persisted searchable-PDF bytes do not match the attested output size.");
    }
    std::array<std::byte, 1U << 16U> buffer{};
    std::size_t offset = 0U;
    bool equal = true;
    while (offset < expected.size()) {
        if (cancellation.stop_requested()) {
            ::CloseHandle(file);
            return cancelled();
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), expected.size() - offset));
        DWORD read = 0U;
        if (!::ReadFile(file, buffer.data(), amount, &read, nullptr) || read == 0U ||
            !std::equal(buffer.begin(), buffer.begin() + read, expected.begin() + static_cast<std::ptrdiff_t>(offset))) {
            equal = false;
            break;
        }
        offset += read;
    }
    char extra{};
    DWORD extra_read = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ::ReadFile(file, &extra, 1U, &extra_read, nullptr) && extra_read == 0U &&
                        ::GetFileInformationByHandle(file, &after) &&
                        before.dwVolumeSerialNumber == after.dwVolumeSerialNumber &&
                        before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow &&
                        before.nFileSizeHigh == after.nFileSizeHigh && before.nFileSizeLow == after.nFileSizeLow &&
                        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
                        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    ::CloseHandle(file);
    if (!equal || offset != expected.size() || !stable) {
        return io_error("Persisted searchable-PDF bytes changed or differ from the attested output.");
    }
    return true;
#else
#if !defined(O_NOFOLLOW)
    return unsupported("This platform cannot read persisted artifacts without following symbolic links.");
#else
    const auto descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) return io_error("A persisted searchable-PDF artifact could not be reopened safely.");
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        static_cast<std::uintmax_t>(before.st_size) != expected.size() ||
        static_cast<std::uintmax_t>(before.st_size) > maximum_bytes) {
        ::close(descriptor);
        return io_error("Persisted searchable-PDF bytes do not match the attested output size.");
    }
    std::array<std::byte, 1U << 16U> buffer{};
    std::size_t offset = 0U;
    bool equal = true;
    while (offset < expected.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            return cancelled();
        }
        const auto amount = std::min<std::size_t>(buffer.size(), expected.size() - offset);
        const auto count = ::read(descriptor, buffer.data(), amount);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || !std::equal(buffer.begin(), buffer.begin() + count,
                                      expected.begin() + static_cast<std::ptrdiff_t>(offset))) {
            equal = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    char extra{};
    ssize_t extra_count{};
    do {
        extra_count = ::read(descriptor, &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    struct stat after {};
    const bool after_read = ::fstat(descriptor, &after) == 0;
#if defined(__APPLE__)
    const bool same_times = before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec &&
                            before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
                            before.st_ctimespec.tv_sec == after.st_ctimespec.tv_sec &&
                            before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    const bool same_times = before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
                            before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
                            before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
                            before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
    const bool stable = extra_count == 0 && after_read && before.st_dev == after.st_dev &&
                        before.st_ino == after.st_ino && before.st_size == after.st_size && same_times;
    ::close(descriptor);
    if (!equal || offset != expected.size() || !stable) {
        return io_error("Persisted searchable-PDF bytes changed or differ from the attested output.");
    }
    return true;
#endif
#endif
}

[[nodiscard]] OperationResult<std::string> sha256_hex(std::span<const std::byte> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    const auto* data = bytes.empty() ? reinterpret_cast<const unsigned char*>("")
                                     : reinterpret_cast<const unsigned char*>(bytes.data());
    if (EVP_Digest(data, bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != kDigestBytes) {
        return OperationError{OperationErrorCode::internal_error, "A bounded PDF digest could not be computed."};
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result(kDigestBytes * 2U, '0');
    for (std::size_t index = 0U; index < kDigestBytes; ++index) {
        result[index * 2U] = digits[digest[index] >> 4U];
        result[index * 2U + 1U] = digits[digest[index] & 0x0FU];
    }
    return result;
}

[[nodiscard]] OperationResult<std::string> sha256_file(const fs::path& path, std::size_t expected_bytes,
                                                       std::size_t maximum_bytes,
                                                       std::stop_token cancellation) {
    if (expected_bytes == 0U || expected_bytes > maximum_bytes) return invalid("PDF render digest input exceeds its bound.");
    auto bytes = read_bounded_regular_file(path, maximum_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&bytes)) return *error;
    const auto& content = std::get<std::vector<std::byte>>(bytes);
    if (content.size() != expected_bytes) return io_error("PDF render artifact size changed before verification.");
    return sha256_hex(content);
}

[[nodiscard]] OperationResult<fs::path> canonical_new_output_path(const fs::path& requested_path,
                                                                  const fs::path& source_path) {
    if (!valid_explicit_path(requested_path) || !is_pdf_path(requested_path) ||
        requested_path.filename().empty() || requested_path.filename() == "." ||
        requested_path.filename() == "..") {
        return invalid("The output must be a new absolute .pdf path with a regular filename.");
    }
    std::error_code error;
    const auto parent = fs::canonical(requested_path.parent_path(), error);
    if (error || !fs::is_directory(parent, error) || error) {
        return OperationError{OperationErrorCode::not_found, "The selected output directory does not exist."};
    }
    const auto target = parent / requested_path.filename();
    if (target == source_path) return invalid("The source PDF and output path must be different files.");
    error.clear();
    const auto status = fs::symlink_status(target, error);
    if (!error && status.type() != fs::file_type::not_found) {
        return invalid("The selected output already exists; existing files are never overwritten.");
    }
    if (error && error != std::errc::no_such_file_or_directory) {
        return io_error("The selected output path could not be inspected safely.");
    }
    return target;
}

[[nodiscard]] OperationResult<bool> publish_new_output(const fs::path& target,
                                                       std::span<const std::byte> bytes,
                                                       std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (!valid_explicit_path(target) || !is_pdf_path(target) || bytes.empty() ||
        bytes.size() > kSearchablePdfMakerMaximumOutputBytes) {
        return invalid("The verified PDF is outside the final output path or byte bounds.");
    }
    const auto parent = target.parent_path();
    const auto private_directory = create_private_workspace(&parent);
    if (const auto* error = std::get_if<OperationError>(&private_directory)) return *error;
    const auto& workspace = std::get<TemporaryDirectory>(private_directory);
    const auto staged = workspace.path() / "verified-output.pdf";
    const auto staged_result = write_private_file_exclusive(staged, bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&staged_result)) return *error;
    if (cancellation.stop_requested()) return cancelled();
#if defined(_WIN32)
    if (!::MoveFileExW(staged.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const auto code = ::GetLastError();
        return OperationError{code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS
                                   ? OperationErrorCode::invalid_input
                                   : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                                : OperationErrorCode::io_error,
                               "The verified PDF could not be published without replacing an existing file."};
    }
#else
    const auto parent_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent_fd < 0) return io_error("The output directory could not be opened without following symbolic links.");
    const auto staged_fd = ::open(workspace.path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (staged_fd < 0) {
        ::close(parent_fd);
        return io_error("The private output staging directory could not be reopened safely.");
    }
    struct stat staged_identity {};
    if (::fstatat(staged_fd, "verified-output.pdf", &staged_identity, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(staged_identity.st_mode)) {
        ::close(staged_fd);
        ::close(parent_fd);
        return io_error("The staged verified PDF is not a regular file.");
    }
    if (::linkat(staged_fd, "verified-output.pdf", parent_fd, target.filename().c_str(), 0) != 0) {
        const auto code = errno;
        ::close(staged_fd);
        ::close(parent_fd);
        return {code == EEXIST ? OperationErrorCode::invalid_input
                : code == EACCES || code == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                "The verified PDF could not be published without replacing an existing file."};
    }
    struct stat published_identity {};
    const bool same_file = ::fstatat(parent_fd, target.filename().c_str(), &published_identity,
                                     AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(published_identity.st_mode) &&
                           staged_identity.st_dev == published_identity.st_dev &&
                           staged_identity.st_ino == published_identity.st_ino;
    if (!same_file) {
        struct stat current_target {};
        if (::fstatat(parent_fd, target.filename().c_str(), &current_target, AT_SYMLINK_NOFOLLOW) == 0 &&
            current_target.st_dev == staged_identity.st_dev && current_target.st_ino == staged_identity.st_ino) {
            static_cast<void>(::unlinkat(parent_fd, target.filename().c_str(), 0));
        }
        ::close(staged_fd);
        ::close(parent_fd);
        return io_error("The published PDF did not match the private staged file.");
    }
    if (::fsync(parent_fd) != 0) {
        ::close(staged_fd);
        ::close(parent_fd);
        return io_error("The output directory could not be synchronized after PDF publication.");
    }
    ::close(staged_fd);
    ::close(parent_fd);
#endif
    const auto readback = verify_file_matches_bytes(target, bytes, kSearchablePdfMakerMaximumOutputBytes,
                                                    {});
    if (const auto* error = std::get_if<OperationError>(&readback)) return *error;
    return true;
}

[[nodiscard]] OperationResult<bool> validate_workflow_options(const SearchablePdfWorkflowOptions& options) {
    if (options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kSearchablePdfMakerMaximumOutputBytes ||
        options.maximum_output_bytes > options.podofo.maximum_output_bytes ||
        options.visual_verification_dpi < workers::kPdfiumWorkerMinimumDpi ||
        options.visual_verification_dpi > workers::kPdfiumWorkerMaximumDpi ||
        options.pdfium.maximum_pages == 0U ||
        options.pdfium.maximum_pages > workers::kPodofoSearchablePdfWorkerMaximumPages ||
        options.pdfium.maximum_input_bytes == 0U ||
        options.pdfium.maximum_input_bytes > kMaximumWorkflowSourceBytes ||
        options.pdfium.maximum_render_pixels > options.tesseract.maximum_pixels ||
        options.pdfium.maximum_render_dimension > options.tesseract.maximum_dimension) {
        return invalid("Searchable-PDF workflow limits are inconsistent with the isolated worker hard bounds.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_request_paths(const SearchablePdfWorkflowRequest& request) {
    if (!valid_explicit_path(request.source_pdf_path) || !is_pdf_path(request.source_pdf_path) ||
        !valid_explicit_path(request.output_pdf_path) || !is_pdf_path(request.output_pdf_path) ||
        !valid_explicit_path(request.font_file_path) || !valid_explicit_path(request.tessdata_directory) ||
        !valid_explicit_path(request.private_workspace_root) ||
        request.source_pdf_path == request.output_pdf_path || request.font_file_path == request.source_pdf_path ||
        request.font_file_path == request.output_pdf_path || request.ocr_dpi < kMinimumOcrDpi ||
        request.ocr_dpi > kMaximumOcrDpi || !std::isfinite(request.minimum_block_confidence) ||
        request.minimum_block_confidence < 0.0 || request.minimum_block_confidence > 1.0) {
        return invalid("Searchable-PDF paths, language data, resolution, or confidence settings are invalid.");
    }
    return true;
}

[[nodiscard]] OperationResult<fs::path> resolve_worker_executable(const fs::path& configured,
                                                                  std::string_view sibling_name) {
    fs::path path = configured;
    if (path.empty()) {
        const auto current = platform::current_executable_path();
        const auto* application = std::get_if<fs::path>(&current);
        if (application == nullptr) {
            return unsupported("The local PDF worker location could not be resolved.");
        }
        path = application->parent_path() / path_from_utf8(sibling_name);
    }
    if (!valid_explicit_path(path)) return invalid("A local worker executable path must be absolute and normalized.");
    std::error_code error;
    if (!fs::is_regular_file(fs::status(path, error)) || error) {
        return unsupported("A required local PDF/OCR worker provider is not installed at its selected path.");
    }
    return path;
}

[[nodiscard]] bool has_supported_sfnt_header(std::span<const std::byte> font) noexcept {
    if (font.size() < 12U) return false;
    const std::array<char, 4U> signature{
        static_cast<char>(std::to_integer<unsigned char>(font[0U])),
        static_cast<char>(std::to_integer<unsigned char>(font[1U])),
        static_cast<char>(std::to_integer<unsigned char>(font[2U])),
        static_cast<char>(std::to_integer<unsigned char>(font[3U]))};
    return signature == std::array<char, 4U>{'\0', '\1', '\0', '\0'} ||
           signature == std::array<char, 4U>{'O', 'T', 'T', 'O'} ||
           signature == std::array<char, 4U>{'t', 'r', 'u', 'e'};
}

[[nodiscard]] bool same_geometry(const SearchablePdfPageGeometry& left,
                                 const SearchablePdfPageGeometry& right) noexcept {
    constexpr double tolerance = 0.001;
    return left.rotation_degrees == right.rotation_degrees &&
           std::abs(left.display_width_points - right.display_width_points) <= tolerance &&
           std::abs(left.display_height_points - right.display_height_points) <= tolerance;
}

[[nodiscard]] std::string writer_request_id(std::size_t page_count) {
    return make_request_id("write", page_count);
}

} // namespace

OperationResult<SearchablePdfWorkflowReport> make_searchable_pdf_from_file(
    const SearchablePdfWorkflowRequest& request, const SearchablePdfWorkflowOptions& options,
    const SearchablePdfWorkflowProgressCallback& progress, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    auto path_validation = validate_request_paths(request);
    if (const auto* error = std::get_if<OperationError>(&path_validation)) return *error;
    auto options_validation = validate_workflow_options(options);
    if (const auto* error = std::get_if<OperationError>(&options_validation)) return *error;

    std::vector<std::string> tesseract_languages;
    std::vector<std::string> bcp47_languages;
    std::vector<std::pair<std::string, std::string>> language_map;
    if (!language_mapping(request.languages, tesseract_languages, bcp47_languages, language_map)) {
        return invalid("Select unique local Tesseract model IDs with an explicit BCP-47 tag for each model.");
    }
    if (request.ocr_dpi < kMinimumOcrDpi || request.ocr_dpi > kMaximumOcrDpi) {
        return invalid("Selected OCR resolution exceeds the local worker range.");
    }

    const auto pdfium_executable = resolve_worker_executable(options.pdfium.executable,
#if defined(_WIN32)
                                                             "nudglet-worker-pdf.exe"
#else
                                                             "nudglet-worker-pdf"
#endif
    );
    if (const auto* error = std::get_if<OperationError>(&pdfium_executable)) return *error;
    const auto tesseract_executable = resolve_worker_executable(options.tesseract.executable,
#if defined(_WIN32)
                                                                 "nudglet-worker-ocr.exe"
#else
                                                                 "nudglet-worker-ocr"
#endif
    );
    if (const auto* error = std::get_if<OperationError>(&tesseract_executable)) return *error;
    const auto podofo_executable = resolve_worker_executable(options.podofo.executable,
#if defined(_WIN32)
                                                              "nudglet-worker-podofo.exe"
#else
                                                              "nudglet-worker-podofo"
#endif
    );
    if (const auto* error = std::get_if<OperationError>(&podofo_executable)) return *error;

    auto pdfium_options = options.pdfium;
    pdfium_options.executable = std::get<fs::path>(pdfium_executable);
    auto tesseract_options = options.tesseract;
    tesseract_options.executable = std::get<fs::path>(tesseract_executable);
    auto podofo_options = options.podofo;
    podofo_options.executable = std::get<fs::path>(podofo_executable);
    podofo_options.maximum_output_bytes = options.maximum_output_bytes;
    workers::PdfiumWorkerClient pdfium(std::move(pdfium_options));
    workers::TesseractOcrWorkerClient tesseract(std::move(tesseract_options));
    workers::PodofoSearchablePdfWorkerClient podofo(std::move(podofo_options));

    auto source_bytes_result = read_bounded_regular_file(request.source_pdf_path,
                                                         kMaximumWorkflowSourceBytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_bytes_result)) return *error;
    auto source_bytes = std::get<std::vector<std::byte>>(std::move(source_bytes_result));
    std::error_code path_error;
    const auto canonical_source = fs::canonical(request.source_pdf_path, path_error);
    if (path_error) return io_error("The selected source PDF could not be resolved after its secure read.");
    const auto output_path_result = canonical_new_output_path(request.output_pdf_path, canonical_source);
    if (const auto* error = std::get_if<OperationError>(&output_path_result)) return *error;
    const auto output_path = std::get<fs::path>(output_path_result);

    // Emit preflight only after the request's source and new-output paths are proven usable, so a
    // rejected request reports no progress at all.
    auto initial_progress = emit_progress(progress, SearchablePdfWorkflowStage::preflight, 0U, 0U, 0U);
    if (const auto* error = std::get_if<OperationError>(&initial_progress)) return *error;
    auto font_bytes_result = read_bounded_regular_file(request.font_file_path, kMaximumWorkflowFontBytes,
                                                       cancellation);
    if (const auto* error = std::get_if<OperationError>(&font_bytes_result)) return *error;
    const auto& font_bytes = std::get<std::vector<std::byte>>(font_bytes_result);
    if (!has_supported_sfnt_header(font_bytes)) {
        return unsupported("The selected local font is not a supported TrueType/OpenType SFNT file.");
    }
    if (cancellation.stop_requested()) return cancelled();

    auto workspace_result = platform::PrivateTemporaryWorkspace::create(request.private_workspace_root);
    if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
    auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
    auto staged_source_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
    if (const auto* error = std::get_if<OperationError>(&staged_source_result)) return *error;
    auto staged_output_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
    if (const auto* error = std::get_if<OperationError>(&staged_output_result)) return *error;
    auto staged_font_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
    if (const auto* error = std::get_if<OperationError>(&staged_font_result)) return *error;
    const auto staged_source = std::get<fs::path>(std::move(staged_source_result));
    const auto staged_output = std::get<fs::path>(std::move(staged_output_result));
    const auto staged_font = std::get<fs::path>(std::move(staged_font_result));
    const auto source_stage = write_private_file_exclusive(staged_source, source_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_stage)) return *error;
    const auto source_stage_readback = verify_file_matches_bytes(staged_source, source_bytes,
                                                                 kMaximumWorkflowSourceBytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_stage_readback)) return *error;
    const auto font_stage = write_private_file_exclusive(staged_font, font_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&font_stage)) return *error;
    const auto font_stage_readback = verify_file_matches_bytes(staged_font, font_bytes,
                                                               kMaximumWorkflowFontBytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&font_stage_readback)) return *error;

    auto inspect_progress = emit_progress(progress, SearchablePdfWorkflowStage::inspect_source, 0U, 0U, 0U);
    if (const auto* error = std::get_if<OperationError>(&inspect_progress)) return *error;
    const auto source_info_result = pdfium.inspect_document(staged_source, make_request_id("inspect-source"),
                                                            cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_info_result)) return *error;
    const auto source_info = std::get<PdfiumDocumentInfo>(source_info_result);
    if (source_info.input_bytes != source_bytes.size() || source_info.page_count == 0U ||
        source_info.page_count > options.pdfium.maximum_pages ||
        source_info.page_count > workers::kPodofoSearchablePdfWorkerMaximumPages) {
        return unsupported("The source PDF page count or size is outside the local searchable-PDF worker bounds.");
    }
    if (source_info.pages.size() != source_info.page_count) {
        return unsupported("PDFium returned incomplete source page geometry.");
    }
    std::vector<SearchablePdfPageGeometry> source_geometry;
    source_geometry.reserve(source_info.pages.size());
    for (std::size_t page_index = 0U; page_index < source_info.pages.size(); ++page_index) {
        const auto& page = source_info.pages[page_index];
        if (page.page_index != page_index || !std::isfinite(page.width_points) ||
            !std::isfinite(page.height_points) || page.width_points <= 0.0 || page.height_points <= 0.0 ||
            page.width_points > kSearchablePdfMakerMaximumPageDimensionPoints ||
            page.height_points > kSearchablePdfMakerMaximumPageDimensionPoints) {
            return unsupported("The source PDF contains page geometry outside the searchable-PDF bounds.");
        }
        // PoDoFo reports rotation separately and rejects nonzero source rotation. The current
        // PDFium client reports the canonical page dimensions; the writer independently checks rotation.
        source_geometry.push_back({page.width_points, page.height_points, 0U});
    }
    auto inspect_complete = emit_progress(progress, SearchablePdfWorkflowStage::inspect_source,
                                          source_info.page_count, source_info.page_count, 100U);
    if (const auto* error = std::get_if<OperationError>(&inspect_complete)) return *error;

    if (!is_local_directory_without_following(request.tessdata_directory)) {
        return unsupported("The selected tessdata path must be an existing local directory without a symlink or reparse point.");
    }
    const auto language_result = tesseract.list_installed_languages(request.tessdata_directory,
                                                                     make_request_id("languages"), cancellation);
    if (const auto* error = std::get_if<OperationError>(&language_result)) return *error;
    const auto& availability = std::get<TesseractOcrWorkerAvailability>(language_result);
    if (!availability.tessdata_directory_available) {
        return unsupported("The selected local tessdata directory is unavailable or contains no usable models.");
    }
    for (const auto& language : tesseract_languages) {
        if (!std::binary_search(availability.installed_languages.begin(),
                                availability.installed_languages.end(), language)) {
            return unsupported("At least one selected local Tesseract model is not installed in the chosen tessdata directory.");
        }
    }

    std::vector<SearchablePdfOcrPage> ocr_pages;
    ocr_pages.reserve(source_info.page_count);
    std::size_t total_ocr_blocks = 0U;
    std::size_t total_ocr_text_bytes = 0U;
    auto recognition_begin = emit_progress(progress, SearchablePdfWorkflowStage::render_and_recognize,
                                           0U, source_info.page_count, 0U);
    if (const auto* error = std::get_if<OperationError>(&recognition_begin)) return *error;
    for (std::uint32_t page_index = 0U; page_index < source_info.page_count; ++page_index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto image_path = workspace.directory() / path_from_utf8(
            "ocr-page-" + std::to_string(page_index) + ".rgb24");
        const auto rendered = pdfium.render_page_rgb24(staged_source, page_index, request.ocr_dpi,
                                                       image_path, make_request_id("render-ocr", page_index),
                                                       cancellation);
        if (const auto* error = std::get_if<OperationError>(&rendered)) return *error;
        const auto& image = std::get<PdfiumRenderedPage>(rendered);
        if (image.page_count != source_info.page_count || image.page_index != page_index ||
            image.byte_count > options.tesseract.maximum_image_bytes ||
            static_cast<std::uint64_t>(image.width_pixels) * image.height_pixels >
                options.tesseract.maximum_pixels) {
            return unsupported("A source page cannot be rendered within the selected local OCR worker limits.");
        }
        const auto ocr_progress = [&, page_index](std::uint32_t percent) {
            const auto overall = (static_cast<std::uint64_t>(page_index) * 100U + percent) /
                                 source_info.page_count;
            const auto delivered = emit_progress(progress, SearchablePdfWorkflowStage::render_and_recognize,
                                                 page_index, source_info.page_count,
                                                 static_cast<std::uint32_t>(overall));
            if (const auto* error = std::get_if<OperationError>(&delivered)) throw std::runtime_error(error->message);
        };
        auto recognized = tesseract.recognize_rgb24_page(
            image_path, image.width_pixels, image.height_pixels, image.row_stride_bytes, request.ocr_dpi,
            request.tessdata_directory, source_geometry[page_index], tesseract_languages,
            make_request_id("ocr", page_index), ocr_progress, cancellation);
        std::error_code remove_error;
        fs::remove(image_path, remove_error);
        if (const auto* error = std::get_if<OperationError>(&recognized)) return *error;
        auto page = std::get<SearchablePdfOcrPage>(std::move(recognized));
        if (page.blocks.size() > workers::kPodofoSearchablePdfWorkerMaximumBlocksPerPage ||
            page.blocks.size() > workers::kTesseractOcrWorkerMaximumBlocks ||
            page.blocks.size() > workers::kPodofoSearchablePdfWorkerMaximumBlocks - total_ocr_blocks) {
            return unsupported("The OCR result exceeds the local PoDoFo writer's bounded text-block capacity.");
        }
        total_ocr_blocks += page.blocks.size();
        for (auto& block : page.blocks) {
            if (block.text.size() > workers::kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock ||
                block.text.size() > workers::kPodofoSearchablePdfWorkerMaximumTotalTextBytes - total_ocr_text_bytes) {
                return unsupported("The OCR result exceeds the local PoDoFo writer's bounded text capacity.");
            }
            total_ocr_text_bytes += block.text.size();
            const auto tag = bcp47_for_model(block.language_tag, language_map);
            if (!tag.has_value()) {
                return unsupported("The local OCR provider returned a language outside the explicit selection.");
            }
            block.language_tag = *tag;
        }
        ocr_pages.push_back(std::move(page));
        const auto completed = static_cast<std::size_t>(page_index) + 1U;
        const auto overall = static_cast<std::uint32_t>((completed * 100U) / source_info.page_count);
        auto page_progress = emit_progress(progress, SearchablePdfWorkflowStage::render_and_recognize,
                                           completed, source_info.page_count, overall);
        if (const auto* error = std::get_if<OperationError>(&page_progress)) return *error;
    }

    SearchablePdfMakerRequest maker_request;
    maker_request.source_pdf_bytes = source_bytes;
    maker_request.source_page_geometry = source_geometry;
    maker_request.selected_languages = bcp47_languages;
    maker_request.ocr_pages = ocr_pages;
    SearchablePdfMakerOptions maker_options;
    maker_options.maximum_output_bytes = options.maximum_output_bytes;
    maker_options.minimum_block_confidence = request.minimum_block_confidence;

    std::optional<OperationError> writer_issue;
    std::optional<OperationError> verifier_issue;
    std::vector<std::string> provider_limitations;
    const auto writer = SearchablePdfWriter{
        "podofo-1_1_3",
        [&](std::span<const std::byte> source,
            std::span<const SearchablePdfOcrPage> pages,
            const SearchablePdfMakerOptions& writer_options,
            std::stop_token writer_cancellation) -> OperationResult<std::vector<std::byte>> {
            if (writer_cancellation.stop_requested()) return cancelled();
            if (source.size() != source_bytes.size() ||
                !std::equal(source.begin(), source.end(), source_bytes.begin())) {
                writer_issue = invalid("The source snapshot changed before PoDoFo writing.");
                return *writer_issue;
            }
            PodofoSearchablePdfWorkerRequest podofo_request;
            podofo_request.input_path_utf8 = path_to_utf8(staged_source);
            podofo_request.output_path_utf8 = path_to_utf8(staged_output);
            podofo_request.font_path_utf8 = path_to_utf8(staged_font);
            podofo_request.maximum_output_bytes = writer_options.maximum_output_bytes;
            podofo_request.pages.reserve(pages.size());
            std::size_t expected_blocks = 0U;
            for (std::size_t page_index = 0U; page_index < pages.size(); ++page_index) {
                const auto& page = pages[page_index];
                PodofoSearchablePdfPage worker_page;
                worker_page.page_index = static_cast<std::uint32_t>(page_index);
                worker_page.display_width_points = source_geometry[page_index].display_width_points;
                worker_page.display_height_points = source_geometry[page_index].display_height_points;
                worker_page.rotation_degrees = source_geometry[page_index].rotation_degrees;
                worker_page.state = page.state == SearchablePdfOcrPageState::no_text
                                        ? PodofoSearchablePdfPageState::no_text
                                        : PodofoSearchablePdfPageState::complete;
                worker_page.blocks.reserve(page.blocks.size());
                for (const auto& block : page.blocks) {
                    worker_page.blocks.push_back({block.block_id, block.text, block.x_points, block.y_points,
                                                  block.width_points, block.height_points,
                                                  block.reading_order, block.confidence, block.language_tag});
                    ++expected_blocks;
                }
                podofo_request.pages.push_back(std::move(worker_page));
            }
            const auto worker_progress = [&](const workers::PodofoSearchablePdfWorkerProgress& item) {
                const auto percent = item.total_pages == 0U ? 0U : static_cast<std::uint32_t>(
                    (static_cast<std::uint64_t>(item.completed_pages) * 100U) / item.total_pages);
                const auto delivered = emit_progress(progress, SearchablePdfWorkflowStage::write_text_layer,
                                                     item.completed_pages, item.total_pages, percent);
                if (const auto* error = std::get_if<OperationError>(&delivered)) {
                    throw std::runtime_error(error->message);
                }
            };
            auto written = podofo.add_invisible_text(podofo_request, writer_request_id(pages.size()),
                                                     worker_progress, writer_cancellation);
            if (const auto* error = std::get_if<OperationError>(&written)) {
                writer_issue = *error;
                return *error;
            }
            const auto& worker_result = std::get<workers::PodofoSearchablePdfWorkerResult>(written);
            if (worker_result.source_bytes != source_bytes.size() || worker_result.page_count != pages.size() ||
                worker_result.text_block_count != expected_blocks || worker_result.output_bytes == 0U ||
                worker_result.output_bytes > writer_options.maximum_output_bytes ||
                worker_result.visual_preservation_independently_verified ||
                !worker_result.original_page_content_retained || !worker_result.text_is_invisible) {
                writer_issue = unsupported("The PoDoFo worker returned incomplete bounded output metadata.");
                return *writer_issue;
            }
            provider_limitations = worker_result.limitations;
            const auto persisted = read_bounded_regular_file(staged_output, writer_options.maximum_output_bytes,
                                                             writer_cancellation);
            if (const auto* error = std::get_if<OperationError>(&persisted)) {
                writer_issue = *error;
                return *error;
            }
            auto output = std::get<std::vector<std::byte>>(persisted);
            if (output.size() != worker_result.output_bytes || output.size() < 8U ||
                std::to_integer<char>(output[0U]) != '%' || std::to_integer<char>(output[1U]) != 'P' ||
                std::to_integer<char>(output[2U]) != 'D' || std::to_integer<char>(output[3U]) != 'F' ||
                std::to_integer<char>(output[4U]) != '-') {
                writer_issue = io_error("The persisted PoDoFo PDF did not match its bounded worker metadata.");
                return *writer_issue;
            }
            return output;
        }};

    const auto verifier = SearchablePdfOutputVerifier{
        "pdfium-searchable-verify-v1",
        [&](std::span<const std::byte> source, std::span<const std::byte> output,
            std::span<const SearchablePdfPageGeometry> expected_geometry,
            std::span<const SearchablePdfOcrPage> expected_pages,
            std::stop_token verifier_cancellation) -> OperationResult<SearchablePdfVerificationEvidence> {
            if (verifier_cancellation.stop_requested()) return cancelled();
            const auto exact_source = verify_file_matches_bytes(staged_source, source,
                                                               kMaximumWorkflowSourceBytes,
                                                               verifier_cancellation);
            if (const auto* error = std::get_if<OperationError>(&exact_source)) {
                verifier_issue = *error;
                return *error;
            }
            const auto exact_output = verify_file_matches_bytes(staged_output, output,
                                                                options.maximum_output_bytes,
                                                                verifier_cancellation);
            if (const auto* error = std::get_if<OperationError>(&exact_output)) {
                verifier_issue = *error;
                return *error;
            }
            const auto source_hash = sha256_hex(source);
            if (const auto* error = std::get_if<OperationError>(&source_hash)) {
                verifier_issue = *error;
                return *error;
            }
            const auto output_hash = sha256_hex(output);
            if (const auto* error = std::get_if<OperationError>(&output_hash)) {
                verifier_issue = *error;
                return *error;
            }
            const auto source_info_verify = pdfium.inspect_document(staged_source,
                                                                     make_request_id("verify-source"),
                                                                     verifier_cancellation);
            if (const auto* error = std::get_if<OperationError>(&source_info_verify)) {
                verifier_issue = *error;
                return *error;
            }
            const auto output_info_verify = pdfium.inspect_document(staged_output,
                                                                     make_request_id("verify-output"),
                                                                     verifier_cancellation);
            if (const auto* error = std::get_if<OperationError>(&output_info_verify)) {
                verifier_issue = *error;
                return *error;
            }
            const auto& verified_source = std::get<PdfiumDocumentInfo>(source_info_verify);
            const auto& verified_output = std::get<PdfiumDocumentInfo>(output_info_verify);
            if (verified_source.input_bytes != source.size() || verified_output.input_bytes != output.size() ||
                verified_source.page_count != expected_geometry.size() ||
                verified_output.page_count != expected_geometry.size() ||
                verified_source.pages.size() != expected_geometry.size() ||
                verified_output.pages.size() != expected_geometry.size() || expected_pages.size() != expected_geometry.size()) {
                verifier_issue = unsupported("PDFium could not independently confirm the source and output page structures.");
                return *verifier_issue;
            }

            SearchablePdfVerificationEvidence evidence;
            evidence.verifier_id = "pdfium-searchable-verify-v1";
            evidence.independent_of_writer = true;
            evidence.source_sha256_hex = std::get<std::string>(source_hash);
            evidence.output_sha256_hex = std::get<std::string>(output_hash);
            evidence.source_pdf_structurally_valid = true;
            evidence.output_pdf_structurally_valid = true;
            evidence.searchable_layer_structure_valid = true;
            evidence.same_visual_rendering_method_and_settings = true;
            evidence.source_page_count = verified_source.page_count;
            evidence.output_page_count = verified_output.page_count;
            evidence.source_page_geometry.reserve(expected_geometry.size());
            evidence.output_page_geometry.reserve(expected_geometry.size());
            evidence.source_visual_sha256_by_page.reserve(expected_geometry.size());
            evidence.output_visual_sha256_by_page.reserve(expected_geometry.size());
            evidence.searchable_block_ids_by_page.reserve(expected_geometry.size());
            const auto verify_begin = emit_progress(progress, SearchablePdfWorkflowStage::verify_output,
                                                    0U, expected_geometry.size(), 0U);
            if (const auto* error = std::get_if<OperationError>(&verify_begin)) {
                verifier_issue = *error;
                return *error;
            }
            for (std::size_t page_index = 0U; page_index < expected_geometry.size(); ++page_index) {
                if (verifier_cancellation.stop_requested()) {
                    verifier_issue = cancelled();
                    return *verifier_issue;
                }
                const auto& source_page = verified_source.pages[page_index];
                const auto& output_page = verified_output.pages[page_index];
                const SearchablePdfPageGeometry source_page_geometry{
                    source_page.width_points, source_page.height_points, expected_geometry[page_index].rotation_degrees};
                const SearchablePdfPageGeometry output_page_geometry{
                    output_page.width_points, output_page.height_points, expected_geometry[page_index].rotation_degrees};
                if (!same_geometry(source_page_geometry, expected_geometry[page_index]) ||
                    !same_geometry(output_page_geometry, expected_geometry[page_index])) {
                    verifier_issue = unsupported("The verified output changed source page geometry.");
                    return *verifier_issue;
                }
                evidence.source_page_geometry.push_back(source_page_geometry);
                evidence.output_page_geometry.push_back(output_page_geometry);

                const auto source_text_result = pdfium.extract_page_text(
                    staged_source, static_cast<std::uint32_t>(page_index), make_request_id("text-source", page_index),
                    verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&source_text_result)) {
                    verifier_issue = *error;
                    return *error;
                }
                const auto output_text_result = pdfium.extract_page_text(
                    staged_output, static_cast<std::uint32_t>(page_index), make_request_id("text-output", page_index),
                    verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&output_text_result)) {
                    verifier_issue = *error;
                    return *error;
                }
                const auto& source_text = std::get<workers::PdfiumPageText>(source_text_result);
                const auto& output_text = std::get<workers::PdfiumPageText>(output_text_result);
                if (source_text.page_index != page_index || output_text.page_index != page_index ||
                    source_text.page_count != expected_geometry.size() || output_text.page_count != expected_geometry.size() ||
                    source_text.input_bytes != source.size() || output_text.input_bytes != output.size() ||
                    source_text.truncated || output_text.truncated ||
                    !output_text.text_utf8.starts_with(source_text.text_utf8)) {
                    verifier_issue = unsupported("PDFium could not prove that original text and the OCR layer were preserved.");
                    return *verifier_issue;
                }
                std::vector<std::string> verified_block_ids;
                const auto& expected_page = expected_pages[page_index];
                std::size_t text_cursor = source_text.text_utf8.size();
                for (const auto& block : expected_page.blocks) {
                    const auto position = output_text.text_utf8.find(block.text, text_cursor);
                    if (position == std::string::npos) {
                        verifier_issue = unsupported("PDFium could not independently extract every OCR block in reading order.");
                        return *verifier_issue;
                    }
                    text_cursor = position + block.text.size();
                    verified_block_ids.push_back(block.block_id);
                }
                if (expected_page.state == SearchablePdfOcrPageState::no_text &&
                    output_text.text_utf8 != source_text.text_utf8) {
                    verifier_issue = unsupported("A page marked as containing no OCR text gained unexpected searchable text.");
                    return *verifier_issue;
                }
                evidence.searchable_block_ids_by_page.push_back(std::move(verified_block_ids));

                const auto source_render_path = workspace.directory() / path_from_utf8(
                    "verify-source-" + std::to_string(page_index) + ".rgb24");
                const auto output_render_path = workspace.directory() / path_from_utf8(
                    "verify-output-" + std::to_string(page_index) + ".rgb24");
                const auto source_render_result = pdfium.render_page_rgb24(
                    staged_source, static_cast<std::uint32_t>(page_index), options.visual_verification_dpi,
                    source_render_path, make_request_id("render-source", page_index), verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&source_render_result)) {
                    verifier_issue = *error;
                    return *error;
                }
                const auto output_render_result = pdfium.render_page_rgb24(
                    staged_output, static_cast<std::uint32_t>(page_index), options.visual_verification_dpi,
                    output_render_path, make_request_id("render-output", page_index), verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&output_render_result)) {
                    verifier_issue = *error;
                    return *error;
                }
                const auto& source_render = std::get<PdfiumRenderedPage>(source_render_result);
                const auto& output_render = std::get<PdfiumRenderedPage>(output_render_result);
                if (source_render.page_index != page_index || output_render.page_index != page_index ||
                    source_render.page_count != expected_geometry.size() ||
                    output_render.page_count != expected_geometry.size() ||
                    source_render.width_pixels != output_render.width_pixels ||
                    source_render.height_pixels != output_render.height_pixels ||
                    source_render.row_stride_bytes != output_render.row_stride_bytes ||
                    source_render.byte_count != output_render.byte_count ||
                    source_render.dpi != output_render.dpi || source_render.dpi != options.visual_verification_dpi) {
                    verifier_issue = unsupported("PDFium rendered source and output with different page geometry or settings.");
                    return *verifier_issue;
                }
                const auto source_visual_hash = sha256_file(source_render_path, source_render.byte_count,
                                                            options.pdfium.maximum_render_pixels * 3U,
                                                            verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&source_visual_hash)) {
                    verifier_issue = *error;
                    return *error;
                }
                const auto output_visual_hash = sha256_file(output_render_path, output_render.byte_count,
                                                            options.pdfium.maximum_render_pixels * 3U,
                                                            verifier_cancellation);
                if (const auto* error = std::get_if<OperationError>(&output_visual_hash)) {
                    verifier_issue = *error;
                    return *error;
                }
                evidence.source_visual_sha256_by_page.push_back(std::get<std::string>(source_visual_hash));
                evidence.output_visual_sha256_by_page.push_back(std::get<std::string>(output_visual_hash));
                std::error_code cleanup_error;
                fs::remove(source_render_path, cleanup_error);
                cleanup_error.clear();
                fs::remove(output_render_path, cleanup_error);
                const auto completed = page_index + 1U;
                const auto page_progress = emit_progress(progress, SearchablePdfWorkflowStage::verify_output,
                                                         completed, expected_geometry.size(),
                                                         static_cast<std::uint32_t>(
                                                             completed * 100U / expected_geometry.size()));
                if (const auto* error = std::get_if<OperationError>(&page_progress)) {
                    verifier_issue = *error;
                    return *error;
                }
            }
            return evidence;
        }};

    auto maker_result = make_searchable_pdf(maker_request, writer, verifier, maker_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&maker_result)) {
        if (writer_issue.has_value()) return *writer_issue;
        if (verifier_issue.has_value()) return *verifier_issue;
        return *error;
    }
    if (cancellation.stop_requested()) return cancelled();
    auto attested = std::get<SearchablePdfMakerReport>(std::move(maker_result));
    if (attested.searchable_pdf_bytes.empty() || attested.searchable_pdf_bytes.size() > options.maximum_output_bytes) {
        return unsupported("The verified PDF is outside the configured publication size bound.");
    }
    const auto staged_readback = verify_file_matches_bytes(staged_output, attested.searchable_pdf_bytes,
                                                           options.maximum_output_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&staged_readback)) return *error;
    const auto attested_output_hash = sha256_hex(attested.searchable_pdf_bytes);
    if (const auto* error = std::get_if<OperationError>(&attested_output_hash)) return *error;
    if (std::get<std::string>(attested_output_hash) != attested.output_sha256_hex) {
        return unsupported("The verified output digest did not match the exact staged PDF bytes.");
    }
    auto publish_progress = emit_progress(progress, SearchablePdfWorkflowStage::publish_output, 0U, 1U, 0U);
    if (const auto* error = std::get_if<OperationError>(&publish_progress)) return *error;
    const auto published = publish_new_output(output_path, attested.searchable_pdf_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&published)) return *error;

    SearchablePdfWorkflowReport report;
    report.output_pdf_path = output_path;
    report.source_sha256_hex = attested.source_sha256_hex;
    report.output_sha256_hex = std::get<std::string>(attested_output_hash);
    report.source_bytes = attested.source_bytes;
    report.output_bytes = attested.output_bytes;
    report.page_count = attested.page_count;
    report.text_block_count = attested.text_block_count;
    report.no_text_page_count = attested.no_text_page_count;
    report.minimum_block_confidence = attested.minimum_confidence;
    report.mean_block_confidence = attested.mean_confidence;
    report.selected_tesseract_languages = std::move(tesseract_languages);
    report.provider_limitations = std::move(provider_limitations);
    report.output_structure_verified = true;
    report.searchable_text_verified = attested.searchable_layer_verified;
    report.page_geometry_preserved = true;
    report.page_visuals_preserved = attested.original_visual_content_preserved;
    report.final_persisted_bytes_match_attested_bytes = true;
    if (progress) {
        try {
            progress({SearchablePdfWorkflowStage::complete, report.page_count, report.page_count, 100U});
        } catch (...) {
            // Publication and byte-for-byte read-back have completed; a presentation callback
            // cannot invalidate the completed artifact.
        }
    }
    return report;
}

} // namespace nudglet::diagnostics
