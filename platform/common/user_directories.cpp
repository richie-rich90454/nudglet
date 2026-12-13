// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/user_directories.h"

#include <cstdlib>
#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <KnownFolders.h>
#include <ShlObj.h>
#include <Windows.h>
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::platform {
namespace {

[[nodiscard]] OperationError unavailable(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError invalid_path() {
    return {OperationErrorCode::io_error, "The per-user Nudglet data directory could not be resolved safely."};
}

[[nodiscard]] OperationError directory_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] std::filesystem::path environment_path(const char* name) {
    const auto* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return {};
    const std::string encoded(value);
    if (encoded.size() > 32'768U || encoded.find('\0') != std::string::npos) return {};
    const std::filesystem::path path = std::filesystem::u8path(encoded);
    if (!path.is_absolute() || path != path.lexically_normal()) return {};
    return path;
}

#if defined(_WIN32)
[[nodiscard]] OperationResult<std::filesystem::path> known_folder(REFKNOWNFOLDERID folder) {
    PWSTR raw_path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(folder, KF_FLAG_DEFAULT, nullptr, &raw_path);
    if (FAILED(result) || raw_path == nullptr) {
        if (raw_path != nullptr) CoTaskMemFree(raw_path);
        return unavailable("Windows did not provide the current user's application data directory.");
    }
    std::filesystem::path path(raw_path);
    CoTaskMemFree(raw_path);
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return invalid_path();
    return path;
}
#endif

} // namespace

OperationResult<std::filesystem::path>
user_application_directory(ApplicationDirectoryKind kind) {
    std::filesystem::path path;
#if defined(_WIN32)
    const bool roaming = kind == ApplicationDirectoryKind::configuration;
    auto base_result = known_folder(roaming ? FOLDERID_RoamingAppData : FOLDERID_LocalAppData);
    if (const auto* error = std::get_if<OperationError>(&base_result)) return *error;
    path = std::get<std::filesystem::path>(std::move(base_result)) / L"Nudglet";
    if (kind == ApplicationDirectoryKind::cache) path /= L"Cache";
#elif defined(__APPLE__)
    const auto home = environment_path("HOME");
    if (home.empty()) return unavailable("The current user's home directory is unavailable.");
    if (kind == ApplicationDirectoryKind::cache) {
        path = home / "Library" / "Caches" / "Nudglet";
    } else {
        path = home / "Library" / "Application Support" / "Nudglet";
        if (kind == ApplicationDirectoryKind::configuration) path /= "Configuration";
    }
#else
    if (kind != ApplicationDirectoryKind::data &&
        kind != ApplicationDirectoryKind::configuration &&
        kind != ApplicationDirectoryKind::cache) {
        return unavailable("The requested per-user application directory kind is unsupported.");
    }
    const auto home = environment_path("HOME");
    if (kind == ApplicationDirectoryKind::data) {
        auto base = environment_path("XDG_DATA_HOME");
        if (base.empty()) {
            if (home.empty()) return unavailable("The current user's data directory is unavailable.");
            base = home / ".local" / "share";
        }
        auto path = base / "Nudglet";
        if (path != path.lexically_normal()) return invalid_path();
        return path;
    }
    if (kind == ApplicationDirectoryKind::configuration) {
        auto base = environment_path("XDG_CONFIG_HOME");
        if (base.empty()) {
            if (home.empty()) return unavailable("The current user's configuration directory is unavailable.");
            base = home / ".config";
        }
        auto path = base / "Nudglet";
        if (path != path.lexically_normal()) return invalid_path();
        return path;
    }
    auto base = environment_path("XDG_CACHE_HOME");
    if (base.empty()) {
        if (home.empty()) return unavailable("The current user's cache directory is unavailable.");
        base = home / ".cache";
    }
    auto path = base / "Nudglet";
    if (path != path.lexically_normal()) return invalid_path();
    return path;
#endif
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return invalid_path();
    return path;
}

OperationResult<std::filesystem::path> ensure_private_directory(const std::filesystem::path& directory) {
    if (directory.empty() || !directory.is_absolute() || directory != directory.lexically_normal() ||
        directory == directory.root_path()) {
        return invalid_path();
    }
#if defined(_WIN32)
    if (directory.has_root_name() && directory.root_name().native().size() < 2U) return invalid_path();
    if (directory.root_name().empty() || directory.root_directory().empty()) return invalid_path();
    // The standard application directory is one child of a known per-user folder. Create it only
    // after the parent has been resolved, then inspect and lock its own directory handle.
    const auto parent = directory.parent_path();
    const auto attributes = ::GetFileAttributesW(parent.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        return directory_error("The parent application-data directory is not a real local directory.");
    }
    if (::CreateDirectoryW(directory.c_str(), nullptr) == 0) {
        const auto status = ::GetLastError();
        if (status != ERROR_ALREADY_EXISTS) {
            return directory_error("The private application-data directory could not be created.");
        }
    }
    HANDLE handle = ::CreateFileW(directory.c_str(), READ_CONTROL | WRITE_DAC,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return directory_error("The application-data directory could not be opened safely.");
    }
    BY_HANDLE_FILE_INFORMATION information{};
    bool valid = ::GetFileInformationByHandle(handle, &information) != 0 &&
                 (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U &&
                 (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U;
    HANDLE token = nullptr;
    std::vector<std::byte> token_buffer;
    if (valid && ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) != 0) {
        DWORD required = 0U;
        static_cast<void>(::GetTokenInformation(token, TokenUser, nullptr, 0U, &required));
        token_buffer.resize(required);
        if (required == 0U || ::GetTokenInformation(token, TokenUser, token_buffer.data(), required, &required) == 0) {
            valid = false;
        }
    } else {
        valid = false;
    }
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR existing_descriptor = nullptr;
    if (valid && ::GetSecurityInfo(handle, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                   &owner, nullptr, nullptr, nullptr,
                                   &existing_descriptor) != ERROR_SUCCESS) {
        valid = false;
    }
    if (valid) {
        const auto* token_user = reinterpret_cast<const TOKEN_USER*>(token_buffer.data());
        valid = owner != nullptr && ::EqualSid(owner, token_user->User.Sid) != 0;
    }
    if (existing_descriptor != nullptr) ::LocalFree(existing_descriptor);
    if (token != nullptr) ::CloseHandle(token);
    if (!valid) {
        ::CloseHandle(handle);
        return directory_error("The application-data directory must be a real directory owned by the current user.");
    }
    PSECURITY_DESCRIPTOR requested_descriptor = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;OICI;GA;;;OW)(A;OICI;GA;;;SY)", SDDL_REVISION_1, &requested_descriptor, nullptr) == 0) {
        ::CloseHandle(handle);
        return directory_error("A private application-data access list could not be created.");
    }
    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    PACL dacl = nullptr;
    const bool descriptor_valid = ::GetSecurityDescriptorDacl(
        requested_descriptor, &dacl_present, &dacl, &dacl_defaulted) != 0 && dacl_present != FALSE;
    const auto applied = descriptor_valid
        ? ::SetSecurityInfo(handle, SE_FILE_OBJECT,
                            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                            nullptr, nullptr, dacl, nullptr)
        : ERROR_INVALID_SECURITY_DESCR;
    ::LocalFree(requested_descriptor);
    ::CloseHandle(handle);
    if (applied != ERROR_SUCCESS) {
        return directory_error("The application-data directory could not be restricted to the current user and SYSTEM.");
    }
    return directory;
#else
    const int root_descriptor = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_descriptor < 0) return directory_error("The filesystem root could not be opened safely.");
    int current = root_descriptor;
    bool close_current = false;
    auto fail_and_close = [&](OperationError error) -> OperationResult<std::filesystem::path> {
        if (close_current) static_cast<void>(::close(current));
        static_cast<void>(::close(root_descriptor));
        return error;
    };
    for (const auto& component : directory.relative_path()) {
        const auto name = component.native();
        if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos) {
            return fail_and_close(invalid_path());
        }
        int next = ::openat(current, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0 && errno == ENOENT) {
            if (::mkdirat(current, name.c_str(), S_IRWXU) != 0 && errno != EEXIST) {
                return fail_and_close(directory_error("A private application-data directory component could not be created."));
            }
            next = ::openat(current, name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        }
        if (next < 0) {
            return fail_and_close(directory_error("The application-data path contains an unsafe or inaccessible component."));
        }
        if (close_current) static_cast<void>(::close(current));
        current = next;
        close_current = true;
    }
    struct stat information{};
    const bool owned_directory = ::fstat(current, &information) == 0 && S_ISDIR(information.st_mode) &&
                                 information.st_uid == ::geteuid();
    if (!owned_directory || ::fchmod(current, S_IRWXU) != 0 || ::fstat(current, &information) != 0 ||
        (information.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        return fail_and_close(directory_error("The application-data directory must be owned by this user and privately accessible."));
    }
    if (close_current) static_cast<void>(::close(current));
    static_cast<void>(::close(root_descriptor));
    return directory;
#endif
}

OperationResult<std::filesystem::path>
ensure_user_application_directory(ApplicationDirectoryKind kind) {
    auto directory = user_application_directory(kind);
    if (const auto* error = std::get_if<OperationError>(&directory)) return *error;
    return ensure_private_directory(std::get<std::filesystem::path>(std::move(directory)));
}

} // namespace nudglet::platform
