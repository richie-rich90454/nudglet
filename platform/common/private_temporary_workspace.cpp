// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/private_temporary_workspace.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <Windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace nudglet::platform {
namespace {

constexpr std::size_t kRandomNameBytes = 16U;
constexpr unsigned int kNameCreationAttempts = 64U;
constexpr std::size_t kMaximumCleanupDepth = 64U;
constexpr std::size_t kMaximumCleanupEntries = 100'000U;
constexpr char kHexDigits[] = "0123456789abcdef";

OperationError io_error(std::string_view context, int native_error) {
    const std::error_code error(native_error, std::system_category());
    return {OperationErrorCode::io_error, std::string(context) + ": " + error.message()};
}

std::string artifact_extension(TemporaryArtifactKind kind) {
    switch (kind) {
    case TemporaryArtifactKind::opaque:
        return {};
    case TemporaryArtifactKind::pdf:
        return ".pdf";
    case TemporaryArtifactKind::png:
        return ".png";
    case TemporaryArtifactKind::jpeg:
        return ".jpg";
    case TemporaryArtifactKind::json:
        return ".json";
    case TemporaryArtifactKind::text:
        return ".txt";
    case TemporaryArtifactKind::wav:
        return ".wav";
    }
    return {};
}

std::string hexadecimal_name(const std::array<std::uint8_t, kRandomNameBytes>& bytes) {
    std::string result;
    result.reserve(bytes.size() * 2U);
    for (const auto value : bytes) {
        result.push_back(kHexDigits[value >> 4U]);
        result.push_back(kHexDigits[value & 0x0fU]);
    }
    return result;
}

#if defined(_WIN32)

struct LocalHandle final {
    HANDLE value{INVALID_HANDLE_VALUE};
    LocalHandle() = default;
    explicit LocalHandle(HANDLE handle) : value(handle) {}
    ~LocalHandle() {
        if (value != nullptr && value != INVALID_HANDLE_VALUE) CloseHandle(value);
    }
    LocalHandle(LocalHandle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    LocalHandle& operator=(LocalHandle&& other) noexcept {
        if (this == &other) return *this;
        if (value != nullptr && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = std::exchange(other.value, INVALID_HANDLE_VALUE);
        return *this;
    }
    LocalHandle(const LocalHandle&) = delete;
    LocalHandle& operator=(const LocalHandle&) = delete;
};

struct LocalMemory final {
    void* value{};
    ~LocalMemory() {
        if (value != nullptr) LocalFree(value);
    }
    LocalMemory() = default;
    LocalMemory(const LocalMemory&) = delete;
    LocalMemory& operator=(const LocalMemory&) = delete;
};

OperationResult<std::array<std::uint8_t, kRandomNameBytes>> secure_random_bytes() {
    std::array<std::uint8_t, kRandomNameBytes> bytes{};
    const NTSTATUS status = BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                                            BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
        return OperationError{OperationErrorCode::io_error,
                              "The operating system could not generate a secure random name."};
    }
    return bytes;
}

OperationResult<std::vector<std::byte>> current_user_sid_storage() {
    LocalHandle token;
    HANDLE raw_token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        return io_error("Could not inspect the current Windows user", static_cast<int>(GetLastError()));
    }
    token.value = raw_token;

    DWORD required_size{};
    static_cast<void>(GetTokenInformation(token.value, TokenUser, nullptr, 0U, &required_size));
    if (required_size == 0U) {
        return io_error("Could not inspect the current Windows user", static_cast<int>(GetLastError()));
    }
    std::vector<std::byte> storage(required_size);
    if (!GetTokenInformation(token.value, TokenUser, storage.data(), required_size, &required_size)) {
        return io_error("Could not inspect the current Windows user", static_cast<int>(GetLastError()));
    }
    const auto* token_user = reinterpret_cast<const TOKEN_USER*>(storage.data());
    if (!IsValidSid(token_user->User.Sid)) {
        return OperationError{OperationErrorCode::internal_error, "The current Windows user SID is invalid."};
    }
    const DWORD sid_size = GetLengthSid(token_user->User.Sid);
    std::vector<std::byte> sid_storage(sid_size);
    if (!CopySid(sid_size, sid_storage.data(), token_user->User.Sid)) {
        return io_error("Could not copy the current Windows user SID", static_cast<int>(GetLastError()));
    }
    return sid_storage;
}

bool same_file_identity(HANDLE left, HANDLE right) noexcept {
    BY_HANDLE_FILE_INFORMATION left_info{};
    BY_HANDLE_FILE_INFORMATION right_info{};
    if (!GetFileInformationByHandle(left, &left_info) || !GetFileInformationByHandle(right, &right_info)) return false;
    return left_info.dwVolumeSerialNumber == right_info.dwVolumeSerialNumber &&
           left_info.nFileIndexHigh == right_info.nFileIndexHigh &&
           left_info.nFileIndexLow == right_info.nFileIndexLow;
}

OperationResult<LocalHandle> open_real_directory(const std::wstring& path) {
    LocalHandle handle(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (handle.value == INVALID_HANDLE_VALUE) {
        return io_error("Could not open a directory without following reparse points",
                        static_cast<int>(GetLastError()));
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle.value, FileAttributeTagInfo, &tag, sizeof(tag))) {
        return io_error("Could not inspect a directory entry", static_cast<int>(GetLastError()));
    }
    if ((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The application data path contains a non-directory or reparse point."};
    }
    return std::move(handle);
}

OperationResult<std::wstring> absolute_drive_path(const std::filesystem::path& input) {
    if (!input.is_absolute()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The application data root must be an absolute path."};
    }
    const std::wstring supplied = input.native();
    DWORD required = GetFullPathNameW(supplied.c_str(), 0U, nullptr, nullptr);
    if (required == 0U) return io_error("Could not normalize the application data path", static_cast<int>(GetLastError()));
    std::wstring absolute(static_cast<std::size_t>(required), L'\0');
    const DWORD written = GetFullPathNameW(supplied.c_str(), required, absolute.data(), nullptr);
    if (written == 0U || written >= required) {
        return io_error("Could not normalize the application data path", static_cast<int>(GetLastError()));
    }
    absolute.resize(written);
    for (auto& character : absolute) {
        if (character == L'/') character = L'\\';
    }
    // Reject UNC/device namespaces here. Worker scratch data belongs in a local per-user profile.
    if (absolute.size() < 3U ||
        !((absolute[0] >= L'A' && absolute[0] <= L'Z') || (absolute[0] >= L'a' && absolute[0] <= L'z')) ||
        absolute[1] != L':' || absolute[2] != L'\\') {
        return OperationError{OperationErrorCode::invalid_input,
                              "The application data root must be an absolute local drive path."};
    }
    return absolute;
}

OperationResult<std::monostate> validate_windows_directory_chain(const std::wstring& absolute_path,
                                                                 std::vector<LocalHandle>& held_handles) {
    std::wstring current = absolute_path.substr(0U, 3U);
    auto drive_root = open_real_directory(current);
    if (const auto* error = std::get_if<OperationError>(&drive_root)) return *error;
    held_handles.push_back(std::move(std::get<LocalHandle>(drive_root)));

    std::size_t cursor = 3U;
    while (cursor < absolute_path.size()) {
        const std::size_t separator = absolute_path.find(L'\\', cursor);
        const std::size_t end = separator == std::wstring::npos ? absolute_path.size() : separator;
        if (end == cursor) {
            cursor = end + 1U;
            continue;
        }
        const std::wstring component = absolute_path.substr(cursor, end - cursor);
        if (component == L"." || component == L"..") {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The application data root cannot contain dot path components."};
        }
        if (current.back() != L'\\') current.push_back(L'\\');
        current += component;
        auto opened = open_real_directory(current);
        if (const auto* error = std::get_if<OperationError>(&opened)) return *error;
        held_handles.push_back(std::move(std::get<LocalHandle>(opened)));
        if (separator == std::wstring::npos) break;
        cursor = separator + 1U;
    }
    return std::monostate{};
}

OperationResult<std::monostate> verify_owner_sid(HANDLE directory, PSID expected_sid) {
    PSID owner{};
    PACL dacl{};
    PSECURITY_DESCRIPTOR descriptor{};
    const DWORD status = GetSecurityInfo(directory, SE_FILE_OBJECT,
                                         OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                         &owner, nullptr, &dacl, nullptr, &descriptor);
    LocalMemory descriptor_memory;
    descriptor_memory.value = descriptor;
    if (status != ERROR_SUCCESS) {
        return io_error("Could not inspect directory ownership", static_cast<int>(status));
    }
    if (owner == nullptr || !IsValidSid(owner) || !EqualSid(owner, expected_sid)) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The application data root is not owned by the current user."};
    }
    return std::monostate{};
}

OperationResult<std::monostate> create_windows_private_directory(const std::wstring& path, PSID user_sid,
                                                                 DWORD* native_failure = nullptr) {
    alignas(DWORD) std::array<std::byte, SECURITY_MAX_SID_SIZE> system_sid_storage{};
    DWORD system_sid_size = static_cast<DWORD>(system_sid_storage.size());
    if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid_storage.data(), &system_sid_size)) {
        return io_error("Could not prepare the private directory security rules", static_cast<int>(GetLastError()));
    }

    constexpr DWORD ace_flags = CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE;
    constexpr std::size_t acl_capacity = sizeof(ACL) +
                                         2U * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE - sizeof(DWORD));
    alignas(ACL) std::array<std::byte, acl_capacity> acl_storage{};
    auto* acl = reinterpret_cast<PACL>(acl_storage.data());
    if (!InitializeAcl(acl, static_cast<DWORD>(acl_storage.size()), ACL_REVISION) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION, ace_flags, FILE_ALL_ACCESS,
                               system_sid_storage.data()) ||
        !AddAccessAllowedAceEx(acl, ACL_REVISION, ace_flags, FILE_ALL_ACCESS, user_sid)) {
        return io_error("Could not prepare the private directory access list", static_cast<int>(GetLastError()));
    }

    SECURITY_DESCRIPTOR descriptor{};
    if (!InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorOwner(&descriptor, user_sid, FALSE) ||
        !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE) ||
        !SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        return io_error("Could not prepare the private directory security descriptor",
                        static_cast<int>(GetLastError()));
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = &descriptor;
    attributes.bInheritHandle = FALSE;
    if (!CreateDirectoryW(path.c_str(), &attributes)) {
        const DWORD failure = GetLastError();
        if (native_failure != nullptr) *native_failure = failure;
        return io_error("Could not create the private temporary directory", static_cast<int>(failure));
    }
    return std::monostate{};
}

OperationResult<std::monostate> verify_private_windows_acl(HANDLE directory, PSID user_sid) {
    PSID owner{};
    PACL dacl{};
    PSECURITY_DESCRIPTOR descriptor{};
    const DWORD status = GetSecurityInfo(directory, SE_FILE_OBJECT,
                                         OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                         &owner, nullptr, &dacl, nullptr, &descriptor);
    LocalMemory descriptor_memory;
    descriptor_memory.value = descriptor;
    if (status != ERROR_SUCCESS) return io_error("Could not verify private directory access", static_cast<int>(status));
    if (owner == nullptr || !EqualSid(owner, user_sid) || dacl == nullptr) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary directory is not owned by the current user with a private access list."};
    }
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision{};
    if (!GetSecurityDescriptorControl(descriptor, &control, &revision) || (control & SE_DACL_PROTECTED) == 0U) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary directory inherited an unverified access list."};
    }
    static_cast<void>(revision);

    alignas(DWORD) std::array<std::byte, SECURITY_MAX_SID_SIZE> expected_system_storage{};
    DWORD system_sid_size = static_cast<DWORD>(expected_system_storage.size());
    if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, expected_system_storage.data(), &system_sid_size)) {
        return io_error("Could not verify the private directory access list", static_cast<int>(GetLastError()));
    }
    if (!IsValidAcl(dacl) || dacl->AceCount != 2U) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary directory access list contains unexpected entries."};
    }
    bool found_user = false;
    bool found_system = false;
    for (DWORD index = 0U; index < dacl->AceCount; ++index) {
        void* raw_ace{};
        if (!GetAce(dacl, index, &raw_ace) || raw_ace == nullptr) {
            return io_error("Could not verify the private directory access list", static_cast<int>(GetLastError()));
        }
        const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The temporary directory access list contains an unsupported entry."};
        }
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
        const PSID ace_sid = const_cast<DWORD*>(&ace->SidStart);
        if (ace->Mask != FILE_ALL_ACCESS) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The temporary directory access list is not restricted as expected."};
        }
        if (EqualSid(ace_sid, user_sid)) {
            found_user = true;
        } else if (EqualSid(ace_sid, expected_system_storage.data())) {
            found_system = true;
        } else {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The temporary directory grants access to an unexpected account."};
        }
    }
    if (!found_user || !found_system) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary directory access list is missing a required private entry."};
    }
    return std::monostate{};
}

bool delete_windows_tree_contents(const std::filesystem::path& directory, DWORD& failure,
                                  std::size_t depth, std::size_t& visited_entries) noexcept {
    std::wstring pattern = directory.native();
    if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
    pattern.push_back(L'*');
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW(pattern.c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) {
        failure = GetLastError();
        return false;
    }
    bool succeeded = true;
    bool limit_reached = false;
    do {
        if (std::wcscmp(entry.cFileName, L".") == 0 || std::wcscmp(entry.cFileName, L"..") == 0) continue;
        if (++visited_entries > kMaximumCleanupEntries) {
            failure = ERROR_BUFFER_OVERFLOW;
            succeeded = false;
            limit_reached = true;
            break;
        }
        const std::filesystem::path child = directory / entry.cFileName;
        const DWORD attributes = entry.dwFileAttributes;
        BOOL removed = FALSE;
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
                removed = RemoveDirectoryW(child.c_str());
            } else {
                if (depth >= kMaximumCleanupDepth) {
                    failure = ERROR_BUFFER_OVERFLOW;
                    succeeded = false;
                    limit_reached = true;
                    break;
                }
                // Re-open without following reparse points immediately before recursion.
                auto opened = open_real_directory(child.native());
                if (const auto* error = std::get_if<OperationError>(&opened)) {
                    static_cast<void>(error);
                    succeeded = false;
                    failure = GetLastError();
                    continue;
                }
                if (!delete_windows_tree_contents(child, failure, depth + 1U, visited_entries)) {
                    succeeded = false;
                    if (failure == ERROR_BUFFER_OVERFLOW) {
                        limit_reached = true;
                        break;
                    }
                    continue;
                }
                removed = RemoveDirectoryW(child.c_str());
            }
        } else {
            removed = DeleteFileW(child.c_str());
        }
        if (!removed) {
            succeeded = false;
            failure = GetLastError();
        }
    } while (FindNextFileW(search, &entry));
    const DWORD enumeration_error = GetLastError();
    FindClose(search);
    if (limit_reached) return false;
    if (enumeration_error != ERROR_NO_MORE_FILES) {
        succeeded = false;
        failure = enumeration_error;
    }
    return succeeded;
}

#else

struct FileDescriptor final {
    int value{-1};
    FileDescriptor() = default;
    explicit FileDescriptor(int descriptor) : value(descriptor) {}
    ~FileDescriptor() {
        if (value >= 0) static_cast<void>(::close(value));
    }
    FileDescriptor(FileDescriptor&& other) noexcept : value(std::exchange(other.value, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this == &other) return *this;
        if (value >= 0) static_cast<void>(::close(value));
        value = std::exchange(other.value, -1);
        return *this;
    }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
};

OperationResult<std::array<std::uint8_t, kRandomNameBytes>> secure_random_bytes() {
    std::array<std::uint8_t, kRandomNameBytes> bytes{};
    std::size_t offset = 0U;
#if defined(__linux__)
    while (offset < bytes.size()) {
        const ssize_t count = ::getrandom(bytes.data() + offset, bytes.size() - offset, 0);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno == ENOSYS) break;
        return io_error("The operating system could not generate a secure random name", errno);
    }
    if (offset == bytes.size()) return bytes;
#endif
    FileDescriptor random_source(::open("/dev/urandom", O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (random_source.value < 0) return io_error("Could not open the operating system random source", errno);
    while (offset < bytes.size()) {
        const ssize_t count = ::read(random_source.value, bytes.data() + offset, bytes.size() - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        return io_error("Could not read the operating system random source", count == 0 ? EIO : errno);
    }
    return bytes;
}

OperationResult<FileDescriptor> open_application_data_root(const std::filesystem::path& path) {
    if (!path.is_absolute()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The application data root must be an absolute path."};
    }
    FileDescriptor current(::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (current.value < 0) return io_error("Could not open the filesystem root safely", errno);
    for (const auto& component : path.relative_path()) {
        if (component.empty()) continue;
        if (component == "." || component == "..") {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The application data root cannot contain dot path components."};
        }
        const std::string name = component.native();
        if (name.empty() || name.find('/') != std::string::npos) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The application data root contains an invalid path component."};
        }
        FileDescriptor next(::openat(current.value, name.c_str(),
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (next.value < 0) {
            return io_error("Could not open the application data root without following symlinks", errno);
        }
        current = std::move(next);
    }
    struct stat root_stat {};
    if (::fstat(current.value, &root_stat) != 0) return io_error("Could not inspect the application data root", errno);
    if (!S_ISDIR(root_stat.st_mode) || root_stat.st_uid != ::geteuid() ||
        (root_stat.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The application data root must be owned by this user and not writable by other users."};
    }
    return std::move(current);
}

bool remove_posix_tree_contents(int directory_fd, dev_t workspace_device, int& failure,
                                std::size_t depth, std::size_t& visited_entries) noexcept {
    const int duplicate = ::fcntl(directory_fd, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        failure = errno;
        return false;
    }
    DIR* directory = ::fdopendir(duplicate);
    if (directory == nullptr) {
        failure = errno;
        static_cast<void>(::close(duplicate));
        return false;
    }
    bool succeeded = true;
    for (;;) {
        errno = 0;
        dirent* entry = ::readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) {
                succeeded = false;
                failure = errno;
            }
            break;
        }
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) continue;
        if (++visited_entries > kMaximumCleanupEntries) {
            succeeded = false;
            failure = EOVERFLOW;
            break;
        }
        struct stat entry_stat {};
        if (::fstatat(directory_fd, entry->d_name, &entry_stat, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            succeeded = false;
            failure = errno;
            continue;
        }
        if (S_ISDIR(entry_stat.st_mode)) {
            if (depth >= kMaximumCleanupDepth) {
                succeeded = false;
                failure = EOVERFLOW;
                break;
            }
            if (entry_stat.st_dev != workspace_device) {
                succeeded = false;
                failure = EXDEV;
                continue;
            }
            FileDescriptor child(::openat(directory_fd, entry->d_name,
                                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (child.value < 0) {
                if (errno == ENOENT) continue;
                succeeded = false;
                failure = errno;
                continue;
            }
            struct stat opened_stat {};
            if (::fstat(child.value, &opened_stat) != 0 || opened_stat.st_dev != entry_stat.st_dev ||
                opened_stat.st_ino != entry_stat.st_ino || !S_ISDIR(opened_stat.st_mode)) {
                succeeded = false;
                failure = errno == 0 ? ESTALE : errno;
                continue;
            }
            if (!remove_posix_tree_contents(child.value, workspace_device, failure,
                                            depth + 1U, visited_entries)) {
                succeeded = false;
                if (failure == EOVERFLOW) break;
            }
            if (::unlinkat(directory_fd, entry->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
                succeeded = false;
                failure = errno;
            }
        } else {
            // unlinkat removes symlinks and other leaf entries without following them.
            if (::unlinkat(directory_fd, entry->d_name, 0) != 0 && errno != ENOENT) {
                succeeded = false;
                failure = errno;
            }
        }
    }
    if (::closedir(directory) != 0) {
        succeeded = false;
        failure = errno;
    }
    return succeeded;
}

#endif

} // namespace

struct PrivateTemporaryWorkspace::State {
    std::filesystem::path root_path;
    std::filesystem::path workspace_path;
    std::set<std::filesystem::path> allocated_names;
    bool active{true};
#if defined(_WIN32)
    HANDLE root_handle{INVALID_HANDLE_VALUE};
    HANDLE workspace_handle{INVALID_HANDLE_VALUE};
    std::vector<std::byte> user_sid_storage;
    ~State() {
        if (workspace_handle != nullptr && workspace_handle != INVALID_HANDLE_VALUE) CloseHandle(workspace_handle);
        if (root_handle != nullptr && root_handle != INVALID_HANDLE_VALUE) CloseHandle(root_handle);
    }
#else
    int root_fd{-1};
    int workspace_fd{-1};
    std::string workspace_leaf;
    dev_t workspace_device{};
    ino_t workspace_inode{};
    ~State() {
        if (workspace_fd >= 0) static_cast<void>(::close(workspace_fd));
        if (root_fd >= 0) static_cast<void>(::close(root_fd));
    }
#endif
};

PrivateTemporaryWorkspace::PrivateTemporaryWorkspace(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}

PrivateTemporaryWorkspace::~PrivateTemporaryWorkspace() noexcept {
    if (!state_) return;
    try {
        static_cast<void>(cleanup());
    } catch (...) {
        // Destruction must stay non-throwing. The cleanup path is handle-based on POSIX and
        // deliberately refuses to follow links, so failure can only leave private residue.
    }
}

PrivateTemporaryWorkspace::PrivateTemporaryWorkspace(PrivateTemporaryWorkspace&& other) noexcept
    : state_(std::move(other.state_)) {}

PrivateTemporaryWorkspace& PrivateTemporaryWorkspace::operator=(PrivateTemporaryWorkspace&& other) noexcept {
    if (this == &other) return *this;
    if (state_) {
        try {
            static_cast<void>(cleanup());
        } catch (...) {
        }
    }
    state_ = std::move(other.state_);
    return *this;
}

OperationResult<PrivateTemporaryWorkspace>
PrivateTemporaryWorkspace::create(const std::filesystem::path& per_user_application_data_root) {
#if defined(_WIN32)
    auto absolute = absolute_drive_path(per_user_application_data_root);
    if (const auto* error = std::get_if<OperationError>(&absolute)) return *error;
    const std::wstring root_path = std::get<std::wstring>(std::move(absolute));
    std::vector<LocalHandle> directory_chain;
    auto chain_result = validate_windows_directory_chain(root_path, directory_chain);
    if (const auto* error = std::get_if<OperationError>(&chain_result)) return *error;
    if (directory_chain.empty()) {
        return OperationError{OperationErrorCode::internal_error, "The application data path could not be opened."};
    }
    auto user_sid_result = current_user_sid_storage();
    if (const auto* error = std::get_if<OperationError>(&user_sid_result)) return *error;
    auto user_sid_storage = std::get<std::vector<std::byte>>(std::move(user_sid_result));
    PSID user_sid = user_sid_storage.data();
    auto root_owner = verify_owner_sid(directory_chain.back().value, user_sid);
    if (const auto* error = std::get_if<OperationError>(&root_owner)) return *error;

    for (unsigned int attempt = 0U; attempt < kNameCreationAttempts; ++attempt) {
        auto random = secure_random_bytes();
        if (const auto* error = std::get_if<OperationError>(&random)) return *error;
        const std::string random_hex = hexadecimal_name(std::get<std::array<std::uint8_t, kRandomNameBytes>>(random));
        const std::wstring leaf = L"nudglet-tmp-" + std::wstring(random_hex.begin(), random_hex.end());
        const std::wstring workspace_native = root_path + (root_path.back() == L'\\' ? L"" : L"\\") + leaf;
        DWORD creation_failure{};
        auto made = create_windows_private_directory(workspace_native, user_sid, &creation_failure);
        if (const auto* error = std::get_if<OperationError>(&made)) {
            if (creation_failure == ERROR_ALREADY_EXISTS || creation_failure == ERROR_FILE_EXISTS) continue;
            return *error;
        }
        LocalHandle workspace_handle(CreateFileW(workspace_native.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES |
                                                                           READ_CONTROL | DELETE,
                                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                                 OPEN_EXISTING,
                                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (workspace_handle.value == INVALID_HANDLE_VALUE) {
            const DWORD failure = GetLastError();
            static_cast<void>(RemoveDirectoryW(workspace_native.c_str()));
            return io_error("Could not open the newly created private directory", static_cast<int>(failure));
        }
        auto verified = verify_private_windows_acl(workspace_handle.value, user_sid);
        if (const auto* error = std::get_if<OperationError>(&verified)) {
            static_cast<void>(RemoveDirectoryW(workspace_native.c_str()));
            return *error;
        }
        auto real_directory = open_real_directory(workspace_native);
        if (const auto* error = std::get_if<OperationError>(&real_directory)) {
            static_cast<void>(RemoveDirectoryW(workspace_native.c_str()));
            return *error;
        }
        if (!same_file_identity(workspace_handle.value, std::get<LocalHandle>(real_directory).value)) {
            static_cast<void>(RemoveDirectoryW(workspace_native.c_str()));
            return OperationError{OperationErrorCode::permission_denied,
                                  "The private directory changed during secure creation."};
        }

        auto state = std::make_unique<State>();
        state->root_path = std::filesystem::path(root_path);
        state->workspace_path = std::filesystem::path(workspace_native);
        state->root_handle = directory_chain.back().value;
        directory_chain.back().value = INVALID_HANDLE_VALUE;
        state->workspace_handle = workspace_handle.value;
        workspace_handle.value = INVALID_HANDLE_VALUE;
        state->user_sid_storage = std::move(user_sid_storage);
        return PrivateTemporaryWorkspace(std::move(state));
    }
    return OperationError{OperationErrorCode::io_error,
                          "Could not reserve a unique private temporary directory after repeated collisions."};
#else
    auto root_result = open_application_data_root(per_user_application_data_root);
    if (const auto* error = std::get_if<OperationError>(&root_result)) return *error;
    FileDescriptor root_fd = std::get<FileDescriptor>(std::move(root_result));
    struct stat root_stat {};
    if (::fstat(root_fd.value, &root_stat) != 0) return io_error("Could not inspect the application data root", errno);

    for (unsigned int attempt = 0U; attempt < kNameCreationAttempts; ++attempt) {
        auto random = secure_random_bytes();
        if (const auto* error = std::get_if<OperationError>(&random)) return *error;
        const std::string leaf = "nudglet-tmp-" + hexadecimal_name(std::get<std::array<std::uint8_t, kRandomNameBytes>>(random));
        if (::mkdirat(root_fd.value, leaf.c_str(), S_IRWXU) != 0) {
            if (errno == EEXIST) continue;
            return io_error("Could not create a private temporary directory", errno);
        }
        FileDescriptor workspace_fd(::openat(root_fd.value, leaf.c_str(),
                                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (workspace_fd.value < 0) {
            const int failure = errno;
            static_cast<void>(::unlinkat(root_fd.value, leaf.c_str(), AT_REMOVEDIR));
            return io_error("Could not open the newly created private directory safely", failure);
        }
        if (::fchmod(workspace_fd.value, S_IRWXU) != 0) {
            const int failure = errno;
            static_cast<void>(::unlinkat(root_fd.value, leaf.c_str(), AT_REMOVEDIR));
            return io_error("Could not restrict private directory permissions", failure);
        }
        struct stat workspace_stat {};
        if (::fstat(workspace_fd.value, &workspace_stat) != 0 || !S_ISDIR(workspace_stat.st_mode) ||
            workspace_stat.st_uid != ::geteuid() || (workspace_stat.st_mode & (S_IRWXG | S_IRWXO)) != 0 ||
            workspace_stat.st_dev != root_stat.st_dev) {
            static_cast<void>(::unlinkat(root_fd.value, leaf.c_str(), AT_REMOVEDIR));
            return OperationError{OperationErrorCode::permission_denied,
                                  "The created temporary directory did not retain its private ownership and permissions."};
        }
        auto state = std::make_unique<State>();
        state->root_path = per_user_application_data_root;
        state->workspace_path = per_user_application_data_root / leaf;
        state->root_fd = root_fd.value;
        root_fd.value = -1;
        state->workspace_fd = workspace_fd.value;
        workspace_fd.value = -1;
        state->workspace_leaf = leaf;
        state->workspace_device = workspace_stat.st_dev;
        state->workspace_inode = workspace_stat.st_ino;
        return PrivateTemporaryWorkspace(std::move(state));
    }
    return OperationError{OperationErrorCode::io_error,
                          "Could not reserve a unique private temporary directory after repeated collisions."};
#endif
}

const std::filesystem::path& PrivateTemporaryWorkspace::directory() const noexcept {
    static const std::filesystem::path empty_path;
    return state_ ? state_->workspace_path : empty_path;
}

OperationResult<std::filesystem::path>
PrivateTemporaryWorkspace::allocate_file_path(TemporaryArtifactKind kind) {
    if (!state_ || !state_->active) {
        return OperationError{OperationErrorCode::invalid_input, "The temporary workspace is no longer active."};
    }
    const std::string extension = artifact_extension(kind);
    if (kind != TemporaryArtifactKind::opaque && extension.empty()) {
        return OperationError{OperationErrorCode::invalid_input, "The requested temporary artifact kind is invalid."};
    }
    for (unsigned int attempt = 0U; attempt < kNameCreationAttempts; ++attempt) {
        auto random = secure_random_bytes();
        if (const auto* error = std::get_if<OperationError>(&random)) return *error;
        const std::string name = "artifact-" + hexadecimal_name(std::get<std::array<std::uint8_t, kRandomNameBytes>>(random)) + extension;
        const std::filesystem::path relative_name(name);
        if (state_->allocated_names.contains(relative_name)) continue;
#if defined(_WIN32)
        const auto candidate = state_->workspace_path / relative_name;
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES) continue;
        const DWORD failure = GetLastError();
        if (failure != ERROR_FILE_NOT_FOUND && failure != ERROR_PATH_NOT_FOUND) {
            return io_error("Could not reserve a generated artifact path", static_cast<int>(failure));
        }
#else
        struct stat entry_stat {};
        if (::fstatat(state_->workspace_fd, name.c_str(), &entry_stat, AT_SYMLINK_NOFOLLOW) == 0) continue;
        if (errno != ENOENT) return io_error("Could not reserve a generated artifact path", errno);
#endif
        state_->allocated_names.insert(relative_name);
        return state_->workspace_path / relative_name;
    }
    return OperationError{OperationErrorCode::io_error,
                          "Could not reserve a unique generated artifact path after repeated collisions."};
}

OperationResult<std::filesystem::path> PrivateTemporaryWorkspace::create_child_directory() {
    if (!state_ || !state_->active) {
        return OperationError{OperationErrorCode::invalid_input, "The temporary workspace is no longer active."};
    }
    for (unsigned int attempt = 0U; attempt < kNameCreationAttempts; ++attempt) {
        auto random = secure_random_bytes();
        if (const auto* error = std::get_if<OperationError>(&random)) return *error;
        const std::string name = "directory-" + hexadecimal_name(std::get<std::array<std::uint8_t, kRandomNameBytes>>(random));
        const std::filesystem::path relative_name(name);
        if (state_->allocated_names.contains(relative_name)) continue;
#if defined(_WIN32)
        DWORD creation_failure{};
        auto made = create_windows_private_directory((state_->workspace_path / relative_name).native(),
                                                     state_->user_sid_storage.data(), &creation_failure);
        if (const auto* error = std::get_if<OperationError>(&made)) {
            if (creation_failure == ERROR_ALREADY_EXISTS || creation_failure == ERROR_FILE_EXISTS) continue;
            return *error;
        }
        LocalHandle child(CreateFileW((state_->workspace_path / relative_name).c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (child.value == INVALID_HANDLE_VALUE) {
            const DWORD failure = GetLastError();
            static_cast<void>(RemoveDirectoryW((state_->workspace_path / relative_name).c_str()));
            return io_error("Could not open a generated child directory safely", static_cast<int>(failure));
        }
        auto verified = verify_private_windows_acl(child.value, state_->user_sid_storage.data());
        if (const auto* error = std::get_if<OperationError>(&verified)) {
            static_cast<void>(RemoveDirectoryW((state_->workspace_path / relative_name).c_str()));
            return *error;
        }
#else
        if (::mkdirat(state_->workspace_fd, name.c_str(), S_IRWXU) != 0) {
            if (errno == EEXIST) continue;
            return io_error("Could not create a private child directory", errno);
        }
        FileDescriptor child(::openat(state_->workspace_fd, name.c_str(),
                                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat child_stat {};
        if (child.value < 0 || ::fchmod(child.value, S_IRWXU) != 0 || ::fstat(child.value, &child_stat) != 0 ||
            child_stat.st_uid != ::geteuid() || (child_stat.st_mode & (S_IRWXG | S_IRWXO)) != 0 ||
            child_stat.st_dev != state_->workspace_device) {
            const int failure = errno == 0 ? EACCES : errno;
            static_cast<void>(::unlinkat(state_->workspace_fd, name.c_str(), AT_REMOVEDIR));
            return io_error("Could not verify a private child directory", failure);
        }
#endif
        state_->allocated_names.insert(relative_name);
        return state_->workspace_path / relative_name;
    }
    return OperationError{OperationErrorCode::io_error,
                          "Could not reserve a unique private child directory after repeated collisions."};
}

OperationResult<std::monostate> PrivateTemporaryWorkspace::cleanup() {
    if (!state_ || !state_->active) return std::monostate{};
#if defined(_WIN32)
    auto current_directory = open_real_directory(state_->workspace_path.native());
    if (const auto* error = std::get_if<OperationError>(&current_directory)) return *error;
    if (!same_file_identity(state_->workspace_handle, std::get<LocalHandle>(current_directory).value)) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary workspace path changed; cleanup refused to remove a different directory."};
    }
    DWORD failure{};
    std::size_t visited_entries{};
    if (!delete_windows_tree_contents(state_->workspace_path, failure, 0U, visited_entries)) {
        return io_error("Could not completely remove temporary workspace contents", static_cast<int>(failure));
    }
    if (!RemoveDirectoryW(state_->workspace_path.c_str())) {
        return io_error("Could not remove the temporary workspace directory", static_cast<int>(GetLastError()));
    }
    state_->active = false;
    return std::monostate{};
#else
    int failure{};
    std::size_t visited_entries{};
    if (!remove_posix_tree_contents(state_->workspace_fd, state_->workspace_device, failure,
                                    0U, visited_entries)) {
        if (failure == 0) failure = EIO;
        return io_error("Could not completely remove temporary workspace contents", failure);
    }
    struct stat visible_stat {};
    if (::fstatat(state_->root_fd, state_->workspace_leaf.c_str(), &visible_stat, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The temporary workspace path disappeared; cleanup refused to claim success."};
        }
        return io_error("Could not inspect the temporary workspace before removal", errno);
    }
    if (!S_ISDIR(visible_stat.st_mode) || visible_stat.st_dev != state_->workspace_device ||
        visible_stat.st_ino != state_->workspace_inode) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The temporary workspace path changed; cleanup refused to remove a different directory."};
    }
    if (::unlinkat(state_->root_fd, state_->workspace_leaf.c_str(), AT_REMOVEDIR) != 0) {
        if (errno == ENOENT) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The temporary workspace path disappeared during cleanup."};
        }
        return io_error("Could not remove the temporary workspace directory", errno);
    }
    state_->active = false;
    return std::monostate{};
#endif
}

} // namespace nudglet::platform
