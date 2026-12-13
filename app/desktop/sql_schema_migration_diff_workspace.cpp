// SPDX-License-Identifier: GPL-3.0-only
#include "sql_schema_migration_diff_workspace.h"

#include "nudglet/diagnostics/sql_schema_migration_diff.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <memory>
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
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace sql = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kFindingsPageSize = 30U;
constexpr std::size_t kMaximumPathBytes = 32U << 10U;

enum class OperationMode { compare_snapshots = 0, analyze_migration = 1 };
enum class InputMode { pasted_text = 0, local_files = 1 };
enum class Action {
    operation_changed,
    input_mode_changed,
    choose_previous_file,
    choose_current_file,
    choose_migration_file,
    analyze,
    cancel,
    clear,
    previous_page,
    next_page,
    reveal_identifiers,
    select_finding,
    input_changed,
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct RunSnapshot {
    OperationMode operation{OperationMode::compare_snapshots};
    InputMode input_mode{InputMode::pasted_text};
    sql::SqlSchemaDialect dialect{sql::SqlSchemaDialect::sqlite};
    std::string previous_text;
    std::string current_text;
    std::string migration_text;
    std::string previous_path;
    std::string current_path;
    std::string migration_path;
};

struct Completion {
    std::optional<sql::SqlSchemaMigrationDiffReport> report;
    std::optional<nudglet::OperationError> error;
};

struct FileReadResult {
    std::optional<std::string> contents;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum_bytes = 4U << 10U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xAA", "\\u206A"},
        {"\xE2\x81\xAB", "\\u206B"}, {"\xE2\x81\xAC", "\\u206C"},
        {"\xE2\x81\xAD", "\\u206D"}, {"\xE2\x81\xAE", "\\u206E"},
        {"\xE2\x81\xAF", "\\u206F"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < maximum_bytes) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else if (input[offset] == '@') {
            output.append("\\x40");
        } else {
            output.push_back(input[offset]);
        }
        ++offset;
    }
    if (offset < input.size()) output.append("…[display truncated]");
    return output;
}

[[nodiscard]] std::string browser_safe(std::string_view text) {
    std::string output;
    output.reserve(text.size());
    for (const char value : text) {
        if (value == '@') output.append("\\x40");
        else output.push_back(value);
    }
    return output;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, text);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_text_input(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    input->maximum_size(static_cast<int>(sql::kSqlSchemaDiffMaximumInputBytes));
    input->when(FL_WHEN_CHANGED);
    return input;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = make_text_input(x, y, width, height);
    input->readonly(1);
    return input;
}

[[nodiscard]] std::string plural(std::size_t count, std::string_view singular) {
    std::string text = std::to_string(count);
    text.push_back(' ');
    text.append(singular);
    if (count != 1U) text.push_back('s');
    return text;
}

[[nodiscard]] nudglet::OperationError error(nudglet::OperationErrorCode code, std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

#if defined(_WIN32)
class ScopedHandle final {
public:
    explicit ScopedHandle(HANDLE value = INVALID_HANDLE_VALUE) noexcept : value_(value) {}
    ~ScopedHandle() { if (value_ != INVALID_HANDLE_VALUE) CloseHandle(value_); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] bool valid() const noexcept { return value_ != INVALID_HANDLE_VALUE; }
private:
    HANDLE value_;
};

[[nodiscard]] std::wstring normalized_windows_path(const std::filesystem::path& path) {
    std::wstring value = path.native();
    if (value.rfind(L"\\\\?\\UNC\\", 0U) == 0U) return {};
    if (value.rfind(L"\\\\?\\", 0U) == 0U) value.erase(0U, 4U);
    if (value.rfind(L"\\\\", 0U) == 0U) return {};
    return value;
}

[[nodiscard]] bool windows_path_is_remote(const std::filesystem::path& path) {
    const auto normalized = normalized_windows_path(path);
    if (normalized.empty()) return true;
    const std::filesystem::path native_path(normalized);
    const auto drive = native_path.root_name().native();
    if (drive.empty()) return true;
    const std::wstring drive_root = drive + L"\\";
    const UINT drive_type = GetDriveTypeW(drive_root.c_str());
    return drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE &&
           drive_type != DRIVE_CDROM && drive_type != DRIVE_RAMDISK;
}

[[nodiscard]] bool windows_handle_matches_path(HANDLE handle, const std::filesystem::path& expected) {
    std::array<wchar_t, 32'768U> buffer{};
    const DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(),
        static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0U || length >= buffer.size()) return false;
    const std::filesystem::path actual_path(std::wstring(buffer.data(), length));
    const auto actual = normalized_windows_path(actual_path);
    const auto wanted = normalized_windows_path(expected);
    if (actual.empty() || wanted.empty() || windows_path_is_remote(actual_path)) return false;
    return CompareStringOrdinal(actual.c_str(), -1, wanted.c_str(), -1, TRUE) == CSTR_EQUAL;
}
#else
class ScopedFd final {
public:
    explicit ScopedFd(int value = -1) noexcept : value_(value) {}
    ~ScopedFd() { if (value_ >= 0) (void)::close(value_); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    [[nodiscard]] int get() const noexcept { return value_; }
    [[nodiscard]] bool valid() const noexcept { return value_ >= 0; }
    void reset(int value) noexcept {
        if (value_ >= 0) (void)::close(value_);
        value_ = value;
    }
private:
    int value_;
};

[[nodiscard]] int open_canonical_no_follow(const std::filesystem::path& path) {
#if defined(O_NOFOLLOW) && defined(O_DIRECTORY)
    int close_on_exec = 0;
#ifdef O_CLOEXEC
    close_on_exec = O_CLOEXEC;
#endif
    const int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | close_on_exec;
    ScopedFd directory(::open("/", directory_flags));
    if (!directory.valid() || !path.is_absolute()) return -1;
    std::vector<std::string> components;
    for (const auto& component : path.relative_path()) {
        const auto bytes = component.native();
        if (bytes.empty() || bytes == "." || bytes == "..") return -1;
        components.push_back(bytes);
    }
    if (components.empty()) return -1;
    for (std::size_t index = 0U; index < components.size(); ++index) {
        const bool final_component = index + 1U == components.size();
        int flags = O_RDONLY | O_NOFOLLOW | close_on_exec;
        if (final_component) {
#ifdef O_NONBLOCK
            flags |= O_NONBLOCK;
#endif
        } else {
            flags |= O_DIRECTORY;
        }
        const int next = ::openat(directory.get(), components[index].c_str(), flags);
        if (next < 0) return -1;
        if (final_component) return next;
        directory.reset(next);
    }
    return -1;
#else
    (void)path;
    errno = ENOTSUP;
    return -1;
#endif
}
#endif

[[nodiscard]] FileReadResult read_bounded_file(std::string_view raw_path, std::stop_token cancellation) {
    if (raw_path.empty() || raw_path.size() > kMaximumPathBytes) {
        return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
            "A selected local SQL file path is empty or too long.")};
    }
    if (cancellation.stop_requested()) {
        return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::cancelled,
            "SQL analysis was cancelled while reading its input file.")};
    }
    try {
        const std::string owned_path(raw_path);
        const auto path = std::filesystem::u8path(owned_path);
        std::error_code filesystem_error;
        const auto canonical_path = std::filesystem::canonical(path, filesystem_error);
        const auto file_status = filesystem_error ? std::filesystem::file_status{} :
            std::filesystem::status(canonical_path, filesystem_error);
        if (filesystem_error || !std::filesystem::is_regular_file(file_status)) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "A selected SQL input must be a regular local file.")};
        }
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(path, filesystem_error)) || filesystem_error) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "A selected SQL input must be a regular local file, not a symbolic link.")};
        }
        if (cancellation.stop_requested()) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::cancelled,
                "SQL analysis was cancelled while preparing its input file.")};
        }
        const auto size = std::filesystem::file_size(canonical_path, filesystem_error);
        if (filesystem_error || size > sql::kSqlSchemaDiffMaximumInputBytes) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "Each SQL input file is limited to 1 MiB.")};
        }

#if defined(_WIN32)
        if (windows_path_is_remote(canonical_path)) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "UNC and detected remote-drive SQL inputs are not accepted. Choose a local file.")};
        }
        ScopedHandle input(CreateFileW(canonical_path.native().c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!input.valid()) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::io_error,
                "A selected SQL input file could not be opened for reading.")};
        }
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (GetFileType(input.get()) != FILE_TYPE_DISK ||
            !GetFileInformationByHandleEx(input.get(), FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
            !GetFileInformationByHandleEx(input.get(), FileStandardInfo, &standard, sizeof(standard)) ||
            standard.Directory || standard.EndOfFile.QuadPart < 0 ||
            static_cast<unsigned long long>(standard.EndOfFile.QuadPart) > sql::kSqlSchemaDiffMaximumInputBytes ||
            !windows_handle_matches_path(input.get(), canonical_path)) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "The SQL input changed during selection or is not a safe local regular file.")};
        }
#else
        struct stat expected_status{};
        if (::stat(canonical_path.c_str(), &expected_status) != 0 || !S_ISREG(expected_status.st_mode)) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "A selected SQL input must be a regular local file.")};
        }
        ScopedFd input(open_canonical_no_follow(canonical_path));
        if (!input.valid()) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::io_error,
                "A selected SQL input could not be opened without following symbolic links.")};
        }
        struct stat opened_status{};
        if (::fstat(input.get(), &opened_status) != 0 || !S_ISREG(opened_status.st_mode) ||
            expected_status.st_dev != opened_status.st_dev || expected_status.st_ino != opened_status.st_ino ||
            opened_status.st_size < 0 ||
            static_cast<unsigned long long>(opened_status.st_size) > sql::kSqlSchemaDiffMaximumInputBytes) {
            return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                "The SQL input changed during selection or is not a regular file.")};
        }
#endif
        std::string contents;
        contents.reserve(static_cast<std::size_t>(size));
        std::array<char, 16U * 1024U> buffer{};
        for (;;) {
            if (cancellation.stop_requested()) {
                return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::cancelled,
                    "SQL analysis was cancelled while reading its input file.")};
            }
#if defined(_WIN32)
            DWORD count = 0U;
            if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
                return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::io_error,
                    "A selected SQL input file could not be read completely.")};
            }
            if (count == 0U) break;
            const auto bytes = static_cast<std::size_t>(count);
#else
            const auto count = ::read(input.get(), buffer.data(), buffer.size());
            if (count < 0) {
                if (errno == EINTR) continue;
                return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::io_error,
                    "A selected SQL input file could not be read completely.")};
            }
            if (count == 0) break;
            const auto bytes = static_cast<std::size_t>(count);
#endif
            if (bytes > sql::kSqlSchemaDiffMaximumInputBytes - contents.size()) {
                return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::invalid_input,
                    "A selected SQL input file grew beyond the 1 MiB limit while being read.")};
            }
            contents.append(buffer.data(), bytes);
        }
        return FileReadResult{std::move(contents), std::nullopt};
    } catch (const std::exception&) {
        return FileReadResult{std::nullopt, error(nudglet::OperationErrorCode::io_error,
            "A selected SQL input file path could not be read.")};
    }
}

} // namespace

class SqlSchemaMigrationDiffWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, SqlSchemaMigrationDiffWorkspaceCallbacks callbacks)
        : parent_tabs_(&parent_tabs), callbacks_(std::move(callbacks)) {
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
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
            page_ = nullptr;
        }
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

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 16;
        const int full = std::max(120, width - 32);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "SQL Schema & Migration Diff");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 10, full, 40,
            "Compare two SQL schema snapshots or review one migration script locally. Inputs are parsed as text only; no database connection or SQL execution occurs.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        make_caption(left, y + 52, 145, "Review task");
        operation_ = new Fl_Choice(left, y + 72, 250, 26);
        operation_->add("Compare two schema snapshots");
        operation_->add("Analyze one migration script");
        operation_->value(0);
        make_caption(left + 264, y + 52, 125, "Input source");
        input_mode_ = new Fl_Choice(left + 264, y + 72, 185, 26);
        input_mode_->add("Paste SQL text");
        input_mode_->add("Select local file(s)");
        input_mode_->value(0);
        make_caption(left + 465, y + 52, 90, "SQL dialect");
        dialect_ = new Fl_Choice(left + 465, y + 72, 190, 26);
        dialect_->add("SQLite");
        dialect_->add("PostgreSQL");
        dialect_->value(0);

        const int input_y = y + 108;
        const int input_height = 205;
        pasted_snapshot_group_ = new Fl_Group(left, input_y, full, input_height);
        pasted_snapshot_group_->begin();
        make_caption(left, input_y, full, "Previous schema snapshot");
        previous_text_ = make_text_input(left, input_y + 21, full, 78);
        make_caption(left, input_y + 103, full, "Current schema snapshot");
        current_text_ = make_text_input(left, input_y + 124, full, 78);
        pasted_snapshot_group_->end();

        pasted_migration_group_ = new Fl_Group(left, input_y, full, input_height);
        pasted_migration_group_->begin();
        make_caption(left, input_y, full, "Migration SQL script");
        migration_text_ = make_text_input(left, input_y + 21, full, 181);
        pasted_migration_group_->end();

        file_snapshot_group_ = new Fl_Group(left, input_y, full, input_height);
        file_snapshot_group_->begin();
        make_caption(left, input_y, full, "Previous schema snapshot file");
        previous_path_input_ = new Fl_Input(left, input_y + 21, full - 142, 27);
        previous_path_input_->readonly(1);
        previous_path_input_->textsize(11);
        previous_file_button_ = make_button(left + full - 132, input_y + 20, 132, "Choose previous...");
        make_caption(left, input_y + 56, full, "Current schema snapshot file");
        current_path_input_ = new Fl_Input(left, input_y + 77, full - 142, 27);
        current_path_input_->readonly(1);
        current_path_input_->textsize(11);
        current_file_button_ = make_button(left + full - 132, input_y + 76, 132, "Choose current...");
        file_snapshot_group_->end();

        file_migration_group_ = new Fl_Group(left, input_y, full, input_height);
        file_migration_group_->begin();
        make_caption(left, input_y, full, "Migration SQL script file");
        migration_path_input_ = new Fl_Input(left, input_y + 21, full - 142, 27);
        migration_path_input_->readonly(1);
        migration_path_input_->textsize(11);
        migration_file_button_ = make_button(left + full - 132, input_y + 20, 132, "Choose migration...");
        file_migration_group_->end();

        const int actions_y = input_y + input_height + 5;
        analyze_button_ = make_button(left, actions_y, 185, "Analyze locally", true);
        cancel_button_ = make_button(left + 195, actions_y, 130, "Cancel analysis");
        clear_button_ = make_button(left + 335, actions_y, 140, "Clear inputs and report");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 485, actions_y, std::max(100, full - 485), 32,
            "Ready. SQL is parsed locally and is never applied to a database.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int views_y = actions_y + 38;
        const int views_height = std::max(180, height - (views_y - y) - 10);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();

        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Report");
        report_page_->begin();
        summary_ = make_readonly_text(left + 10, views_y + 31, full - 20, 58);
        summary_->value("No report yet. Schema objects and source locations are hidden by default; no SQL text is displayed.");
        findings_ = new Fl_Hold_Browser(left + 10, views_y + 96, full - 20,
                                        std::max(60, views_height - 242));
        findings_->textsize(11);
        page_previous_ = make_button(left + 10, views_y + views_height - 141, 108, "Previous page");
        page_next_ = make_button(left + 126, views_y + views_height - 141, 108, "Next page");
        page_status_ = new Fl_Box(left + 244, views_y + views_height - 141,
                                  std::max(90, full - 264), 30, "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        reveal_identifiers_ = new Fl_Check_Button(left + 10, views_y + views_height - 108, full - 20, 22,
            "Reveal parsed object identifiers in findings (table and column names may be sensitive)");
        reveal_identifiers_->value(0);
        detail_ = make_readonly_text(left + 10, views_y + views_height - 82, full - 20, 73);
        detail_->value("Select a finding to review its category, severity, source line, and impact summary.");
        report_page_->end();

        scope_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Parser coverage & limits");
        scope_page_->begin();
        auto* scope = make_readonly_text(left + 10, views_y + 32, full - 20, std::max(140, views_height - 52));
        scope->value(
            "Both input modes are local and read-only: paste SQL or select local SQL files. Each input is limited to 1 MiB. An optional file is read as plain text on a cancellable worker; symlink inputs are rejected. Source files are not modified, and no database is opened or connected.\n\n"
            "The parser recognizes a conservative SQLite/PostgreSQL DDL subset: CREATE TABLE, CREATE [UNIQUE] INDEX, DROP TABLE/INDEX, and limited ALTER TABLE. Table definitions support named columns, simple types, literal defaults, nullability, and primary, unique, check, and foreign-key constraints. Indexes are limited to named columns.\n\n"
            "Unsupported or malformed statements are reported with source line and column and skipped; they are never partially applied. Parser coverage is not a complete SQL grammar. Schema-qualified object names, vendor extensions, arbitrary expressions/functions, database-specific behaviors, and other unsupported syntax may be missed or reported as unsupported. The conservative destructive-risk labels do not predict whether a migration will succeed or whether data conversion is safe.\n\n"
            "Hard bounds: 1 MiB per input; 100,000 lexical tokens; nesting depth 64; 5,000 findings; and 4 MiB of finding output. Results are paged. SQL text, string literals, comments, and default values are not echoed. Object identifiers are hidden in the report until you reveal them. No migration SQL is generated, exported, or applied.");
        scope_page_->end();
        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(operation_, Action::operation_changed, 0U);
        bind(input_mode_, Action::input_mode_changed, 1U);
        bind(previous_file_button_, Action::choose_previous_file, 2U);
        bind(current_file_button_, Action::choose_current_file, 3U);
        bind(migration_file_button_, Action::choose_migration_file, 4U);
        bind(analyze_button_, Action::analyze, 5U);
        bind(cancel_button_, Action::cancel, 6U);
        bind(clear_button_, Action::clear, 7U);
        bind(page_previous_, Action::previous_page, 8U);
        bind(page_next_, Action::next_page, 9U);
        bind(dialect_, Action::input_changed, 10U);
        bind(previous_text_, Action::input_changed, 11U);
        bind(current_text_, Action::input_changed, 12U);
        bind(migration_text_, Action::input_changed, 13U);
        findings_->callback(action_callback, &contexts_[15]);
        contexts_[14] = ActionContext{this, Action::reveal_identifiers};
        contexts_[15] = ActionContext{this, Action::select_finding};
        reveal_identifiers_->callback(action_callback, &contexts_[14]);
        update_mode();
        update_page_controls();
    }

    [[nodiscard]] OperationMode operation_mode() const noexcept {
        return operation_->value() == static_cast<int>(OperationMode::analyze_migration)
            ? OperationMode::analyze_migration : OperationMode::compare_snapshots;
    }

    [[nodiscard]] InputMode input_mode() const noexcept {
        return input_mode_->value() == static_cast<int>(InputMode::local_files)
            ? InputMode::local_files : InputMode::pasted_text;
    }

    void update_mode() {
        const bool compare = operation_mode() == OperationMode::compare_snapshots;
        const bool pasted = input_mode() == InputMode::pasted_text;
        set_visible(pasted_snapshot_group_, compare && pasted);
        set_visible(pasted_migration_group_, !compare && pasted);
        set_visible(file_snapshot_group_, compare && !pasted);
        set_visible(file_migration_group_, !compare && !pasted);
        Fl::redraw();
    }

    static void set_visible(Fl_Widget* widget, bool shown) {
        if (shown) widget->show();
        else widget->hide();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::operation_changed:
        case Action::input_mode_changed:
            update_mode();
            invalidate_stale_report();
            break;
        case Action::choose_previous_file:
            choose_file(previous_path_, previous_path_input_, "Choose previous schema snapshot");
            break;
        case Action::choose_current_file:
            choose_file(current_path_, current_path_input_, "Choose current schema snapshot");
            break;
        case Action::choose_migration_file:
            choose_file(migration_path_, migration_path_input_, "Choose migration SQL script");
            break;
        case Action::analyze:
            start_analysis();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. File reading or parsing is stopping; partial findings will be discarded.");
            }
            break;
        case Action::clear:
            clear_workspace();
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_page();
            }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) {
                ++page_index_;
                render_page();
            }
            break;
        case Action::reveal_identifiers:
            if (!busy_) render_page();
            break;
        case Action::select_finding:
            show_selected_finding();
            break;
        case Action::input_changed:
            invalidate_stale_report();
            break;
        }
    }

    void choose_file(std::string& stored_path, Fl_Input* path_input, const char* title) {
        if (busy_) return;
        std::string candidate;
        if (callbacks_.choose_input_file) {
            try {
                auto selected = callbacks_.choose_input_file(title);
                if (!selected.has_value()) return;
                const auto utf8_path = selected->u8string();
                candidate.assign(reinterpret_cast<const char*>(utf8_path.data()), utf8_path.size());
            } catch (const std::exception&) {
                set_status("The local SQL file selection could not be completed.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title(title);
            chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
            chooser.options(0);
            chooser.filter("SQL source files\t*.sql\nAll files\t*");
            const int result = chooser.show();
            if (result != 0 || chooser.filename() == nullptr) return;
            candidate.assign(chooser.filename());
        }
        if (candidate.empty() || candidate.size() > kMaximumPathBytes) {
            set_status("The selected file path is empty or exceeds the supported path length.");
            return;
        }
        stored_path = candidate;
        path_input->value(safe_display(stored_path, kMaximumPathBytes).c_str());
        invalidate_stale_report();
        set_status("A local SQL file was selected. It will be read only if you start an analysis.");
    }

    [[nodiscard]] std::optional<RunSnapshot> capture_snapshot() {
        RunSnapshot snapshot;
        snapshot.operation = operation_mode();
        snapshot.input_mode = input_mode();
        snapshot.dialect = dialect_->value() == 1
            ? sql::SqlSchemaDialect::postgresql : sql::SqlSchemaDialect::sqlite;
        if (snapshot.input_mode == InputMode::pasted_text) {
            if (snapshot.operation == OperationMode::compare_snapshots) {
                snapshot.previous_text = previous_text_->value();
                snapshot.current_text = current_text_->value();
                if (snapshot.previous_text.empty() || snapshot.current_text.empty()) {
                    set_status("Paste both the previous and current schema snapshots before analysis.");
                    return std::nullopt;
                }
                if (snapshot.previous_text.size() > sql::kSqlSchemaDiffMaximumInputBytes ||
                    snapshot.current_text.size() > sql::kSqlSchemaDiffMaximumInputBytes) {
                    set_status("Each pasted schema snapshot is limited to 1 MiB.");
                    return std::nullopt;
                }
            } else {
                snapshot.migration_text = migration_text_->value();
                if (snapshot.migration_text.empty()) {
                    set_status("Paste a migration script before analysis.");
                    return std::nullopt;
                }
                if (snapshot.migration_text.size() > sql::kSqlSchemaDiffMaximumInputBytes) {
                    set_status("The migration script is limited to 1 MiB.");
                    return std::nullopt;
                }
            }
        } else if (snapshot.operation == OperationMode::compare_snapshots) {
            snapshot.previous_path = previous_path_;
            snapshot.current_path = current_path_;
            if (snapshot.previous_path.empty() || snapshot.current_path.empty()) {
                set_status("Choose both the previous and current local schema snapshot files.");
                return std::nullopt;
            }
        } else {
            snapshot.migration_path = migration_path_;
            if (snapshot.migration_path.empty()) {
                set_status("Choose a local migration SQL file.");
                return std::nullopt;
            }
        }
        return snapshot;
    }

    void start_analysis() {
        if (busy_) return;
        auto snapshot = capture_snapshot();
        if (!snapshot) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        findings_->clear();
        page_index_ = 0U;
        reveal_identifiers_->value(0);
        summary_->value("Analysis is running locally. The source text is not executed or displayed in the report.");
        detail_->value("No partial findings are shown while analysis is running.");
        views_->value(report_page_);
        set_status("Reading selected text inputs or local files, then parsing within the configured core limits.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, snapshot = std::move(*snapshot), token](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = error(nudglet::OperationErrorCode::cancelled,
                            "SQL analysis was cancelled.");
                    } else {
                        std::string previous;
                        std::string current;
                        std::string migration;
                        if (snapshot.input_mode == InputMode::pasted_text) {
                            previous = std::move(snapshot.previous_text);
                            current = std::move(snapshot.current_text);
                            migration = std::move(snapshot.migration_text);
                        } else if (snapshot.operation == OperationMode::compare_snapshots) {
                            auto previous_result = read_bounded_file(snapshot.previous_path, token);
                            if (previous_result.error.has_value()) {
                                completion.error = std::move(previous_result.error);
                            } else {
                                auto current_result = read_bounded_file(snapshot.current_path, token);
                                if (current_result.error.has_value()) {
                                    completion.error = std::move(current_result.error);
                                } else {
                                    previous = std::move(*previous_result.contents);
                                    current = std::move(*current_result.contents);
                                }
                            }
                        } else {
                            auto migration_result = read_bounded_file(snapshot.migration_path, token);
                            if (migration_result.error.has_value()) {
                                completion.error = std::move(migration_result.error);
                            } else {
                                migration = std::move(*migration_result.contents);
                            }
                        }
                        if (!completion.error.has_value() && !token.stop_requested() && !thread_stop.stop_requested()) {
                            auto result = snapshot.operation == OperationMode::compare_snapshots
                                ? sql::diff_sql_schema_snapshots(previous, current, snapshot.dialect, token)
                                : sql::analyze_sql_migration(migration, snapshot.dialect, token);
                            if (const auto* operation_error = std::get_if<nudglet::OperationError>(&result)) {
                                completion.error = *operation_error;
                            } else {
                                completion.report = std::get<sql::SqlSchemaMigrationDiffReport>(std::move(result));
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = error(nudglet::OperationErrorCode::internal_error,
                        "SQL analysis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = error(nudglet::OperationErrorCode::internal_error,
                        "SQL analysis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = error(nudglet::OperationErrorCode::cancelled,
                        "SQL analysis was cancelled. Partial findings were discarded.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy_) {
            operation_->deactivate();
            input_mode_->deactivate();
            dialect_->deactivate();
            analyze_button_->deactivate();
            cancel_button_->activate();
            clear_button_->deactivate();
            previous_text_->deactivate();
            current_text_->deactivate();
            migration_text_->deactivate();
            previous_file_button_->deactivate();
            current_file_button_->deactivate();
            migration_file_button_->deactivate();
            page_previous_->deactivate();
            page_next_->deactivate();
            findings_->deactivate();
            reveal_identifiers_->deactivate();
        } else {
            operation_->activate();
            input_mode_->activate();
            dialect_->activate();
            analyze_button_->activate();
            cancel_button_->deactivate();
            clear_button_->activate();
            previous_text_->activate();
            current_text_->activate();
            migration_text_->activate();
            previous_file_button_->activate();
            current_file_button_->activate();
            migration_file_button_->activate();
            update_mode();
            page_previous_->activate();
            page_next_->activate();
            findings_->activate();
            reveal_identifiers_->activate();
            update_page_controls();
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_.has_value()) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error.has_value()) {
            show_error(*completion->error);
            return;
        }
        if (!completion->report.has_value()) {
            set_status("SQL analysis finished without a report.");
            return;
        }
        report_ = std::move(*completion->report);
        page_index_ = 0U;
        summary_->value(build_summary().c_str());
        views_->value(report_page_);
        render_page();
        const auto unsupported = report_->unsupported_statement_count + report_->malformed_statement_count;
        set_status(unsupported == 0U
            ? "Analysis complete. Review the bounded findings and parser coverage notes."
            : "Analysis complete with unsupported or malformed SQL. Review those findings before relying on this comparison.");
    }

    void show_error(const nudglet::OperationError& operation_error) {
        switch (operation_error.code) {
        case nudglet::OperationErrorCode::cancelled:
            set_status("Analysis was cancelled. Partial findings were discarded.");
            summary_->value("No partial report is retained after cancellation.");
            break;
        case nudglet::OperationErrorCode::invalid_input:
            set_status("The input could not be parsed within the core's supported SQL limits.");
            summary_->value("No report was produced. Check the selected dialect, input size, and SQL source files.");
            break;
        case nudglet::OperationErrorCode::io_error:
            set_status("A local SQL file could not be read. The source file was not modified.");
            summary_->value("No report was produced because a selected local file could not be read.");
            break;
        case nudglet::OperationErrorCode::permission_denied:
        case nudglet::OperationErrorCode::not_found:
        case nudglet::OperationErrorCode::unsupported:
        case nudglet::OperationErrorCode::internal_error:
            set_status("SQL analysis could not produce a report.");
            summary_->value("No report was produced.");
            break;
        }
        report_.reset();
        findings_->clear();
        page_index_ = 0U;
        update_page_controls();
    }

    void set_status(std::string_view message) {
        status_->copy_label(safe_display(message, 600U).c_str());
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_.has_value() || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kFindingsPageSize - 1U) / kFindingsPageSize;
    }

    [[nodiscard]] std::string finding_label(std::size_t index) const {
        const auto& finding = report_->findings[index];
        std::string label = "#" + std::to_string(index + 1U) + "  [" +
            std::string(sql::to_string(finding.severity)) + "]  " +
            std::string(sql::to_string(finding.kind)) + "  ·  " +
            std::string(sql::to_string(finding.source)) + " " +
            std::to_string(finding.line) + ":" + std::to_string(finding.column);
        if (reveal_identifiers_->value() != 0 && !finding.location.empty()) {
            label.append("  ·  ").append(safe_display(finding.location, 180U));
        }
        return browser_safe(safe_display(label, 360U));
    }

    [[nodiscard]] std::string finding_detail(std::size_t index) const {
        const auto& finding = report_->findings[index];
        std::string detail = "Finding ";
        detail.append(std::to_string(index + 1U)).append(" of ")
            .append(std::to_string(report_->findings.size())).append("\n")
            .append("Kind: ").append(sql::to_string(finding.kind)).append("\n")
            .append("Severity: ").append(sql::to_string(finding.severity)).append("\n")
            .append("Source: ").append(sql::to_string(finding.source)).append("\n")
            .append("Location: line ").append(std::to_string(finding.line))
            .append(", column ").append(std::to_string(finding.column)).append("\n");
        if (finding.location.empty()) {
            detail.append("Object path: unavailable\n");
        } else if (reveal_identifiers_->value() != 0) {
            detail.append("Object path: ").append(safe_display(finding.location, 2U << 10U)).append("\n");
        } else {
            detail.append("Object path: hidden; reveal parsed object identifiers to view\n");
        }
        detail.append("Impact: ").append(safe_display(finding.message, 1200U));
        return detail;
    }

    [[nodiscard]] std::string build_summary() const {
        if (!report_) return "No report is available.";
        std::string summary;
        if (operation_mode() == OperationMode::compare_snapshots) {
            summary = "Compared ";
            summary.append(std::string(sql::to_string(report_->dialect))).append(" schema snapshots: previous ")
                .append(plural(report_->previous_table_count, "table")).append(" / ")
                .append(plural(report_->previous_index_count, "index")).append("; current ")
                .append(plural(report_->current_table_count, "table")).append(" / ")
                .append(plural(report_->current_index_count, "index")).append(".");
        } else {
            summary = "Analyzed one ";
            summary.append(sql::to_string(report_->dialect)).append(" migration script without applying it.");
        }
        summary.append(" ").append(plural(report_->finding_count, "finding"))
            .append("; ").append(plural(report_->potentially_destructive_count, "potentially destructive change"))
            .append("; ").append(plural(report_->unsupported_statement_count, "unsupported statement"))
            .append("; ").append(plural(report_->malformed_statement_count, "malformed statement"));
        if (report_->findings_truncated) summary.append(". Findings were truncated at the core result bound");
        summary.append(". Source SQL and object identifiers remain hidden by default.");
        return summary;
    }

    void render_page() {
        findings_->clear();
        const auto pages = page_count();
        if (pages == 0U) {
            page_status_->copy_label("No findings to review.");
            detail_->value("The parser found no supported changes or unsupported statements to report.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kFindingsPageSize;
        const auto last = std::min(report_->findings.size(), first + kFindingsPageSize);
        for (auto index = first; index < last; ++index) {
            const auto label = finding_label(index);
            findings_->add(label.c_str());
        }
        page_status_->copy_label(("Page " + std::to_string(page_index_ + 1U) + " of " +
            std::to_string(pages) + " · " + std::to_string(report_->findings.size()) + " findings").c_str());
        if (findings_->size() > 0) {
            findings_->value(1);
            detail_->value(finding_detail(first).c_str());
        }
        update_page_controls();
    }

    void update_page_controls() {
        if (!page_previous_ || !page_next_) return;
        if (!busy_ && page_index_ > 0U) page_previous_->activate();
        else page_previous_->deactivate();
        if (!busy_ && page_index_ + 1U < page_count()) page_next_->activate();
        else page_next_->deactivate();
    }

    void show_selected_finding() {
        if (busy_ || !report_) return;
        const int selected = findings_->value();
        if (selected < 1) return;
        const auto index = page_index_ * kFindingsPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        detail_->value(finding_detail(index).c_str());
    }

    void invalidate_stale_report() {
        if (busy_ || !report_) return;
        report_.reset();
        findings_->clear();
        summary_->value("Inputs or analysis options changed. Run a fresh local analysis to create a current report.");
        detail_->value("The previous report was cleared because its input or options changed.");
        page_index_ = 0U;
        update_page_controls();
        set_status("Input or options changed. The previous report was cleared.");
    }

    void clear_workspace() {
        if (busy_) return;
        previous_text_->value("");
        current_text_->value("");
        migration_text_->value("");
        previous_path_.clear();
        current_path_.clear();
        migration_path_.clear();
        previous_path_input_->value("");
        current_path_input_->value("");
        migration_path_input_->value("");
        report_.reset();
        findings_->clear();
        detail_->value("Select a finding to review its category, severity, source line, and impact summary.");
        summary_->value("No report yet. Schema objects and source locations are hidden by default; no SQL text is displayed.");
        reveal_identifiers_->value(0);
        page_index_ = 0U;
        views_->value(scope_page_);
        set_status("Pasted text, selected paths, and the in-workspace report were cleared.");
        update_page_controls();
    }

    Fl_Tabs* parent_tabs_{};
    SqlSchemaMigrationDiffWorkspaceCallbacks callbacks_;
    Fl_Group* page_{};
    Fl_Choice* operation_{};
    Fl_Choice* input_mode_{};
    Fl_Choice* dialect_{};
    Fl_Group* pasted_snapshot_group_{};
    Fl_Group* pasted_migration_group_{};
    Fl_Group* file_snapshot_group_{};
    Fl_Group* file_migration_group_{};
    Fl_Multiline_Input* previous_text_{};
    Fl_Multiline_Input* current_text_{};
    Fl_Multiline_Input* migration_text_{};
    Fl_Input* previous_path_input_{};
    Fl_Input* current_path_input_{};
    Fl_Input* migration_path_input_{};
    Fl_Button* previous_file_button_{};
    Fl_Button* current_file_button_{};
    Fl_Button* migration_file_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Tabs* views_{};
    Fl_Group* report_page_{};
    Fl_Group* scope_page_{};
    Fl_Multiline_Input* summary_{};
    Fl_Hold_Browser* findings_{};
    Fl_Button* page_previous_{};
    Fl_Button* page_next_{};
    Fl_Box* page_status_{};
    Fl_Check_Button* reveal_identifiers_{};
    Fl_Multiline_Input* detail_{};
    std::array<ActionContext, 16U> contexts_{};
    std::string previous_path_;
    std::string current_path_;
    std::string migration_path_;
    std::optional<sql::SqlSchemaMigrationDiffReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

SqlSchemaMigrationDiffWorkspace::SqlSchemaMigrationDiffWorkspace(
    Fl_Tabs& parent_tabs, SqlSchemaMigrationDiffWorkspaceCallbacks callbacks)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(callbacks))) {}

SqlSchemaMigrationDiffWorkspace::~SqlSchemaMigrationDiffWorkspace() = default;

} // namespace nudglet::desktop
