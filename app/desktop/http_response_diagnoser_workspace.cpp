// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "http_response_diagnoser_workspace.h"

#include "nudglet/diagnostics/http_response_diagnoser.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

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
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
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

namespace nudglet::desktop {
namespace {

namespace http = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kFindingsPageSize = 24U;
constexpr std::size_t kMaximumExpectedStatusBytes = 256U;
constexpr std::size_t kMaximumCorsOriginBytes = 2U * 1'024U;
constexpr std::size_t kMaximumCorsMethodBytes = 64U;
constexpr std::size_t kMaximumCorsHeadersBytes = 16U * 1'024U;
constexpr std::size_t kMaximumSelectedPathBytes = 16U * 1'024U;
constexpr std::size_t kReadBufferBytes = 16U * 1'024U;

enum class Action {
    analyze, cancel, clear, previous_page, next_page, reveal_hostname,
    choose_request_file, choose_response_file, export_report
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct InputSnapshot {
    std::string request_message;
    std::string response_message;
    std::string expected_statuses;
    std::string cors_origin;
    std::string cors_method;
    std::string cors_headers;
    std::optional<std::filesystem::path> request_file;
    std::optional<std::filesystem::path> response_file;
    int external_failure_choice{};
    int cors_mode_choice{};
};

struct Completion {
    std::optional<http::HttpResponseDiagnoserReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool is_network_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    return path.native().starts_with("//");
#endif
}

[[nodiscard]] std::optional<std::filesystem::path>
choose_local_message_file(std::string_view title, std::string& error) {
    Fl_Native_File_Chooser chooser;
    const std::string safe_title(title);
    chooser.title(safe_title.c_str());
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("HTTP message files and text\t*.{http,txt,raw}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_utf8(selected);
    if (selected_utf8.size() > kMaximumSelectedPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        const auto path = std::filesystem::u8path(selected_utf8);
        if (path.empty() || path.filename().empty() || is_network_path(path)) {
            error = "Choose an ordinary local file; network paths are not opened by this workspace.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_local_message_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                        std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled.");
    }
    if (is_network_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network paths are not opened by this workspace.");
    }
    std::error_code file_error;
    const auto status = std::filesystem::symlink_status(path, file_error);
    if (file_error) {
        const auto code = file_error == std::errc::no_such_file_or_directory
            ? nudglet::OperationErrorCode::not_found
            : file_error == std::errc::permission_denied
                ? nudglet::OperationErrorCode::permission_denied
                : nudglet::OperationErrorCode::io_error;
        return make_error(code, "Could not inspect a selected HTTP message file.");
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose an ordinary local file; symbolic links and devices are not opened.");
    }
    const auto expected_size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not read a selected HTTP message file size.");
    }
    if (expected_size > maximum_bytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "A selected HTTP message file exceeds the 2 MiB message limit.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not open a selected HTTP message file.");
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(expected_size));
    std::array<char, kReadBufferBytes> buffer{};
    while (contents.size() < maximum_bytes) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "HTTP response diagnosis was cancelled.");
        }
        const auto request_size = std::min(buffer.size(), maximum_bytes - contents.size());
        input.read(buffer.data(), static_cast<std::streamsize>(request_size));
        const auto count = input.gcount();
        if (count > 0) contents.append(buffer.data(), static_cast<std::size_t>(count));
        if (input.bad() || (input.fail() && !input.eof())) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not read a selected HTTP message file completely.");
        }
        if (input.eof()) break;
    }
    if (contents.size() == maximum_bytes) {
        char extra{};
        input.read(&extra, 1);
        if (input.gcount() != 0) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "A selected HTTP message file exceeds the 2 MiB message limit.");
        }
        if (input.bad()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not finish reading a selected HTTP message file.");
        }
    }
    if (contents.size() != static_cast<std::size_t>(expected_size)) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "A selected HTTP message file changed while it was being read.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "HTTP response diagnosis was cancelled.");
    }
    return contents;
}

[[nodiscard]] std::optional<std::filesystem::path>
choose_report_output_path(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export a redacted HTTP response report to a new JSON file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("JSON report\t*.json\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The local save picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_utf8(selected);
    if (selected_utf8.size() > kMaximumSelectedPathBytes) {
        error = "The selected output path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        const auto path = std::filesystem::u8path(selected_utf8);
        if (path.empty() || path.filename().empty() || is_network_path(path)) {
            error = "Choose a local output file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected output path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] nudglet::OperationResult<std::size_t>
write_exclusive_report_file(const std::filesystem::path& output_path, std::string_view contents) {
#if defined(_WIN32)
    HANDLE output = CreateFileW(output_path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                                    FILE_FLAG_OPEN_REPARSE_POINT,
                                nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return make_error(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                              ? nudglet::OperationErrorCode::invalid_input
                              : error == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
                                                             : nudglet::OperationErrorCode::io_error,
                          "Could not create the report without replacing an existing file.");
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(output, contents.data() + offset, request, &written, nullptr) == 0 || written != request) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (succeeded && FlushFileBuffers(output) == 0) succeeded = false;
    if (CloseHandle(output) == 0) succeeded = false;
    if (!succeeded) {
        (void)DeleteFileW(output_path.c_str());
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The complete report could not be published safely.");
    }
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int output = ::open(output_path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (output < 0) {
        const auto error = errno;
        return make_error(error == EEXIST ? nudglet::OperationErrorCode::invalid_input
                                          : error == EACCES || error == EPERM
                                                ? nudglet::OperationErrorCode::permission_denied
                                                : nudglet::OperationErrorCode::io_error,
                          "Could not create the report without replacing an existing file.");
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto written = ::write(output, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (succeeded && ::fsync(output) != 0) succeeded = false;
    if (::close(output) != 0) succeeded = false;
    if (!succeeded) {
        (void)::unlink(output_path.c_str());
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The complete report could not be published safely.");
    }
#endif
    return contents.size();
}

[[nodiscard]] nudglet::OperationResult<std::size_t>
write_new_report_file(const std::filesystem::path& output_path, std::string_view contents,
                      const std::vector<std::filesystem::path>& protected_inputs) {
    std::error_code file_error;
    for (const auto& input_path : protected_inputs) {
        file_error.clear();
        if (std::filesystem::equivalent(input_path, output_path, file_error)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The report output must not replace a selected input file.");
        }
        if (file_error != std::errc::no_such_file_or_directory && file_error) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not safely compare the report output with selected inputs.");
        }
    }
    file_error.clear();
    const auto target_status = std::filesystem::symlink_status(output_path, file_error);
    if (file_error && file_error != std::errc::no_such_file_or_directory) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not inspect the selected report output path.");
    }
    if (!file_error && target_status.type() != std::filesystem::file_type::not_found) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The report output already exists; choose a new path.");
    }
    auto parent = output_path.parent_path();
    if (parent.empty()) parent = ".";
    file_error.clear();
    if (!std::filesystem::is_directory(std::filesystem::status(parent, file_error)) || file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::invalid_input,
                          "The report output directory must already exist.");
    }

    auto cache_root = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::cache);
    if (const auto* root_error = std::get_if<nudglet::OperationError>(&cache_root)) {
        return make_error(root_error->code,
                          "A secure per-user cache directory is unavailable for private report staging.");
    }
    auto workspace_result = nudglet::platform::PrivateTemporaryWorkspace::create(
        std::get<std::filesystem::path>(std::move(cache_root)));
    if (const auto* workspace_error = std::get_if<nudglet::OperationError>(&workspace_result)) {
        return make_error(workspace_error->code, "A private report staging workspace could not be created.");
    }
    auto workspace = std::get<nudglet::platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
    auto temporary_path_result = workspace.allocate_file_path(nudglet::platform::TemporaryArtifactKind::json);
    if (const auto* path_error = std::get_if<nudglet::OperationError>(&temporary_path_result)) {
        return make_error(path_error->code, "A private report staging file could not be reserved.");
    }
    const auto temporary_path = std::get<std::filesystem::path>(std::move(temporary_path_result));
    {
        std::ofstream output(temporary_path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!output) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not create a temporary report file.");
        }
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.flush();
        if (!output) {
            output.close();
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not write the complete report file.");
        }
    }
    std::ifstream input(temporary_path, std::ios::binary);
    std::string readback(contents.size(), '\0');
    if (input && !readback.empty()) input.read(readback.data(), static_cast<std::streamsize>(readback.size()));
    const bool exact_readback = input && (readback.empty() ||
        input.gcount() == static_cast<std::streamsize>(readback.size())) && readback == contents &&
        input.peek() == std::char_traits<char>::eof();
    if (!exact_readback) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The temporary report failed exact readback verification.");
    }
    file_error.clear();
    std::filesystem::create_hard_link(temporary_path, output_path, file_error);
    if (file_error == std::errc::cross_device_link) {
        auto published = write_exclusive_report_file(output_path, contents);
        if (const auto* publish_error = std::get_if<nudglet::OperationError>(&published)) return *publish_error;
    } else if (file_error) {
        const auto code = file_error == std::errc::file_exists
            ? nudglet::OperationErrorCode::invalid_input
            : file_error == std::errc::permission_denied
                ? nudglet::OperationErrorCode::permission_denied
                : nudglet::OperationErrorCode::io_error;
        return make_error(code, "Could not publish the report without replacing an existing file.");
    }
    const auto cleanup_result = workspace.cleanup();
    if (const auto* cleanup_error = std::get_if<nudglet::OperationError>(&cleanup_result)) {
        return make_error(cleanup_error->code,
                          "The report was published, but private staging data could not be removed.");
    }
    return contents.size();
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool parse_expected_statuses(std::string_view text, std::vector<int>& statuses) {
    text = trim_ascii(text);
    if (text.empty()) return true;

    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto comma = text.find(',', start);
        const auto end = comma == std::string_view::npos ? text.size() : comma;
        const auto field = trim_ascii(text.substr(start, end - start));
        if (field.empty()) return false;
        int status{};
        const auto [parsed_end, error] = std::from_chars(field.data(), field.data() + field.size(), status);
        if (error != std::errc{} || parsed_end != field.data() + field.size() ||
            status < 100 || status > 599 || statuses.size() >= 32U) {
            return false;
        }
        statuses.push_back(status);
        if (comma == std::string_view::npos) break;
        start = comma + 1U;
    }
    return true;
}

[[nodiscard]] bool parse_comma_list(std::string_view text, std::size_t maximum_items,
                                    std::size_t maximum_item_bytes, std::vector<std::string>& items) {
    text = trim_ascii(text);
    if (text.empty()) return true;

    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto comma = text.find(',', start);
        const auto end = comma == std::string_view::npos ? text.size() : comma;
        const auto field = trim_ascii(text.substr(start, end - start));
        if (field.empty() || field.size() > maximum_item_bytes || items.size() >= maximum_items) {
            return false;
        }
        items.emplace_back(field);
        if (comma == std::string_view::npos) break;
        start = comma + 1U;
    }
    return true;
}

[[nodiscard]] bool build_options(const InputSnapshot& snapshot,
                                 http::HttpResponseDiagnoserOptions& options) {
    if (!parse_expected_statuses(snapshot.expected_statuses, options.expected_statuses)) return false;

    std::vector<std::string> headers;
    if (!parse_comma_list(snapshot.cors_headers, 64U, 256U, headers)) return false;
    if (snapshot.cors_origin.size() > kMaximumCorsOriginBytes ||
        snapshot.cors_method.size() > kMaximumCorsMethodBytes) {
        return false;
    }

    const bool has_explicit_cors_value = !snapshot.cors_origin.empty() ||
        !snapshot.cors_method.empty() || !headers.empty() || snapshot.cors_mode_choice != 0;
    if (has_explicit_cors_value) {
        http::HttpResponseCorsRequest context;
        context.origin = snapshot.cors_origin;
        if (!snapshot.cors_method.empty()) context.method = snapshot.cors_method;
        context.headers = std::move(headers);
        if (snapshot.cors_mode_choice == 1) context.preflight = true;
        options.cors_request = std::move(context);
    }
    return true;
}

[[nodiscard]] std::optional<http::HttpResponseExternalFailure>
external_failure_from_choice(int choice) noexcept {
    switch (choice) {
    case 1: return http::HttpResponseExternalFailure::tls_certificate;
    case 2: return http::HttpResponseExternalFailure::tls_protocol;
    case 3: return http::HttpResponseExternalFailure::dns_resolution;
    case 4: return http::HttpResponseExternalFailure::timeout;
    case 5: return http::HttpResponseExternalFailure::connection_refused;
    case 6: return http::HttpResponseExternalFailure::connection_reset;
    case 7: return http::HttpResponseExternalFailure::proxy;
    case 8: return http::HttpResponseExternalFailure::other_transport;
    default: return std::nullopt;
    }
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

[[nodiscard]] Fl_Input* make_input(int x, int y, int width, const char* label,
                                   std::size_t maximum_bytes) {
    make_caption(x, y, width, label);
    auto* input = new Fl_Input(x, y + 21, width, 26);
    input->maximum_size(static_cast<int>(maximum_bytes));
    return input;
}

[[nodiscard]] Fl_Multiline_Input* make_message_input(int x, int y, int width, int height,
                                                      std::size_t maximum_bytes) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    input->readonly(1);
    return input;
}

[[nodiscard]] std::string safe_error_summary(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The supplied input was declined. Check the HTTP/1.x syntax, CRLF separator, and displayed size limits.";
    case nudglet::OperationErrorCode::cancelled:
        return "Analysis was cancelled. No partial report is shown.";
    case nudglet::OperationErrorCode::internal_error:
        return "The offline diagnosis stopped after an internal processing error.";
    case nudglet::OperationErrorCode::not_found:
    case nudglet::OperationErrorCode::permission_denied:
    case nudglet::OperationErrorCode::io_error:
    case nudglet::OperationErrorCode::unsupported:
        return "The offline diagnosis could not produce a report for this input.";
    }
    return "The offline diagnosis could not produce a report for this input.";
}

} // namespace

class HttpResponseDiagnoserWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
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

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->invalidate_report_after_input_change();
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

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "HTTP Response Diagnoser");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 49,
            "Analyze pasted HTTP/1.0 or HTTP/1.1 messages or selected local files. This workspace makes no network requests and never displays raw header values, body bytes, or request/redirect paths in its report.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        analyze_button_ = make_button(left, y + 72, 180, "Analyze supplied messages", true);
        cancel_button_ = make_button(left + 190, y + 72, 90, "Cancel");
        clear_button_ = make_button(left + 290, y + 72, 110, "Clear inputs/report");
        export_report_button_ = make_button(left + 410, y + 72, 142, "Export JSON report");
        export_report_button_->deactivate();
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 562, y + 72, std::max(100, full - 562), 34,
                             "Paste messages or select local request/response files.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int views_y = y + 112;
        const int views_height = std::max(360, height - 126);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();

        input_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Input");
        input_page_->begin();
        auto* message_guide = new Fl_Box(left + 12, views_y + 29, full - 24, 43,
            "Paste complete messages including a blank-line separator, or load an ordinary local file. Selected files take precedence over matching pasted text. Each message is capped at 2 MiB; core limits are 64 KiB headers, 1 MiB body, 8 KiB lines, 256 headers, and 128 findings.");
        message_guide->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        message_guide->labelsize(11);

        const int columns_gap = 12;
        const int message_width = std::max(180, (full - 3 * columns_gap - 24) / 2);
        const int request_x = left + 12;
        const int response_x = request_x + message_width + columns_gap;
        const int file_button_y = views_y + 75;
        request_file_button_ = make_button(request_x, file_button_y, message_width,
                                           "Load request file (takes precedence)");
        response_file_button_ = make_button(response_x, file_button_y, message_width,
                                            "Load response file (takes precedence)");
        const int message_y = views_y + 105;
        const int message_height = std::max(118, std::min(230, views_height - 400));
        make_caption(request_x, message_y, message_width, "Optional pasted HTTP/1.0 or HTTP/1.1 request (2 MiB max)");
        request_message_ = make_message_input(request_x, message_y + 21, message_width, message_height,
                                              http::kHttpResponseDiagnoserMaximumMessageBytes);
        make_caption(response_x, message_y, message_width, "Pasted HTTP/1.0 or HTTP/1.1 response (2 MiB max)");
        response_message_ = make_message_input(response_x, message_y + 21, message_width, message_height,
                                               http::kHttpResponseDiagnoserMaximumMessageBytes);

        const int options_y = message_y + message_height + 30;
        const int option_gap = 12;
        const int expected_width = std::max(160, (full - 4 * option_gap - 24) / 3);
        expected_statuses_ = make_input(request_x, options_y, expected_width,
            "Expected status codes (optional, comma-separated; max 32)", kMaximumExpectedStatusBytes);
        make_caption(request_x + expected_width + option_gap, options_y, expected_width,
                     "Caller-reported transport observation (optional)");
        external_failure_ = new Fl_Choice(request_x + expected_width + option_gap,
                                          options_y + 21, expected_width, 26);
        external_failure_->add("None supplied");
        external_failure_->add("TLS certificate failure");
        external_failure_->add("TLS protocol failure");
        external_failure_->add("DNS resolution failure");
        external_failure_->add("Timeout");
        external_failure_->add("Connection refused");
        external_failure_->add("Connection reset");
        external_failure_->add("Proxy failure");
        external_failure_->add("Other transport failure");
        external_failure_->value(0);
        auto* failure_note = new Fl_Box(request_x + 2 * (expected_width + option_gap), options_y + 4,
            expected_width, 44, "This is caller-provided context only. The workspace does not verify TLS, DNS, or connectivity.");
        failure_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        failure_note->labelsize(10);

        const int cors_y = options_y + 62;
        const int cors_origin_width = std::max(160, (full - 5 * option_gap - 24) / 4);
        const int cors_method_width = std::max(110, (full - 5 * option_gap - 24) / 5);
        const int cors_headers_width = std::max(160, full - cors_origin_width - cors_method_width - 3 * option_gap - 24 - 150);
        cors_origin_ = make_input(request_x, cors_y, cors_origin_width,
            "CORS Origin context (optional)", kMaximumCorsOriginBytes);
        cors_method_ = make_input(request_x + cors_origin_width + option_gap, cors_y, cors_method_width,
            "CORS method override", kMaximumCorsMethodBytes);
        cors_headers_ = make_input(request_x + cors_origin_width + cors_method_width + 2 * option_gap,
            cors_y, cors_headers_width, "CORS header names, comma-separated (max 64)", kMaximumCorsHeadersBytes);
        make_caption(request_x + cors_origin_width + cors_method_width + cors_headers_width + 3 * option_gap,
                     cors_y, 150, "CORS interpretation");
        cors_mode_ = new Fl_Choice(request_x + cors_origin_width + cors_method_width + cors_headers_width + 3 * option_gap,
                                   cors_y + 21, 150, 26);
        cors_mode_->add("Infer from request");
        cors_mode_->add("Preflight");
        cors_mode_->value(0);
        auto* cors_note = new Fl_Box(request_x, cors_y + 53, full - 24, 38,
            "CORS checks require an Origin supplied here or parsed from the optional request. Other blank fields may be derived from request text; context values are not copied into the report.");
        cors_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        cors_note->labelsize(10);
        input_page_->end();

        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Review");
        report_page_->begin();
        summary_ = make_readonly_text(left + 12, views_y + 30, full - 24, 112);
        summary_->value("No report yet. Paste or load local HTTP messages to create a redacted report.");
        findings_ = new Fl_Hold_Browser(left + 12, views_y + 151, full - 24,
                                        std::max(90, views_height - 356));
        findings_->textsize(12);
        findings_->callback(finding_callback, this);
        previous_button_ = make_button(left + 12, views_y + views_height - 194, 120, "Previous page");
        next_button_ = make_button(left + 142, views_y + views_height - 194, 120, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 274, views_y + views_height - 194,
                                  std::max(100, full - 300), 31, "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        reveal_hostname_ = new Fl_Check_Button(left + 12, views_y + views_height - 157,
            std::max(180, (full - 24) / 2), 22, "Reveal safe redirect hosts while reviewing");
        reveal_hostname_->value(0);
        include_hostnames_on_export_ = new Fl_Check_Button(left + 12 + std::max(180, (full - 24) / 2),
            views_y + views_height - 157, std::max(180, (full - 24) / 2), 22,
            "Include redirect hostnames in exported JSON");
        include_hostnames_on_export_->value(0);
        detail_ = make_readonly_text(left + 12, views_y + views_height - 130, full - 24, 118);
        detail_->value("Select a finding. Header values, bodies, request targets, redirect paths, queries, and fragments are not shown.");
        report_page_->end();
        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(analyze_button_, Action::analyze, 0U);
        bind(cancel_button_, Action::cancel, 1U);
        bind(clear_button_, Action::clear, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        contexts_[5] = ActionContext{this, Action::reveal_hostname};
        reveal_hostname_->callback(action_callback, &contexts_[5]);
        request_message_->callback(input_changed_callback, this);
        response_message_->callback(input_changed_callback, this);
        expected_statuses_->callback(input_changed_callback, this);
        external_failure_->callback(input_changed_callback, this);
        cors_origin_->callback(input_changed_callback, this);
        cors_method_->callback(input_changed_callback, this);
        cors_headers_->callback(input_changed_callback, this);
        cors_mode_->callback(input_changed_callback, this);
        bind(request_file_button_, Action::choose_request_file, 6U);
        bind(response_file_button_, Action::choose_response_file, 7U);
        bind(export_report_button_, Action::export_report, 8U);
    }

    void set_status(std::string_view message) {
        const auto safe = message.substr(0U, 1024U);
        status_->copy_label(std::string(safe).c_str());
    }

    void invalidate_report_after_input_change() {
        if (busy_ || !report_) return;
        report_.reset();
        export_report_button_->deactivate();
        findings_->clear();
        page_index_ = 0U;
        summary_->value("Input changed. Analyze again to create an up-to-date local report.");
        detail_->value("No report is available for the current input values.");
        views_->value(input_page_);
        set_status("Input changed. The previous report was cleared; analyze again before exporting.");
        update_page_controls();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            analyze_button_->deactivate();
            cancel_button_->activate();
            clear_button_->deactivate();
            request_file_button_->deactivate();
            response_file_button_->deactivate();
            export_report_button_->deactivate();
            request_message_->deactivate();
            response_message_->deactivate();
            expected_statuses_->deactivate();
            external_failure_->deactivate();
            cors_origin_->deactivate();
            cors_method_->deactivate();
            cors_headers_->deactivate();
            cors_mode_->deactivate();
            findings_->deactivate();
            reveal_hostname_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
        } else {
            analyze_button_->activate();
            cancel_button_->deactivate();
            clear_button_->activate();
            request_file_button_->activate();
            response_file_button_->activate();
            if (report_) export_report_button_->activate();
            request_message_->activate();
            response_message_->activate();
            expected_statuses_->activate();
            external_failure_->activate();
            cors_origin_->activate();
            cors_method_->activate();
            cors_headers_->activate();
            cors_mode_->activate();
            findings_->activate();
            reveal_hostname_->activate();
            update_page_controls();
        }
    }

    [[nodiscard]] InputSnapshot capture_inputs() const {
        InputSnapshot snapshot;
        snapshot.request_message = request_message_->value();
        snapshot.response_message = response_message_->value();
        snapshot.expected_statuses = expected_statuses_->value();
        snapshot.cors_origin = cors_origin_->value();
        snapshot.cors_method = cors_method_->value();
        snapshot.cors_headers = cors_headers_->value();
        snapshot.request_file = request_file_;
        snapshot.response_file = response_file_;
        snapshot.external_failure_choice = external_failure_->value();
        snapshot.cors_mode_choice = cors_mode_->value();
        return snapshot;
    }

    void analyze() {
        if (busy_) return;
        auto snapshot = capture_inputs();
        if ((!snapshot.request_file && snapshot.request_message.size() > http::kHttpResponseDiagnoserMaximumMessageBytes) ||
            (!snapshot.response_file && snapshot.response_message.size() > http::kHttpResponseDiagnoserMaximumMessageBytes)) {
            set_status("A request or response exceeds the 2 MiB message limit. Shorten the supplied text.");
            return;
        }
        if (!snapshot.response_file && snapshot.response_message.empty() && snapshot.external_failure_choice == 0) {
            set_status("Supply a raw response or choose a caller-reported TLS/transport observation.");
            return;
        }
        if (snapshot.cors_origin.size() > kMaximumCorsOriginBytes ||
            snapshot.cors_method.size() > kMaximumCorsMethodBytes ||
            snapshot.cors_headers.size() > kMaximumCorsHeadersBytes) {
            set_status("A CORS context field exceeds its displayed size limit.");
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
        export_report_button_->deactivate();
        page_index_ = 0U;
        findings_->clear();
        summary_->value("Processing supplied text or selected local files. No network request is made and source files are never changed.");
        detail_->value("The report will contain redacted diagnostic findings only.");
        views_->value(report_page_);
        set_status("Analyzing supplied message text or selected local files.");
        set_busy(true);

        try {
            worker_ = std::jthread([this, snapshot = std::move(snapshot), token](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                            "HTTP response diagnosis was cancelled.");
                    } else {
                        if (snapshot.request_file) {
                            auto loaded = read_local_message_file(
                                *snapshot.request_file, http::kHttpResponseDiagnoserMaximumMessageBytes, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                                completion.error = *error;
                            } else {
                                snapshot.request_message = std::get<std::string>(std::move(loaded));
                            }
                        }
                        if (!completion.error && snapshot.response_file) {
                            auto loaded = read_local_message_file(
                                *snapshot.response_file, http::kHttpResponseDiagnoserMaximumMessageBytes, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                                completion.error = *error;
                            } else {
                                snapshot.response_message = std::get<std::string>(std::move(loaded));
                            }
                        }
                        http::HttpResponseDiagnoserOptions options;
                        if (!completion.error && !build_options(snapshot, options)) {
                            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                "The expected status or CORS context is invalid or exceeds a core limit.");
                        } else if (!completion.error) {
                            const auto request_view = snapshot.request_message.empty()
                                ? std::optional<std::string_view>{}
                                : std::optional<std::string_view>{snapshot.request_message};
                            const auto external_failure =
                                external_failure_from_choice(snapshot.external_failure_choice);
                            const http::HttpResponseDiagnoserInput input{
                                request_view, snapshot.response_message, external_failure};
                            auto result = http::diagnose_http_response(input, options, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                                completion.error = *error;
                            } else {
                                completion.report = std::get<http::HttpResponseDiagnoserReport>(std::move(result));
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "HTTP response diagnosis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "HTTP response diagnosis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "HTTP response diagnosis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
        }
    }

    void choose_message_file(bool request) {
        if (busy_) return;
        std::string error;
        auto selected = choose_local_message_file(
            request ? "Choose a local HTTP request message" : "Choose a local HTTP response message", error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (request) request_file_ = std::move(*selected);
        else response_file_ = std::move(*selected);
        report_.reset();
        export_report_button_->deactivate();
        findings_->clear();
        page_index_ = 0U;
        summary_->value("No report yet. Analyze the selected local request/response file and any pasted companion message.");
        detail_->value("Selected files take precedence over the corresponding pasted text. Source files are read only and are not retained in the report.");
        views_->value(input_page_);
        set_status(request
            ? "A local request file is selected. It takes precedence over pasted request text and will not be changed."
            : "A local response file is selected. It takes precedence over pasted response text and will not be changed.");
        update_page_controls();
    }

    void export_report() {
        if (busy_ || !report_) return;
        std::string error;
        const auto output_path = choose_report_output_path(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!output_path) return;

        std::string report_json;
        std::vector<std::filesystem::path> protected_inputs;
        if (request_file_) protected_inputs.push_back(*request_file_);
        if (response_file_) protected_inputs.push_back(*response_file_);
        try {
            report_json = http::serialize_http_response_diagnoser_report_json(
                *report_, include_hostnames_on_export_->value() != 0);
            report_json.push_back('\n');
        } catch (const std::exception&) {
            set_status("The report could not be prepared for export.");
            return;
        }
        auto result = write_new_report_file(*output_path, report_json, protected_inputs);
        if (const auto* write_error = std::get_if<nudglet::OperationError>(&result)) {
            set_status(safe_error_summary(write_error->code));
            return;
        }
        const auto bytes = std::get<std::size_t>(result);
        set_status("Exported a redacted JSON report to a new file (" + std::to_string(bytes) +
                   " bytes). Message contents and header values are omitted.");
    }

    void clear_inputs() {
        if (busy_) return;
        request_message_->value("");
        response_message_->value("");
        request_file_.reset();
        response_file_.reset();
        expected_statuses_->value("");
        external_failure_->value(0);
        cors_origin_->value("");
        cors_method_->value("");
        cors_headers_->value("");
        cors_mode_->value(0);
        report_.reset();
        export_report_button_->deactivate();
        findings_->clear();
        page_index_ = 0U;
        summary_->value("No report yet. Paste or load local HTTP messages to create a redacted report.");
        detail_->value("Select a finding. Header values, bodies, request targets, redirect paths, queries, and fragments are not shown.");
        views_->value(input_page_);
        set_status("Pasted messages, selected files, context, and report were cleared from the workspace.");
        update_page_controls();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::analyze:
            analyze();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The local analysis is stopping; no partial report will be shown.");
            }
            break;
        case Action::clear:
            clear_inputs();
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
        case Action::reveal_hostname:
            show_selected_finding();
            break;
        case Action::choose_request_file:
            choose_message_file(true);
            break;
        case Action::choose_response_file:
            choose_message_file(false);
            break;
        case Action::export_report:
            export_report();
            break;
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kFindingsPageSize - 1U) / kFindingsPageSize;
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
        const auto first = page_index_ * kFindingsPageSize + 1U;
        const auto last = std::min(report_->findings.size(), first + kFindingsPageSize - 1U);
        const auto label = "Showing findings " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size());
        page_status_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string finding_label(std::size_t index) const {
        if (!report_ || index >= report_->findings.size()) return {};
        const auto& finding = report_->findings[index];
        std::string label = "#" + std::to_string(index + 1U) + "  [";
        label.append(http::to_string(finding.severity)).append("]  ");
        label.append(http::to_string(finding.kind));
        return label;
    }

    void render_page() {
        findings_->clear();
        if (!report_) {
            detail_->value("No report is available.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kFindingsPageSize;
        const auto last = std::min(report_->findings.size(), first + kFindingsPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = finding_label(index);
            findings_->add(label.c_str());
        }
        findings_->value(0);
        if (report_->findings.empty()) {
            detail_->value("No diagnostic findings were emitted. Review the summary and the exact scope before drawing conclusions.");
        } else {
            detail_->value("Select a finding to review its safe status, header-name, byte-count, or redirect summary metadata.");
        }
        update_page_controls();
    }

    [[nodiscard]] std::string finding_detail(std::size_t index) const {
        if (!report_ || index >= report_->findings.size()) return "No finding is selected.";
        const auto& finding = report_->findings[index];
        std::string detail = "Finding #" + std::to_string(index + 1U) + " of " +
            std::to_string(report_->findings.size()) + "\nKind: ";
        detail.append(http::to_string(finding.kind));
        detail.append("\nSeverity: ").append(http::to_string(finding.severity));
        if (finding.status_code) detail.append("\nHTTP status: ").append(std::to_string(*finding.status_code));
        if (finding.header_name) detail.append("\nHeader name: ").append(*finding.header_name);
        if (finding.expected_bytes) detail.append("\nExpected bytes: ").append(std::to_string(*finding.expected_bytes));
        if (finding.observed_bytes) detail.append("\nObserved bytes: ").append(std::to_string(*finding.observed_bytes));
        detail.append("\n").append(finding.detail);

        if (finding.safe_location) {
            const auto& location = *finding.safe_location;
            detail.append("\n\nRedirect target summary (path, query, fragment, and user-info content are omitted):");
            detail.append("\nAbsolute: ").append(location.absolute ? "yes" : "no");
            if (location.scheme) detail.append("\nScheme: ").append(*location.scheme);
            if (reveal_hostname_->value() != 0 && location.host) {
                detail.append("\nHost: ").append(*location.host);
            } else if (location.host) {
                detail.append("\nHost: hidden; use the review checkbox to reveal this safe hostname.");
            }
            if (location.port) detail.append("\nPort: ").append(std::to_string(*location.port));
            detail.append("\nPath segment count: ").append(std::to_string(location.path_segment_count));
            detail.append("\nQuery present: ").append(location.has_query ? "yes" : "no");
            detail.append("\nFragment present: ").append(location.has_fragment ? "yes" : "no");
        }
        return detail;
    }

    void show_selected_finding() {
        if (!report_ || busy_) return;
        const int selected = findings_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kFindingsPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        detail_->value(finding_detail(index).c_str());
    }

    [[nodiscard]] std::string summary_text(const http::HttpResponseDiagnoserReport& report) const {
        std::string text = "Offline diagnosis: network access performed: ";
        text.append(report.network_access_performed ? "yes (unexpected core state)" : "no");
        if (report.response_version) {
            text.append("\nSupplied response: ").append(*report.response_version);
            if (report.response_status) text.append(" status ").append(std::to_string(*report.response_status));
        } else {
            text.append("\nNo HTTP response text was supplied; the report contains only caller-reported transport context.");
        }
        if (report.request_method) {
            text.append("\nParsed request method: ").append(*report.request_method);
        }
        if (report.response_version) {
            text.append("\nResponse headers: ").append(std::to_string(report.response_header_count));
            text.append("; supplied response body bytes: ").append(std::to_string(report.response_body_bytes));
            text.append(" (includes transfer-coding framing when supplied).");
        }
        text.append("\nFindings: ").append(std::to_string(report.finding_count));
        text.append(" total; ").append(std::to_string(report.findings.size())).append(" available for review.");
        if (report.findings_truncated) {
            text.append(" The core finding limit was reached; some findings are omitted.");
        } else {
            text.append(" No findings were omitted by the core finding limit.");
        }
        text.append("\nScope: supplied HTTP/1.0 or HTTP/1.1 text, optional caller-reported transport result, configured expected status, and optional CORS context. CORS checks require an Origin from explicit context or parsed request headers.");
        text.append("\nThis is a local syntax/consistency review, not a live server check. HTTP/2/3, remote behavior, TLS/DNS verification, browser enforcement, and automatic retries are not assessed.");
        text.append("\nThe report omits header values, response bytes, request target paths, redirect path/query/fragment contents, and CORS Origin values. Pasted input remains visible in the Input tab until cleared.");
        return text;
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            report_.reset();
            findings_->clear();
            const auto safe_summary = safe_error_summary(completed->error->code);
            summary_->value(safe_summary.c_str());
            detail_->value("No report was produced. Supplied text is not included in this error display.");
            set_status(safe_summary);
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            findings_->clear();
            summary_->value("No report was produced.");
            detail_->value("No partial analysis is shown.");
            set_status("The offline diagnosis produced no report.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        export_report_button_->activate();
        summary_->value(summary_text(*report_).c_str());
        if (report_->findings_truncated) {
            set_status("Diagnosis completed under core limits, but some findings were omitted by its 128-finding cap.");
        } else {
            set_status("Diagnosis completed from the supplied evidence only. No network request was made.");
        }
        render_page();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* input_page_{};
    Fl_Group* report_page_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* request_file_button_{};
    Fl_Button* response_file_button_{};
    Fl_Button* export_report_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Multiline_Input* request_message_{};
    Fl_Multiline_Input* response_message_{};
    Fl_Input* expected_statuses_{};
    Fl_Choice* external_failure_{};
    Fl_Input* cors_origin_{};
    Fl_Input* cors_method_{};
    Fl_Input* cors_headers_{};
    Fl_Choice* cors_mode_{};
    Fl_Hold_Browser* findings_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* detail_{};
    Fl_Check_Button* reveal_hostname_{};
    Fl_Check_Button* include_hostnames_on_export_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    std::array<ActionContext, 9U> contexts_{};
    std::optional<http::HttpResponseDiagnoserReport> report_;
    std::optional<std::filesystem::path> request_file_;
    std::optional<std::filesystem::path> response_file_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

HttpResponseDiagnoserWorkspace::HttpResponseDiagnoserWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

HttpResponseDiagnoserWorkspace::~HttpResponseDiagnoserWorkspace() = default;

} // namespace nudglet::desktop
