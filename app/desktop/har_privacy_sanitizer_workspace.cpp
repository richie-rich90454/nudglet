// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "har_privacy_sanitizer_workspace.h"

#include "nudglet/diagnostics/har_privacy_sanitizer.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace har = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPreviewInputBytes = 12U << 10U;
constexpr std::size_t kMaximumPreviewTextBytes = 52U << 10U;
constexpr std::size_t kFindingPageSize = 80U;

enum class Action { choose_input, sanitize, cancel, export_new, clear, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

enum class WorkKind { sanitize, export_new };

struct Completion {
    WorkKind kind{WorkKind::sanitize};
    std::optional<har::HarPrivacySanitizerReport> report;
    std::string source_bytes;
    std::optional<nudglet::OperationError> error;
    std::filesystem::path output_path;
    std::string output_message;
    std::size_t verified_output_bytes{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // A POSIX path can be backed by a network mount. There is no portable way to identify
    // that reliably, so this is a best-effort local-path restriction on those systems.
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_local_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                std::stop_token cancellation, bool allow_empty = false) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "HAR loading was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Choose a local disk path. Network paths are not opened by this workspace.");
    }

    std::string bytes;
    std::array<char, kReadChunkBytes> buffer{};
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        const auto error = code == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
                                                       : code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                                                             ? nudglet::OperationErrorCode::not_found
                                                             : nudglet::OperationErrorCode::io_error;
        return make_error(error, "The selected HAR could not be opened as a local file.");
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    LARGE_INTEGER initial_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag_info,
                                                           sizeof(tag_info)) != 0 &&
                             GetFileSizeEx(file, &initial_size) != 0;
    if (!metadata_ok || (tag_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
        initial_size.QuadPart < 0) {
        CloseHandle(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose a regular local HAR file, not a link or special file.");
    }
    if ((!allow_empty && initial_size.QuadPart == 0) ||
        static_cast<unsigned long long>(initial_size.QuadPart) > maximum_bytes) {
        CloseHandle(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The HAR is empty or exceeds the displayed input byte limit.");
    }
    bytes.reserve(static_cast<std::size_t>(initial_size.QuadPart));
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "HAR loading was cancelled.");
        }
        const std::size_t remaining = maximum_bytes - bytes.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        DWORD read_count{};
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(request_size), &read_count, nullptr) == 0) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::io_error, "The HAR could not be read completely.");
        }
        if (read_count == 0U) break;
        if (static_cast<std::size_t>(read_count) > remaining) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The HAR grew beyond the configured byte limit while it was read.");
        }
        bytes.append(buffer.data(), static_cast<std::size_t>(read_count));
    }
    LARGE_INTEGER final_size{};
    const bool final_size_ok = GetFileSizeEx(file, &final_size) != 0;
    CloseHandle(file);
    if (!final_size_ok || final_size.QuadPart < 0 ||
        static_cast<unsigned long long>(final_size.QuadPart) != bytes.size() ||
        bytes.size() != static_cast<std::size_t>(initial_size.QuadPart)) {
        return make_error(nudglet::OperationErrorCode::io_error, "The HAR changed while it was being read.");
    }
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        const int code = errno;
        const auto error = code == EACCES ? nudglet::OperationErrorCode::permission_denied
                                           : code == ENOENT ? nudglet::OperationErrorCode::not_found
                                                            : code == ELOOP ? nudglet::OperationErrorCode::invalid_input
                                                                            : nudglet::OperationErrorCode::io_error;
        return make_error(error, "The selected HAR could not be opened as a local file.");
    }
    struct stat initial_stat {};
    if (::fstat(file, &initial_stat) != 0 || !S_ISREG(initial_stat.st_mode) || initial_stat.st_size < 0) {
        ::close(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose a regular local HAR file, not a link or special file.");
    }
    if ((!allow_empty && initial_stat.st_size == 0) ||
        static_cast<unsigned long long>(initial_stat.st_size) > maximum_bytes) {
        ::close(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The HAR is empty or exceeds the displayed input byte limit.");
    }
    bytes.reserve(static_cast<std::size_t>(initial_stat.st_size));
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "HAR loading was cancelled.");
        }
        const std::size_t remaining = maximum_bytes - bytes.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        const auto read_count = ::read(file, buffer.data(), request_size);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count < 0) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::io_error, "The HAR could not be read completely.");
        }
        if (read_count == 0) break;
        if (static_cast<std::size_t>(read_count) > remaining) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The HAR grew beyond the configured byte limit while it was read.");
        }
        bytes.append(buffer.data(), static_cast<std::size_t>(read_count));
    }
    struct stat final_stat {};
    const bool final_stat_ok = ::fstat(file, &final_stat) == 0;
    ::close(file);
    if (!final_stat_ok || final_stat.st_size < 0 ||
        static_cast<unsigned long long>(final_stat.st_size) != bytes.size() ||
        bytes.size() != static_cast<std::size_t>(initial_stat.st_size)) {
        return make_error(nudglet::OperationErrorCode::io_error, "The HAR changed while it was being read.");
    }
#endif
    if (!allow_empty && bytes.empty()) {
        return make_error(nudglet::OperationErrorCode::invalid_input, "The selected HAR file is empty.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "HAR loading was cancelled.");
    }
    return bytes;
}

[[nodiscard]] std::optional<std::filesystem::path>
validate_input_path(const std::filesystem::path& path, std::string& error) {
    try {
        const auto encoded = path.u8string();
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        if (encoded.size() > kMaximumPathBytes) {
            error = "The selected path exceeds the 16 KiB desktop path limit.";
            return std::nullopt;
        }
        if (is_remote_path(path)) {
            error = "Choose a local disk path. Network paths are not opened by this workspace.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_input_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local HAR file (16 MiB maximum)");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("HAR files\t*.har\nJSON files\t*.json\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The native file picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    try {
        return validate_input_path(std::filesystem::u8path(filename), error);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path>
validate_output_path(const std::filesystem::path& source_path,
                     const std::filesystem::path& output_path, std::string& error) {
    try {
        const auto encoded = output_path.u8string();
        if (encoded.size() > kMaximumPathBytes) {
            error = "The output path exceeds the 16 KiB desktop path limit.";
            return std::nullopt;
        }
        if (output_path.empty() || output_path.filename().empty()) {
            error = "Choose an output path with a filename.";
            return std::nullopt;
        }
        if (is_remote_path(output_path)) {
            error = "Choose a local output folder. Network paths are not used for export.";
            return std::nullopt;
        }
        auto extension = output_path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(value >= static_cast<unsigned char>('A') &&
                                     value <= static_cast<unsigned char>('Z')
                                         ? value + static_cast<unsigned char>('a' - 'A') : value);
        });
        if (extension != ".har") {
            error = "Choose a .har output filename.";
            return std::nullopt;
        }
        std::error_code fs_error;
        const auto source_canonical = std::filesystem::weakly_canonical(source_path, fs_error);
        if (fs_error) {
            error = "The source path could not be checked for output conflicts.";
            return std::nullopt;
        }
        const auto output_canonical = std::filesystem::weakly_canonical(output_path, fs_error);
        if (fs_error) {
            error = "The output path could not be checked.";
            return std::nullopt;
        }
        if (source_canonical == output_canonical) {
            error = "Choose a different output path. The source HAR is never replaced.";
            return std::nullopt;
        }
        const bool exists = std::filesystem::exists(output_path, fs_error);
        if (fs_error) {
            error = "The selected output location could not be checked.";
            return std::nullopt;
        }
        if (exists) {
            error = "That output already exists. Choose a new filename; existing files are never replaced.";
            return std::nullopt;
        }
        const auto parent = output_path.has_parent_path() ? output_path.parent_path()
                                                          : std::filesystem::current_path(fs_error);
        if (fs_error || !std::filesystem::is_directory(parent, fs_error) || fs_error) {
            error = "Choose an output folder that already exists.";
            return std::nullopt;
        }
        return output_path;
    } catch (const std::exception&) {
        error = "The output path could not be represented safely.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path>
choose_output_file(const std::filesystem::path& source_path, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export a new sanitized HAR file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("HAR files\t*.har\nAll files\t*");
    chooser.preset_file("sanitized-copy.har");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The native save picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    try {
        return validate_output_path(source_path, std::filesystem::u8path(filename), error);
    } catch (const std::exception&) {
        error = "The output path could not be represented safely.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string escaped_byte_preview(std::string_view input) {
    std::string output;
    constexpr char hex[] = "0123456789ABCDEF";
    const std::size_t count = std::min(input.size(), kMaximumPreviewInputBytes);
    output.reserve(std::min(kMaximumPreviewTextBytes, count * 4U + 100U));
    for (std::size_t index = 0U; index < count && output.size() + 4U < kMaximumPreviewTextBytes; ++index) {
        const auto byte = static_cast<unsigned char>(input[index]);
        if (byte == '\n') output.push_back('\n');
        else if (byte == '\r') output.append("\\r");
        else if (byte == '\t') output.append("\\t");
        else if (byte >= 0x20U && byte <= 0x7eU) output.push_back(static_cast<char>(byte));
        else {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        }
    }
    if (input.size() > count) output.append("\n[Original preview capped at 12 KiB of source bytes.]");
    return output;
}

[[nodiscard]] std::string bounded_json_preview(std::string_view input) {
    std::size_t count = std::min(input.size(), kMaximumPreviewTextBytes);
    if (count < input.size()) {
        while (count > 0U && (static_cast<unsigned char>(input[count]) & 0xc0U) == 0x80U) --count;
    }
    std::string output(input.substr(0U, count));
    if (input.size() > count) output.append("\n\n[Sanitized preview capped at 52 KiB. Export contains the complete sanitized document.]");
    return output;
}

[[nodiscard]] bool parse_custom_names(std::string_view text, std::vector<std::string>& names) {
    if (text.empty()) return true;
    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto comma = text.find(',', start);
        const auto end = comma == std::string_view::npos ? text.size() : comma;
        auto item = text.substr(start, end - start);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1U);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1U);
        if (item.empty() || item.size() > 128U || names.size() >= har::kHarPrivacySanitizerMaximumCustomQueryNames) {
            return false;
        }
        names.emplace_back(item);
        if (comma == std::string_view::npos) break;
        start = comma + 1U;
    }
    return true;
}

struct ExportResult {
    bool published{};
    bool verified{};
    std::size_t verified_bytes{};
    std::string message;
};

[[nodiscard]] bool write_all(int descriptor, std::string_view bytes, std::stop_token cancellation,
                             std::string& error) {
    std::size_t offset{};
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled before a new file was published.";
            return false;
        }
        const std::size_t request = std::min<std::size_t>(bytes.size() - offset, kReadChunkBytes);
#if defined(_WIN32)
        const int written = _write(descriptor, bytes.data() + offset, static_cast<unsigned int>(request));
        if (written <= 0) {
#else
        const auto written = ::write(descriptor, bytes.data() + offset, request);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
#endif
            error = "The sanitized HAR could not be fully written.";
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

[[nodiscard]] ExportResult publish_new_output(const std::filesystem::path& destination,
                                              std::string_view bytes,
                                              std::stop_token cancellation) {
    static std::atomic<std::uint64_t> sequence{0U};
    ExportResult result;
    const auto parent = destination.has_parent_path() ? destination.parent_path()
                                                       : std::filesystem::current_path();
    std::filesystem::path temporary;
    int descriptor = -1;
    for (unsigned int attempt = 0U; attempt < 16U; ++attempt) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        const auto suffix = std::to_string(stamp) + "-" +
            std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed));
#if defined(_WIN32)
        temporary = parent / (L".nudglet-har-" + std::wstring(suffix.begin(), suffix.end()) + L".tmp");
        descriptor = _wopen(temporary.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                            _S_IREAD | _S_IWRITE);
#else
        temporary = parent / (".nudglet-har-" + suffix + ".tmp");
        descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
        if (descriptor >= 0 || errno != EEXIST) break;
    }
    if (descriptor < 0) {
        result.message = errno == EEXIST ? "A private temporary output could not be reserved."
                                         : "The new sanitized HAR could not be created.";
        return result;
    }

    bool write_ok = write_all(descriptor, bytes, cancellation, result.message);
    if (write_ok) {
#if defined(_WIN32)
        if (_commit(descriptor) != 0) {
#else
        if (::fsync(descriptor) != 0) {
#endif
            write_ok = false;
            result.message = "The sanitized HAR could not be flushed to storage.";
        }
    }
#if defined(_WIN32)
    const int close_result = _close(descriptor);
#else
    const int close_result = ::close(descriptor);
#endif
    if (write_ok && close_result != 0) {
        write_ok = false;
        result.message = "The sanitized HAR could not be closed safely.";
    }
    if (cancellation.stop_requested()) {
        write_ok = false;
        result.message = "Export was cancelled before a new file was published.";
    }
    if (!write_ok) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        return result;
    }

#if defined(_WIN32)
    // Omitting MOVEFILE_REPLACE_EXISTING makes publication fail if a file appeared meanwhile.
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        result.message = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That output appeared during export. Existing files are never replaced."
            : "The sanitized HAR could not be published to the selected output location.";
        return result;
    }
#else
    // link() publishes atomically only if the destination is absent.
    if (::link(temporary.c_str(), destination.c_str()) != 0) {
        const int code = errno;
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        result.message = code == EEXIST ? "That output appeared during export. Existing files are never replaced."
                                        : "The sanitized HAR could not be published to the selected output location.";
        return result;
    }
    if (::unlink(temporary.c_str()) != 0) {
        result.message = "The output was published, but a temporary link could not be removed.";
    }
#endif
    result.published = true;

    auto check = read_local_file(destination, har::kHarPrivacySanitizerMaximumOutputBytes, {}, true);
    if (const auto* error = std::get_if<nudglet::OperationError>(&check)) {
        result.message = "The output was created, but byte verification could not read it: " + error->message;
        return result;
    }
    const std::string& written = std::get<std::string>(check);
    if (written.size() != bytes.size() || written != bytes) {
        result.message = "The output was created, but byte-for-byte verification did not match.";
        return result;
    }
    result.verified = true;
    result.verified_bytes = written.size();
    result.message = "New sanitized HAR exported and verified byte for byte.";
    return result;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->maximum_size(static_cast<int>(kMaximumPreviewTextBytes + 256U));
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    input->readonly(1);
    return input;
}

} // namespace

class HarPrivacySanitizerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, HarPrivacySanitizerWorkspaceDependencies dependencies)
        : parent_tabs_(&parent_tabs), dependencies_(std::move(dependencies)) {
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void reveal_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_previews();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 18;
        const int full = std::max(120, width - 36);
        const int inner = std::max(100, full - 24);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "HAR Privacy Sanitizer");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 16, full, 50,
            "Sanitize one local HAR file in memory, review redacted findings, and explicitly export a new copy. The source is never changed. Files are never uploaded, opened, or executed. The core accepts at most 16 MiB of input and 64 MiB of output. POSIX network mounts may appear local.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 70, full, "Selected HAR file");
        source_path_ = new Fl_Input(left, y + 91, std::max(140, full - 142), 27);
        source_path_->readonly(1);
        source_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        browse_button_ = make_button(left + std::max(140, full - 132), y + 89, 132, "Choose HAR…");

        const int controls_y = y + 130;
        email_addresses_ = new Fl_Check_Button(left, controls_y, 165, 23, "Redact email addresses");
        email_addresses_->value(1);
        email_addresses_->labelsize(11);
        telephone_numbers_ = new Fl_Check_Button(left + 174, controls_y, 183, 23,
                                                   "Redact telephone numbers");
        telephone_numbers_->value(1);
        telephone_numbers_->labelsize(11);
        auto* fixed_categories = new Fl_Box(left + 365, controls_y - 1,
            std::max(100, full - 365), 43,
            "Always on: cookies, authorization, credential fields, sensitive query names, and token-like values.");
        fixed_categories->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        fixed_categories->labelsize(10);

        make_caption(left, y + 158, full, "Additional sensitive query parameter names (comma-separated; max 256 names, 128 bytes each)");
        custom_names_ = new Fl_Input(left, y + 179, full, 27);
        custom_names_->maximum_size(16 * 1024);
        custom_names_->value("access_token,api_key,secret");

        sanitize_button_ = make_button(left, y + 214, 174, "Sanitize selected HAR", true);
        cancel_button_ = make_button(left + 184, y + 214, 92, "Cancel");
        clear_button_ = make_button(left + 286, y + 214, 88, "Clear");
        export_button_ = make_button(left + 384, y + 214, 188, "Export new sanitized HAR…");
        cancel_button_->deactivate();
        export_button_->deactivate();
        status_ = new Fl_Box(left + 586, y + 213, std::max(100, full - 586), 38,
                             "Choose a HAR file to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Box(left, y + 253, full, 46,
            "The sanitizer preserves HAR structure and useful debugging metadata. It cannot guarantee removal of every secret or personal value.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        const int review_y = y + 306;
        const int review_height = std::max(120, height - 321);
        review_tabs_ = new Fl_Tabs(left, review_y, full, review_height);
        review_tabs_->begin();
        preview_page_ = new Fl_Group(left, review_y + 24, full, review_height - 24, "Before / after preview");
        preview_page_->begin();
        reveal_original_ = new Fl_Check_Button(left + 10, review_y + 30, full - 20, 23,
            "Reveal original bytes in the before preview (may expose credentials and personal data)");
        reveal_original_->value(0);
        reveal_original_->labelsize(11);
        reveal_original_->callback(reveal_callback, this);
        const int gap = 12;
        const int column_width = std::max(100, (full - gap - 20) / 2);
        const int before_x = left + 10;
        const int after_x = before_x + column_width + gap;
        const int preview_caption_y = review_y + 56;
        make_caption(before_x, preview_caption_y, column_width, "Before — original source (explicit reveal)");
        make_caption(after_x, preview_caption_y, column_width, "After — sanitized HAR");
        const int preview_height = std::max(90, review_height - 105);
        before_preview_ = make_readonly_text(before_x, preview_caption_y + 21, column_width, preview_height);
        after_preview_ = make_readonly_text(after_x, preview_caption_y + 21, column_width, preview_height);
        before_preview_->value("Original preview is hidden. Use the explicit reveal control above to show at most 12 KiB of source bytes.");
        after_preview_->value("The sanitized preview appears here after a complete run.");
        preview_page_->end();

        findings_page_ = new Fl_Group(left, review_y + 24, full, review_height - 24, "Redactions");
        findings_page_->begin();
        const int findings_inner = std::max(100, full - 20);
        const int finding_y = review_y + 34;
        make_caption(left + 10, finding_y, findings_inner, "Redaction counts by category");
        category_summary_ = make_readonly_text(left + 10, finding_y + 21, findings_inner, 118);
        category_summary_->value("No completed sanitizer report is available.");
        make_caption(left + 10, finding_y + 144, findings_inner, "Redacted value locations (paths only; raw values are never returned)");
        findings_browser_ = new Fl_Hold_Browser(left + 10, finding_y + 165, findings_inner,
                                                 std::max(72, review_height - 290));
        findings_browser_->textsize(11);
        previous_button_ = make_button(left + 10, review_y + review_height - 42, 86, "Previous");
        next_button_ = make_button(left + 106, review_y + review_height - 42, 86, "Next");
        page_status_ = new Fl_Box(left + 204, review_y + review_height - 42,
                                  std::max(100, full - 214), 32, "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_status_->labelsize(11);
        previous_button_->deactivate();
        next_button_->deactivate();
        findings_page_->end();
        review_tabs_->end();
        page_->end();
        parent_tabs_->end();

        bind(browse_button_, Action::choose_input, 0U);
        bind(sanitize_button_, Action::sanitize, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_new, 3U);
        bind(clear_button_, Action::clear, 4U);
        bind(previous_button_, Action::previous_page, 5U);
        bind(next_button_, Action::next_page, 6U);
    }

    void set_status(std::string_view text) {
        status_->copy_label(std::string(text).c_str());
    }

    void choose_input() {
        if (busy_) return;
        std::string error;
        auto selected = dependencies_.choose_input
            ? dependencies_.choose_input(error)
            : choose_input_file(error);
        const auto path = selected ? validate_input_path(*selected, error) : std::nullopt;
        if (!error.empty()) set_status(error);
        if (!path) return;
        source_path_value_ = *path;
        const auto path_text = path->u8string();
        source_path_->value(std::string(reinterpret_cast<const char*>(path_text.data()), path_text.size()).c_str());
        source_bytes_.clear();
        report_.reset();
        findings_browser_->clear();
        category_summary_->value("No completed sanitizer report is available.");
        before_preview_->value("Original preview is hidden. Use the explicit reveal control above to show at most 12 KiB of source bytes.");
        after_preview_->value("The sanitized preview appears here after a complete run.");
        reveal_original_->value(0);
        export_button_->deactivate();
        page_index_ = 0U;
        summary_->copy_label("Selected file only. Sanitizing reads it locally; export remains a separate explicit action.");
        set_status("Selected local path. Input is bounded to 16 MiB.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        source_path_->activate();
        browse_button_->activate();
        email_addresses_->activate();
        telephone_numbers_->activate();
        custom_names_->activate();
        sanitize_button_->activate();
        clear_button_->activate();
        if (busy) {
            source_path_->deactivate();
            browse_button_->deactivate();
            email_addresses_->deactivate();
            telephone_numbers_->deactivate();
            custom_names_->deactivate();
            sanitize_button_->deactivate();
            clear_button_->deactivate();
            export_button_->deactivate();
            cancel_button_->activate();
            reveal_original_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            findings_browser_->deactivate();
        } else {
            cancel_button_->deactivate();
            reveal_original_->activate();
            findings_browser_->activate();
            if (report_) export_button_->activate();
            else export_button_->deactivate();
            update_page_controls();
        }
    }

    void start_sanitization() {
        if (busy_) return;
        if (source_path_value_.empty()) {
            set_status("Choose a local HAR file before sanitizing.");
            return;
        }
        har::HarPrivacySanitizerOptions options;
        options.redact_email_addresses = email_addresses_->value() != 0;
        options.redact_telephone_numbers = telephone_numbers_->value() != 0;
        const char* raw_names = custom_names_->value();
        if (raw_names == nullptr || std::string_view(raw_names).size() > 16U * 1024U ||
            !parse_custom_names(raw_names == nullptr ? std::string_view{} : std::string_view(raw_names),
                                options.sensitive_query_names)) {
            set_status("Custom names must be comma-separated, non-empty, and within the 256-name and 128-byte limits.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        source_bytes_.clear();
        reveal_original_->value(0);
        findings_browser_->clear();
        category_summary_->value("Sanitization in progress. No partial report is shown.");
        after_preview_->value("Sanitization in progress. No partial output is shown.");
        export_button_->deactivate();
        set_busy(true);
        set_status("Reading and sanitizing locally. Cancellation is available.");
        const auto source_path = source_path_value_;
        auto read_input = dependencies_.read_input;
        if (!read_input) {
            read_input = [](const std::filesystem::path& path, std::size_t maximum_bytes,
                            std::stop_token cancellation) {
                return read_local_file(path, maximum_bytes, cancellation);
            };
        }
        auto sanitize = dependencies_.sanitize;
        if (!sanitize) {
            sanitize = [](std::string_view input, const har::HarPrivacySanitizerOptions& sanitize_options,
                          std::stop_token cancellation) {
                return har::sanitize_har_privacy(input, sanitize_options, cancellation);
            };
        }
        try {
            worker_ = std::jthread([this, source_path, options = std::move(options), token,
                                    read_input = std::move(read_input), sanitize = std::move(sanitize)]
                                   (std::stop_token thread_stop) mutable {
                Completion completion;
                completion.kind = WorkKind::sanitize;
                try {
                    auto source = read_input(source_path, har::kHarPrivacySanitizerMaximumInputBytes, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&source)) {
                        completion.error = *error;
                    } else {
                        completion.source_bytes = std::get<std::string>(std::move(source));
                        auto result = sanitize(completion.source_bytes, options, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *error;
                            completion.source_bytes.clear();
                        } else {
                            completion.report = std::get<har::HarPrivacySanitizerReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.source_bytes.clear();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                   "HAR sanitization stopped after an internal processing error.");
                } catch (...) {
                    completion.source_bytes.clear();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                   "HAR sanitization stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.source_bytes.clear();
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                   "HAR sanitization was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local sanitizer worker could not be started.");
        }
    }

    void export_new() {
        if (busy_ || !report_) return;
        std::string error;
        auto selected = dependencies_.choose_output
            ? dependencies_.choose_output(source_path_value_, error)
            : choose_output_file(source_path_value_, error);
        const auto output = selected
            ? validate_output_path(source_path_value_, *selected, error)
            : std::nullopt;
        if (!error.empty()) set_status(error);
        if (!output) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto data = report_->sanitized_har_json;
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status("Writing a new local output. Existing files are never replaced.");
        try {
            worker_ = std::jthread([this, output_path = *output, data, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = WorkKind::export_new;
                completion.output_path = output_path;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.output_message = "Export was cancelled before a new file was published.";
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                       completion.output_message);
                    } else {
                        const auto result = publish_new_output(output_path, data, token);
                        completion.verified_output_bytes = result.verified_bytes;
                        completion.output_message = result.message;
                        if (!result.verified) {
                            completion.error = make_error(
                                result.published ? nudglet::OperationErrorCode::io_error
                                                 : token.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                                          : nudglet::OperationErrorCode::io_error,
                                result.message);
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::io_error,
                                                   "The new sanitized HAR could not be exported safely.");
                    completion.output_message = completion.error->message;
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::io_error,
                                                   "The new sanitized HAR could not be exported safely.");
                    completion.output_message = completion.error->message;
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The export worker could not be started. No output was created.");
        }
    }

    void clear_all() {
        if (busy_) return;
        source_path_value_.clear();
        source_path_->value("");
        source_bytes_.clear();
        report_.reset();
        reveal_original_->value(0);
        findings_browser_->clear();
        category_summary_->value("No completed sanitizer report is available.");
        before_preview_->value("Original preview is hidden. Choose and sanitize a HAR first.");
        after_preview_->value("The sanitized preview appears here after a complete run.");
        summary_->copy_label("The selected source and in-memory report were cleared. No files were changed.");
        export_button_->deactivate();
        page_index_ = 0U;
        set_status("Cleared local source and report from this workspace.");
        update_page_controls();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_input: choose_input(); break;
        case Action::sanitize: start_sanitization(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The operation is stopping.");
            }
            break;
        case Action::export_new: export_new(); break;
        case Action::clear: clear_all(); break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_findings(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_findings(); }
            break;
        }
    }

    void render_previews() {
        if (source_bytes_.empty()) {
            before_preview_->value("No original source bytes are retained. Choose and sanitize a HAR first.");
            return;
        }
        if (reveal_original_->value() == 0) {
            before_preview_->value("Original preview is hidden to avoid exposing credentials and personal data. Select the reveal control to show the first 12 KiB as escaped source bytes.");
            return;
        }
        const auto preview = escaped_byte_preview(source_bytes_);
        before_preview_->value(preview.c_str());
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kFindingPageSize - 1U) / kFindingPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No findings to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const std::size_t first = page_index_ * kFindingPageSize + 1U;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingPageSize - 1U);
        page_status_->copy_label(("Showing redactions " + std::to_string(first) + "–" +
                                  std::to_string(last) + " of " +
                                  std::to_string(report_->findings.size())).c_str());
    }

    void render_findings() {
        findings_browser_->clear();
        if (!report_ || report_->findings.empty()) {
            page_status_->copy_label("No findings to review.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kFindingPageSize;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto& finding = report_->findings[index];
            const std::string label = std::to_string(index + 1U) + ". [" +
                std::string(har::to_string(finding.category)) + "] " + finding.source_path;
            findings_browser_->add(label.c_str());
        }
        findings_browser_->value(0);
        update_page_controls();
    }

    [[nodiscard]] std::string report_summary(const har::HarPrivacySanitizerReport& report) const {
        std::string text = "Completed locally: " + std::to_string(report.entries_scanned) +
            " HAR entries, " + std::to_string(report.redaction_count) + " redactions; " +
            std::to_string(report.input_bytes) + " input bytes and " +
            std::to_string(report.output_bytes) + " sanitized bytes. Review paths and parser coverage in Redactions. Detection is heuristic; unsupported content may retain sensitive data.";
        return text;
    }

    void render_category_counts(const har::HarPrivacySanitizerReport& report) {
        std::string text = "Entries scanned: " + std::to_string(report.entries_scanned) +
            "\nRedactions: " + std::to_string(report.redaction_count) + "\n";
        constexpr std::array<har::HarPrivacyCategory, 7U> categories{{
            har::HarPrivacyCategory::cookie, har::HarPrivacyCategory::authorization,
            har::HarPrivacyCategory::sensitive_query, har::HarPrivacyCategory::sensitive_field,
            har::HarPrivacyCategory::token_like, har::HarPrivacyCategory::email_address,
            har::HarPrivacyCategory::telephone_number}};
        for (const auto category : categories) {
            const auto found = report.redactions_by_category.find(category);
            const std::size_t count = found == report.redactions_by_category.end() ? 0U : found->second;
            text.append(har::to_string(category)).append(": ").append(std::to_string(count)).append("\n");
        }
        text.append("Findings list contains paths and categories only; matched values are discarded.\n")
            .append("Parser limits: strict UTF-8 HAR JSON with log.entries and valid request/response objects; up to 50,000 entries/array items, 300,000 JSON nodes, depth 128, 1 MiB per string, 100,000 findings, and 10,000 embedded JSON bodies. It scans recognized headers, cookies, URLs/query strings, request parameters, and supported textual bodies. Opaque binary content, unknown encodings, unrecognized fields, or unmodeled personal data may remain. Detection is heuristic; review the complete sanitized export before sharing.");
        category_summary_->value(text.c_str());
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->kind == WorkKind::export_new) {
            if (completed->error) {
                const auto path = completed->output_path.u8string();
                const auto shown_path = std::string(reinterpret_cast<const char*>(path.data()), path.size());
                set_status(completed->output_message + " Output path: " + shown_path);
                if (completed->verified_output_bytes == 0U) {
                    summary_->copy_label(completed->output_message.c_str());
                }
            } else {
                const auto path = completed->output_path.u8string();
                const auto shown_path = std::string(reinterpret_cast<const char*>(path.data()), path.size());
                set_status(completed->output_message + " Verified bytes: " +
                           std::to_string(completed->verified_output_bytes) + ". Output: " + shown_path +
                           ". No application was opened.");
                summary_->copy_label("A new sanitized HAR was created and verified byte for byte. The source remained unchanged; no application was launched.");
            }
            page_->redraw();
            return;
        }
        if (completed->error) {
            report_.reset();
            source_bytes_.clear();
            findings_browser_->clear();
            category_summary_->value("No complete sanitizer report is available.");
            after_preview_->value("No sanitized output is available because the operation did not complete.");
            export_button_->deactivate();
            const std::string message = "Sanitization incomplete — " +
                nudglet::to_string(completed->error->code) + ": " + completed->error->message +
                " No partial report is shown; no output file was created.";
            summary_->copy_label(message.c_str());
            set_status("Sanitization incomplete. No output was created.");
            render_previews();
            return;
        }
        if (!completed->report) {
            report_.reset();
            source_bytes_.clear();
            summary_->copy_label("No complete sanitizer report is available. No output file was created.");
            return;
        }
        report_ = std::move(completed->report);
        source_bytes_ = std::move(completed->source_bytes);
        page_index_ = 0U;
        const auto summary = report_summary(*report_);
        summary_->copy_label(summary.c_str());
        render_category_counts(*report_);
        render_findings();
        const auto preview = bounded_json_preview(report_->sanitized_har_json);
        after_preview_->value(preview.c_str());
        render_previews();
        export_button_->activate();
        set_status("Sanitization complete. Review the redacted findings, then choose export if desired.");
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    HarPrivacySanitizerWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Tabs* review_tabs_{};
    Fl_Group* preview_page_{};
    Fl_Group* findings_page_{};
    Fl_Input* source_path_{};
    Fl_Input* custom_names_{};
    Fl_Check_Button* email_addresses_{};
    Fl_Check_Button* telephone_numbers_{};
    Fl_Check_Button* reveal_original_{};
    Fl_Button* browse_button_{};
    Fl_Button* sanitize_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Multiline_Input* before_preview_{};
    Fl_Multiline_Input* after_preview_{};
    Fl_Multiline_Input* category_summary_{};
    Fl_Hold_Browser* findings_browser_{};
    std::array<ActionContext, 7U> contexts_{};
    std::filesystem::path source_path_value_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<har::HarPrivacySanitizerReport> report_;
    std::string source_bytes_;
    std::size_t page_index_{};
    bool busy_{};
};

HarPrivacySanitizerWorkspace::HarPrivacySanitizerWorkspace(
    Fl_Tabs& parent_tabs, HarPrivacySanitizerWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

HarPrivacySanitizerWorkspace::~HarPrivacySanitizerWorkspace() = default;

} // namespace nudglet::desktop
