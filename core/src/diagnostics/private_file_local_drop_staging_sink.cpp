// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/private_file_local_drop_staging_sink.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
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
#include <aclapi.h>
#include <winternl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] OperationErrorCode system_error_code(int value) noexcept {
#if defined(_WIN32)
    if (value == ERROR_ACCESS_DENIED || value == ERROR_PRIVILEGE_NOT_HELD) return OperationErrorCode::permission_denied;
    if (value == ERROR_FILE_EXISTS || value == ERROR_ALREADY_EXISTS) return OperationErrorCode::invalid_input;
#else
    if (value == EACCES || value == EPERM) return OperationErrorCode::permission_denied;
    if (value == EEXIST) return OperationErrorCode::invalid_input;
    if (value == ELOOP || value == ENOTDIR) return OperationErrorCode::invalid_input;
#endif
    return OperationErrorCode::io_error;
}

[[nodiscard]] bool has_parent_component(const std::filesystem::path& path) {
    return std::any_of(path.begin(), path.end(), [](const auto& component) { return component == ".."; });
}

[[nodiscard]] bool valid_payload_kind(LocalDropManifest::PayloadKind kind) noexcept {
    switch (kind) {
    case LocalDropManifest::PayloadKind::file:
    case LocalDropManifest::PayloadKind::text:
    case LocalDropManifest::PayloadKind::link:
    case LocalDropManifest::PayloadKind::image:
    case LocalDropManifest::PayloadKind::operation_result:
        return true;
    }
    return false;
}

[[nodiscard]] std::string safe_basename(std::string_view input) {
    const auto separator = input.find_last_of("/\\");
    if (separator != std::string_view::npos) input.remove_prefix(separator + 1U);

    std::string output;
    output.reserve(std::min<std::size_t>(input.size(), 180U));
    for (const unsigned char byte : input) {
        if (output.size() >= 180U) break;
        const bool portable = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-' ||
                              byte == ' ' || byte == '(' || byte == ')' || byte == '[' || byte == ']';
        output.push_back(portable ? static_cast<char>(byte) : '_');
    }
    while (!output.empty() && (output.back() == ' ' || output.back() == '.')) output.pop_back();
    if (output.empty() || output == "." || output == "..") output = "received-file";

    const auto dot = output.find('.');
    std::string stem = output.substr(0U, dot);
    std::transform(stem.begin(), stem.end(), stem.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    const bool reserved = stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" ||
                          (stem.size() == 4U && (stem.starts_with("COM") || stem.starts_with("LPT")) &&
                           stem[3] >= '1' && stem[3] <= '9');
    if (reserved) output.insert(output.begin(), '_');
    return output;
}

[[nodiscard]] std::string random_stage_name() {
    std::array<unsigned char, 16> bytes{};
    if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) return {};
    constexpr char digits[] = "0123456789abcdef";
    std::string name = ".nudglet-drop-";
    name.reserve(13U + bytes.size() * 2U + 5U);
    for (const auto byte : bytes) {
        name.push_back(digits[(byte >> 4U) & 0x0fU]);
        name.push_back(digits[byte & 0x0fU]);
    }
    name += ".part";
    OPENSSL_cleanse(bytes.data(), bytes.size());
    return name;
}

[[nodiscard]] bool initialize_digest(EVP_MD_CTX* context) noexcept {
    return context != nullptr && EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
}

#if defined(_WIN32)

struct UniqueHandle {
    HANDLE value{INVALID_HANDLE_VALUE};
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE handle) : value(handle) {}
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
    UniqueHandle(UniqueHandle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    ~UniqueHandle() { reset(); }
    void reset(HANDLE replacement = INVALID_HANDLE_VALUE) noexcept {
        if (value != INVALID_HANDLE_VALUE) (void)CloseHandle(value);
        value = replacement;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return value != INVALID_HANDLE_VALUE; }
};

[[nodiscard]] bool is_directory_handle(HANDLE handle) noexcept {
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
           (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U &&
           (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U;
}

[[nodiscard]] OperationResult<UniqueHandle> open_safe_directory(const std::filesystem::path& path) {
    const auto root_name = path.root_name().native();
    const bool drive_root = root_name.size() == 2U && root_name[1] == L':' &&
                            ((root_name[0] >= L'a' && root_name[0] <= L'z') ||
                             (root_name[0] >= L'A' && root_name[0] <= L'Z'));
    const bool extended_drive_root = root_name.size() == 6U && root_name.starts_with(L"\\\\?\\") &&
                                     root_name[5] == L':' &&
                                     ((root_name[4] >= L'a' && root_name[4] <= L'z') ||
                                      (root_name[4] >= L'A' && root_name[4] <= L'Z'));
    if (!path.is_absolute() || (!drive_root && !extended_drive_root) || has_parent_component(path)) {
        return error(OperationErrorCode::invalid_input,
                     "The destination must be an absolute local drive path without UNC or device prefixes.");
    }
    auto current_path = path.root_path();
    UniqueHandle current(CreateFileW(current_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!current || !is_directory_handle(current.value)) {
        const DWORD native_error = current ? ERROR_INVALID_NAME : GetLastError();
        return error(system_error_code(static_cast<int>(native_error)),
                     "The destination path contains an unsafe or inaccessible drive root.");
    }
    for (const auto& component : path.relative_path()) {
        const auto text = component.native();
        if (text.empty() || text == L".") continue;
        if (text == L".." || text.find_first_of(L"\\/:") != std::wstring::npos) {
            return error(OperationErrorCode::invalid_input, "The destination path contains an unsafe component.");
        }
        current_path /= component;
        UniqueHandle child(CreateFileW(current_path.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!child || !is_directory_handle(child.value)) {
            const DWORD native_error = child ? ERROR_REPARSE_TAG_INVALID : GetLastError();
            return error(system_error_code(static_cast<int>(native_error)),
                         "The destination path must contain only existing real directories.");
        }
        current = std::move(child);
    }
    return std::move(current);
}

struct PrivateCreationSecurity {
    alignas(8) std::array<unsigned char, SECURITY_MAX_SID_SIZE> sid{};
    alignas(8) std::array<unsigned char, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{};

    [[nodiscard]] bool initialize() noexcept {
        HANDLE raw_token{};
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token) == 0) return false;
        UniqueHandle token(raw_token);
        alignas(8) std::array<unsigned char, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user_storage{};
        DWORD user_bytes{};
        if (GetTokenInformation(token.value, TokenUser, user_storage.data(),
                                static_cast<DWORD>(user_storage.size()), &user_bytes) == 0) {
            return false;
        }
        const auto* user = reinterpret_cast<const TOKEN_USER*>(user_storage.data());
        DWORD sid_bytes = static_cast<DWORD>(sid.size());
        if (CopySid(sid_bytes, sid.data(), user->User.Sid) == 0) return false;
        if (InitializeAcl(reinterpret_cast<PACL>(acl.data()), static_cast<DWORD>(acl.size()), ACL_REVISION) == 0 ||
            AddAccessAllowedAce(reinterpret_cast<PACL>(acl.data()), ACL_REVISION, FILE_ALL_ACCESS,
                                reinterpret_cast<PSID>(sid.data())) == 0 ||
            InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) == 0 ||
            SetSecurityDescriptorDacl(&descriptor, TRUE, reinterpret_cast<PACL>(acl.data()), FALSE) == 0 ||
            SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED) == 0) {
            return false;
        }
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = &descriptor;
        attributes.bInheritHandle = FALSE;
        return true;
    }
};

[[nodiscard]] OperationErrorCode windows_error_code(DWORD code) noexcept {
    return system_error_code(static_cast<int>(code));
}

// SetFileInformationByHandle(FileRenameInfo) rejects a non-NULL RootDirectory on current
// Windows, so resolve the native rename entry point directly and keep the target anchored to
// the retained directory handle instead of falling back to a racy full path.
[[nodiscard]] bool rename_by_handle(HANDLE file, HANDLE directory, std::wstring_view name,
                                   DWORD& native_error) noexcept {
    using NtSetInformationFileFunction = LONG(NTAPI*)(HANDLE, IO_STATUS_BLOCK*, void*, ULONG, ULONG);
    using RtlNtStatusToDosErrorFunction = ULONG(WINAPI*)(LONG);
    constexpr ULONG file_rename_information = 10UL;

    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto set_information =
        ntdll == nullptr ? nullptr
                         : reinterpret_cast<NtSetInformationFileFunction>(
                               reinterpret_cast<void*>(GetProcAddress(ntdll, "NtSetInformationFile")));
    if (set_information == nullptr) {
        native_error = ERROR_CALL_NOT_IMPLEMENTED;
        return false;
    }
    const std::size_t name_bytes = name.size() * sizeof(wchar_t);
    const std::size_t storage_size = offsetof(FILE_RENAME_INFO, FileName) + name_bytes;
    std::vector<std::byte> storage(storage_size);
    auto* rename_info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    std::memset(rename_info, 0, storage_size);
    rename_info->ReplaceIfExists = FALSE;
    rename_info->RootDirectory = directory;
    rename_info->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(rename_info->FileName, name.data(), name_bytes);

    IO_STATUS_BLOCK status{};
    const LONG result = set_information(file, &status, rename_info, static_cast<ULONG>(storage_size),
                                        file_rename_information);
    if (result >= 0) return true;
    const auto status_to_error =
        reinterpret_cast<RtlNtStatusToDosErrorFunction>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlNtStatusToDosError")));
    native_error = status_to_error != nullptr ? status_to_error(result) : ERROR_GEN_FAILURE;
    return false;
}

#else

struct UniqueFd {
    int value{-1};
    UniqueFd() = default;
    explicit UniqueFd(int descriptor) : value(descriptor) {}
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            value = std::exchange(other.value, -1);
        }
        return *this;
    }
    ~UniqueFd() { reset(); }
    void reset(int replacement = -1) noexcept {
        if (value >= 0) (void)::close(value);
        value = replacement;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return value >= 0; }
};

[[nodiscard]] int directory_open_flags() noexcept {
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    return flags;
}

[[nodiscard]] OperationResult<UniqueFd> open_safe_directory(const std::filesystem::path& path) {
    if (!path.is_absolute() || has_parent_component(path)) {
        return error(OperationErrorCode::invalid_input, "The destination directory must be absolute.");
    }
    UniqueFd current(::open("/", directory_open_flags()));
    if (!current) {
        return error(system_error_code(errno), "The filesystem root could not be opened safely.");
    }
    auto normalized = path.lexically_normal();
    for (const auto& component : normalized.relative_path()) {
        const auto text = component.native();
        if (text.empty() || text == ".") continue;
        if (text == ".." || text.find('/') != std::string::npos) {
            return error(OperationErrorCode::invalid_input, "The destination path contains an unsafe component.");
        }
        const int next = ::openat(current.value, text.c_str(), directory_open_flags());
        if (next < 0) {
            return error(system_error_code(errno), "The destination path must contain only real directories.");
        }
        struct stat status {};
        if (::fstat(next, &status) != 0 || !S_ISDIR(status.st_mode)) {
            (void)::close(next);
            return error(OperationErrorCode::invalid_input, "The destination path contains a non-directory component.");
        }
        current.reset(next);
    }
    return std::move(current);
}

#endif

} // namespace

struct PrivateFileLocalDropStagingSink::Impl {
    enum class State { idle, receiving, committed, discarded, failed };

    mutable std::mutex mutex;
    std::atomic<bool> cancellation_requested{false};
    std::filesystem::path directory_path;
    std::filesystem::path final_path;
    std::uint64_t maximum_payload_bytes{};
    std::uint64_t expected_bytes{};
    std::uint64_t bytes_written{};
    LocalDropManifest manifest;
    std::string stage_name;
    std::string final_name;
    bool stage_entry_owned{};
    EVP_MD_CTX* digest{EVP_MD_CTX_new()};
    State state{State::idle};
    std::optional<std::filesystem::path> published_path;
#if defined(_WIN32)
    UniqueHandle directory_handle;
    UniqueHandle stage_handle;
#else
    UniqueFd directory_fd;
    UniqueFd stage_fd;
#endif

    ~Impl() {
        std::lock_guard lock(mutex);
        cleanup_stage_locked();
        if (digest != nullptr) EVP_MD_CTX_free(digest);
    }

    void cleanup_stage_locked() noexcept {
#if defined(_WIN32)
        if (stage_handle) {
            if (state != State::committed) {
                FILE_DISPOSITION_INFO disposition{};
                disposition.DeleteFile = TRUE;
                (void)SetFileInformationByHandle(stage_handle.value, FileDispositionInfo, &disposition,
                                                 sizeof(disposition));
            }
            stage_handle.reset();
        }
#else
        if (directory_fd && stage_entry_owned && !stage_name.empty())
            (void)::unlinkat(directory_fd.value, stage_name.c_str(), 0);
        stage_entry_owned = false;
        stage_fd.reset();
#endif
        stage_name.clear();
    }

    void fail_locked() noexcept {
        cleanup_stage_locked();
        if (state != State::committed) state = State::failed;
    }

    [[nodiscard]] bool cancelled() const noexcept {
        return cancellation_requested.load(std::memory_order_acquire);
    }
};

PrivateFileLocalDropStagingSink::PrivateFileLocalDropStagingSink(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

PrivateFileLocalDropStagingSink::PrivateFileLocalDropStagingSink(PrivateFileLocalDropStagingSink&&) noexcept = default;
PrivateFileLocalDropStagingSink& PrivateFileLocalDropStagingSink::operator=(PrivateFileLocalDropStagingSink&&) noexcept = default;
PrivateFileLocalDropStagingSink::~PrivateFileLocalDropStagingSink() = default;

OperationResult<std::unique_ptr<PrivateFileLocalDropStagingSink>> PrivateFileLocalDropStagingSink::create(
    std::filesystem::path destination_directory, std::uint64_t maximum_payload_bytes) {
    if (maximum_payload_bytes > kLocalDropMaximumTransferBytes) {
        return error(OperationErrorCode::invalid_input, "The staging size limit exceeds the local transfer limit.");
    }
    try {
        if (has_parent_component(destination_directory)) {
            return error(OperationErrorCode::invalid_input,
                         "The destination path must not contain parent-directory components.");
        }
        destination_directory = destination_directory.lexically_normal();
        auto opened = open_safe_directory(destination_directory);
        if (std::holds_alternative<OperationError>(opened)) return std::get<OperationError>(std::move(opened));

        auto impl = std::make_unique<Impl>();
        impl->directory_path = std::move(destination_directory);
        impl->maximum_payload_bytes = maximum_payload_bytes;
#if defined(_WIN32)
        impl->directory_handle = std::get<UniqueHandle>(std::move(opened));
#else
        impl->directory_fd = std::get<UniqueFd>(std::move(opened));
#endif
        if (impl->digest == nullptr) {
            return error(OperationErrorCode::internal_error, "The SHA-256 staging context could not be allocated.");
        }
        return std::unique_ptr<PrivateFileLocalDropStagingSink>(
            new PrivateFileLocalDropStagingSink(std::move(impl)));
    } catch (const std::bad_alloc&) {
        return error(OperationErrorCode::internal_error, "The private staging receiver could not be allocated.");
    } catch (const std::filesystem::filesystem_error&) {
        return error(OperationErrorCode::invalid_input, "The destination directory could not be normalized safely.");
    }
}

OperationResult<bool> PrivateFileLocalDropStagingSink::begin(const LocalDropManifest& manifest) {
    if (!impl_) return error(OperationErrorCode::internal_error, "The staging receiver is not available.");
    std::lock_guard lock(impl_->mutex);
    if (impl_->state != Impl::State::idle) {
        return error(OperationErrorCode::invalid_input, "A staging receiver can accept exactly one transfer.");
    }
    if (impl_->cancelled()) {
        impl_->state = Impl::State::discarded;
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    if (!valid_payload_kind(manifest.payload_kind) || manifest.display_name.empty() ||
        manifest.display_name.size() > 255U || manifest.total_bytes > impl_->maximum_payload_bytes ||
        manifest.total_bytes > kLocalDropMaximumTransferBytes) {
        return error(OperationErrorCode::invalid_input, "The transfer manifest exceeds the private staging limits.");
    }
    if (!initialize_digest(impl_->digest)) {
        impl_->fail_locked();
        return error(OperationErrorCode::internal_error, "The staging SHA-256 digest could not be initialized.");
    }

    impl_->expected_bytes = manifest.total_bytes;
    impl_->bytes_written = 0U;
    impl_->manifest = manifest;
    impl_->final_name = safe_basename(manifest.display_name);
    impl_->final_path = impl_->directory_path / std::filesystem::path(impl_->final_name);

    bool stage_created = false;
    for (std::size_t attempt = 0U; attempt < 32U && !stage_created; ++attempt) {
        if (impl_->cancelled()) {
            impl_->fail_locked();
            return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
        }
        impl_->stage_name = random_stage_name();
        if (impl_->stage_name.empty()) {
            impl_->fail_locked();
            return error(OperationErrorCode::internal_error, "A randomized staging name could not be generated.");
        }
#if defined(_WIN32)
        PrivateCreationSecurity security;
        if (!security.initialize()) {
            impl_->stage_name.clear();
            impl_->fail_locked();
            return error(OperationErrorCode::permission_denied, "The owner-only staging access rule could not be created.");
        }
        const auto stage_path = impl_->directory_path / std::filesystem::path(impl_->stage_name);
        impl_->stage_handle = UniqueHandle(CreateFileW(stage_path.c_str(), GENERIC_WRITE | DELETE, 0U,
                                                       &security.attributes, CREATE_NEW,
                                                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT |
                                                           FILE_FLAG_WRITE_THROUGH,
                                                       nullptr));
        if (impl_->stage_handle) {
            FILE_ATTRIBUTE_TAG_INFO attributes{};
            if (GetFileInformationByHandleEx(impl_->stage_handle.value, FileAttributeTagInfo, &attributes,
                                              sizeof(attributes)) == 0 ||
                (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
                impl_->fail_locked();
                return error(OperationErrorCode::permission_denied, "The staging entry is not a private regular file.");
            }
            stage_created = true;
        } else if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) {
            const auto code = windows_error_code(GetLastError());
            impl_->stage_name.clear();
            impl_->fail_locked();
            return error(code, "A private staging file could not be created.");
        }
#else
        int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        const int descriptor = ::openat(impl_->directory_fd.value, impl_->stage_name.c_str(), flags,
                                        S_IRUSR | S_IWUSR);
        if (descriptor >= 0) {
            impl_->stage_fd = UniqueFd(descriptor);
            impl_->stage_entry_owned = true;
            if (::fchmod(impl_->stage_fd.value, S_IRUSR | S_IWUSR) != 0) {
                const auto code = system_error_code(errno);
                impl_->fail_locked();
                return error(code, "The staging file could not be restricted to its owner.");
            }
            struct stat status {};
            if (::fstat(impl_->stage_fd.value, &status) != 0 || !S_ISREG(status.st_mode)) {
                impl_->fail_locked();
                return error(OperationErrorCode::permission_denied, "The staging entry is not a regular file.");
            }
            stage_created = true;
        } else if (errno != EEXIST) {
            const auto code = system_error_code(errno);
            impl_->stage_name.clear();
            impl_->fail_locked();
            return error(code, "A private staging file could not be created.");
        }
#endif
    }
    if (!stage_created) {
        impl_->fail_locked();
        return error(OperationErrorCode::io_error, "A unique private staging file could not be reserved.");
    }
    impl_->state = Impl::State::receiving;
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    return true;
}

OperationResult<bool> PrivateFileLocalDropStagingSink::append(std::span<const std::uint8_t> bytes) {
    if (!impl_) return error(OperationErrorCode::internal_error, "The staging receiver is not available.");
    std::lock_guard lock(impl_->mutex);
    if (impl_->state != Impl::State::receiving) {
        return error(OperationErrorCode::invalid_input, "No active private staging transfer can accept bytes.");
    }
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    if (bytes.size() > impl_->expected_bytes - impl_->bytes_written) {
        impl_->fail_locked();
        return error(OperationErrorCode::invalid_input, "The received bytes exceed the manifest size.");
    }
    if (bytes.empty()) return true;
    if (EVP_DigestUpdate(impl_->digest, bytes.data(), bytes.size()) != 1) {
        impl_->fail_locked();
        return error(OperationErrorCode::internal_error, "The staging SHA-256 digest could not be updated.");
    }

    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (impl_->cancelled()) {
            impl_->fail_locked();
            return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
        }
#if defined(_WIN32)
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset,
                                                                      static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written = 0U;
        if (!WriteFile(impl_->stage_handle.value, bytes.data() + offset, request, &written, nullptr) || written == 0U) {
            const auto code = windows_error_code(GetLastError());
            impl_->fail_locked();
            return error(code, "The private staging file could not be written completely.");
        }
        offset += static_cast<std::size_t>(written);
#else
        const auto written = ::write(impl_->stage_fd.value, bytes.data() + offset, bytes.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            const auto code = system_error_code(errno);
            impl_->fail_locked();
            return error(code, "The private staging file could not be written completely.");
        }
        if (written == 0) {
            impl_->fail_locked();
            return error(OperationErrorCode::io_error, "The private staging file stopped accepting bytes.");
        }
        offset += static_cast<std::size_t>(written);
#endif
    }
    impl_->bytes_written += bytes.size();
    return true;
}

OperationResult<bool> PrivateFileLocalDropStagingSink::commit() {
    if (!impl_) return error(OperationErrorCode::internal_error, "The staging receiver is not available.");
    std::lock_guard lock(impl_->mutex);
    if (impl_->state != Impl::State::receiving) {
        return error(OperationErrorCode::invalid_input, "No active private staging transfer can be committed.");
    }
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    if (impl_->bytes_written != impl_->expected_bytes) {
        impl_->fail_locked();
        return error(OperationErrorCode::invalid_input, "The received size does not match the manifest.");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    if (EVP_DigestFinal_ex(impl_->digest, digest.data(), &digest_size) != 1 || digest_size != 32U) {
        OPENSSL_cleanse(digest.data(), digest.size());
        impl_->fail_locked();
        return error(OperationErrorCode::internal_error, "The staging SHA-256 digest could not be finalized.");
    }
    const bool digest_matches = CRYPTO_memcmp(digest.data(), impl_->manifest.sha256.data(), 32U) == 0;
    OPENSSL_cleanse(digest.data(), digest.size());
    if (!digest_matches) {
        impl_->fail_locked();
        return error(OperationErrorCode::invalid_input, "The received SHA-256 does not match the manifest.");
    }
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }

#if defined(_WIN32)
    if (FlushFileBuffers(impl_->stage_handle.value) == 0) {
        const auto code = windows_error_code(GetLastError());
        impl_->fail_locked();
        return error(code, "The private staging file could not be flushed before publication.");
    }
    const auto final_native = std::filesystem::path(impl_->final_name).native();
    if (final_native.size() > (std::numeric_limits<DWORD>::max() / sizeof(wchar_t))) {
        impl_->fail_locked();
        return error(OperationErrorCode::invalid_input, "The safe output basename is too long.");
    }
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    DWORD native_error{};
    if (!rename_by_handle(impl_->stage_handle.value, impl_->directory_handle.value, final_native,
                          native_error)) {
        impl_->fail_locked();
        return error(windows_error_code(native_error),
                     native_error == ERROR_ALREADY_EXISTS || native_error == ERROR_FILE_EXISTS
                         ? "The output file already exists and will not be replaced."
                         : "The verified staging file could not be published safely.");
    }
    if (impl_->cancelled()) {
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        if (SetFileInformationByHandle(impl_->stage_handle.value, FileDispositionInfo, &disposition,
                                       sizeof(disposition)) != 0) {
            impl_->state = Impl::State::discarded;
            impl_->stage_name.clear();
            impl_->stage_handle.reset();
            return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
        }
    }
    impl_->state = Impl::State::committed;
    impl_->published_path = impl_->final_path;
    impl_->stage_name.clear();
    impl_->stage_handle.reset();
#else
    if (::fsync(impl_->stage_fd.value) != 0) {
        const auto code = system_error_code(errno);
        impl_->fail_locked();
        return error(code, "The private staging file could not be flushed before publication.");
    }
    if (impl_->cancelled()) {
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    if (::linkat(impl_->directory_fd.value, impl_->stage_name.c_str(), impl_->directory_fd.value,
                 impl_->final_name.c_str(), 0) != 0) {
        const int native_error = errno;
        const auto code = system_error_code(native_error);
        impl_->fail_locked();
        return error(code, native_error == EEXIST ? "The output file already exists and will not be replaced."
                                                   : "The verified staging file could not be published safely.");
    }
    if (impl_->cancelled()) {
        struct stat staged_status {};
        struct stat published_status {};
        if (::fstat(impl_->stage_fd.value, &staged_status) == 0 &&
            ::fstatat(impl_->directory_fd.value, impl_->final_name.c_str(), &published_status,
                      AT_SYMLINK_NOFOLLOW) == 0 && staged_status.st_dev == published_status.st_dev &&
            staged_status.st_ino == published_status.st_ino) {
            (void)::unlinkat(impl_->directory_fd.value, impl_->final_name.c_str(), 0);
        }
        impl_->fail_locked();
        return error(OperationErrorCode::cancelled, "The private staging transfer was cancelled.");
    }
    impl_->state = Impl::State::committed;
    impl_->published_path = impl_->final_path;
    if (::unlinkat(impl_->directory_fd.value, impl_->stage_name.c_str(), 0) == 0) {
        impl_->stage_name.clear();
        impl_->stage_entry_owned = false;
    }
    (void)::fsync(impl_->directory_fd.value);
    impl_->stage_fd.reset();
#endif
    return true;
}

void PrivateFileLocalDropStagingSink::discard() noexcept {
    if (!impl_) return;
    impl_->cancellation_requested.store(true, std::memory_order_release);
    std::lock_guard lock(impl_->mutex);
    if (impl_->state != Impl::State::committed) {
        impl_->cleanup_stage_locked();
        impl_->state = Impl::State::discarded;
    } else {
        impl_->cleanup_stage_locked();
    }
}

std::optional<std::filesystem::path> PrivateFileLocalDropStagingSink::committed_path() const {
    if (!impl_) return std::nullopt;
    std::lock_guard lock(impl_->mutex);
    return impl_->published_path;
}

} // namespace nudglet::diagnostics
