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

#include "submission_package_validator_workspace.h"

#include "nudglet/diagnostics/submission_package_validator.h"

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
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

namespace nudglet::desktop {
namespace {

namespace validator = nudglet::diagnostics;
using Json = nlohmann::json;

constexpr std::size_t kMaximumRequirementsFileBytes = 1U << 20U;
constexpr std::size_t kReviewPageSize = 30U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
constexpr std::size_t kMaximumPasswordBytes = validator::kSubmissionValidatorMaximumPasswordBytes;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action {
    choose_package, choose_requirements, choose_password_file, clear_password_file,
    validate, cancel, previous_page, next_page
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<validator::SubmissionPackageReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string safe_display(std::string_view input) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(input.size());
    for (std::size_t offset = 0U; offset < input.size();) {
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7FU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0FU]);
            ++offset;
            continue;
        }
        if (byte == '@') {
            result.append("\\x40");
            ++offset;
            continue;
        }
        struct HiddenSequence { std::string_view utf8; std::string_view label; };
        static constexpr std::array<HiddenSequence, 13U> hidden{{
            {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
            {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
            {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
            {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
            {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
            {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
            {"\xE2\x81\xA9", "\\u2069"},
        }};
        bool escaped = false;
        for (const auto& sequence : hidden) {
            if (sequence.utf8.size() <= input.size() - offset &&
                input.substr(offset, sequence.utf8.size()) == sequence.utf8) {
                result.append(sequence.label);
                offset += sequence.utf8.size();
                escaped = true;
                break;
            }
        }
        if (!escaped) result.push_back(input[offset++]);
    }
    return result;
}

template <typename Integer>
[[nodiscard]] bool parse_integer(const Fl_Input& input, Integer minimum, Integer maximum,
                                 Integer& output) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    Integer value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < minimum || value > maximum) {
        return false;
    }
    output = value;
    return true;
}

[[nodiscard]] bool has_only_keys(const Json& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    for (auto iterator = value.begin(); iterator != value.end(); ++iterator) {
        if (std::find(allowed.begin(), allowed.end(), iterator.key()) == allowed.end()) return false;
    }
    return true;
}

[[nodiscard]] bool read_unsigned(const Json& value, std::uint64_t& output) {
    if (!value.is_number_unsigned() && !value.is_number_integer()) return false;
    try {
        if (value.is_number_integer() && !value.is_number_unsigned() && value.get<std::int64_t>() < 0) return false;
        output = value.get<std::uint64_t>();
        return true;
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] bool read_size(const Json& value, std::size_t& output) {
    std::uint64_t parsed{};
    if (!read_unsigned(value, parsed) || parsed > std::numeric_limits<std::size_t>::max()) return false;
    output = static_cast<std::size_t>(parsed);
    return true;
}

[[nodiscard]] bool read_number(const Json& value, double& output) {
    if (!value.is_number()) return false;
    try {
        output = value.get<double>();
        return std::isfinite(output);
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] std::optional<std::string> read_requirements_file(const std::filesystem::path& path) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(status)) return std::nullopt;
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size > kMaximumRequirementsFileBytes) return std::nullopt;

    std::ifstream input(path, std::ios::binary);
    if (!input) return std::nullopt;
    std::string contents;
    contents.reserve(static_cast<std::size_t>(size));
    std::array<char, 8192U> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) {
            const auto chunk_size = static_cast<std::size_t>(count);
            if (chunk_size > kMaximumRequirementsFileBytes - contents.size()) return std::nullopt;
            contents.append(buffer.data(), chunk_size);
        }
    }
    if (!input.eof()) return std::nullopt;
    return contents;
}

[[nodiscard]] std::optional<validator::SubmissionPackageOptions>
parse_requirements(std::string_view text, validator::SubmissionPackageOptions options, std::string& error) {
    Json specification;
    try {
        specification = Json::parse(text.begin(), text.end());
    } catch (const Json::exception&) {
        error = "The selected requirements file is not valid JSON.";
        return std::nullopt;
    }

    bool valid = has_only_keys(specification, {"files", "report_unlisted_files"}) &&
        specification.contains("files") && specification["files"].is_array() &&
        !specification["files"].empty() &&
        specification["files"].size() <= validator::kSubmissionValidatorMaximumRequirements;
    if (valid && specification.contains("report_unlisted_files")) {
        valid = specification["report_unlisted_files"].is_boolean();
        if (valid) options.report_unlisted_files = specification["report_unlisted_files"].get<bool>();
    }

    if (valid) {
        for (const auto& file_spec : specification["files"]) {
            validator::SubmissionFileRequirement requirement;
            if (!has_only_keys(file_spec, {"path", "max_size_bytes", "extensions", "format", "mime",
                                           "require_unencrypted", "page_size_points", "minimum_signatures",
                                           "required_attachments", "page_size_tolerance_points"}) ||
                !file_spec.contains("path") || !file_spec["path"].is_string()) {
                valid = false;
                break;
            }
            requirement.relative_path = file_spec["path"].get<std::string>();
            if (file_spec.contains("max_size_bytes") &&
                !read_unsigned(file_spec["max_size_bytes"], requirement.maximum_size_bytes)) {
                valid = false;
                break;
            }
            if (file_spec.contains("extensions")) {
                const auto& extensions = file_spec["extensions"];
                if (!extensions.is_array() || extensions.size() > 32U) { valid = false; break; }
                for (const auto& extension : extensions) {
                    if (!extension.is_string()) { valid = false; break; }
                    requirement.expected_extensions.push_back(extension.get<std::string>());
                }
                if (!valid) break;
            }
            if (file_spec.contains("format")) {
                if (!file_spec["format"].is_string()) { valid = false; break; }
                requirement.expected_format_name = file_spec["format"].get<std::string>();
            }
            if (file_spec.contains("mime")) {
                if (!file_spec["mime"].is_string()) { valid = false; break; }
                requirement.declared_mime_type = file_spec["mime"].get<std::string>();
            }
            if (file_spec.contains("require_unencrypted")) {
                if (!file_spec["require_unencrypted"].is_boolean()) { valid = false; break; }
                requirement.require_unencrypted = file_spec["require_unencrypted"].get<bool>();
            }
            if (file_spec.contains("page_size_points")) {
                const auto& dimensions = file_spec["page_size_points"];
                if (!has_only_keys(dimensions, {"width", "height"}) || !dimensions.contains("width") ||
                    !dimensions.contains("height")) { valid = false; break; }
                auto& page_size = requirement.required_page_size.emplace();
                if (!read_number(dimensions["width"], page_size.width_points) ||
                    !read_number(dimensions["height"], page_size.height_points)) { valid = false; break; }
            }
            if (file_spec.contains("page_size_tolerance_points") &&
                !read_number(file_spec["page_size_tolerance_points"], requirement.page_size_tolerance_points)) {
                valid = false;
                break;
            }
            if (file_spec.contains("minimum_signatures") &&
                !read_size(file_spec["minimum_signatures"], requirement.minimum_signatures)) {
                valid = false;
                break;
            }
            if (file_spec.contains("required_attachments")) {
                const auto& attachments = file_spec["required_attachments"];
                if (!attachments.is_array() ||
                    attachments.size() > validator::kSubmissionValidatorMaximumAttachments) { valid = false; break; }
                for (const auto& attachment : attachments) {
                    if (!attachment.is_string()) { valid = false; break; }
                    requirement.required_attachment_names.push_back(attachment.get<std::string>());
                }
                if (!valid) break;
            }
            options.requirements.push_back(std::move(requirement));
        }
    }
    if (!valid) {
        error = "The requirements file does not match the supported submission checklist format.";
        return std::nullopt;
    }
    return options;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void wipe_password(std::string& password) noexcept {
    volatile char* data = password.data();
    for (std::size_t index = 0U; index < password.size(); ++index) data[index] = '\0';
    password.clear();
}

[[nodiscard]] bool read_submission_password_file(const std::filesystem::path& path,
                                                 std::stop_token cancellation,
                                                 std::string& password) {
    wipe_password(password);
    if (path.empty() || cancellation.stop_requested()) return false;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool regular = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(file, &info) != 0 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= kMaximumPasswordBytes;
    if (!regular) {
        CloseHandle(file);
        return false;
    }
    try {
        password.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        return false;
    }
    std::size_t offset = 0U;
    while (offset < password.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            wipe_password(password);
            return false;
        }
        DWORD amount = 0U;
        const auto request = static_cast<DWORD>(std::min<std::size_t>(password.size() - offset, 1U << 20U));
        if (!ReadFile(file, password.data() + offset, request, &amount, nullptr) || amount == 0U) {
            CloseHandle(file);
            wipe_password(password);
            return false;
        }
        offset += amount;
    }
    LARGE_INTEGER final_size{};
    const bool unchanged = GetFileSizeEx(file, &final_size) != 0 && final_size.QuadPart == size.QuadPart;
    CloseHandle(file);
    if (!unchanged) {
        wipe_password(password);
        return false;
    }
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) return false;
    struct stat info {};
    if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        static_cast<unsigned long long>(info.st_size) > kMaximumPasswordBytes) {
        ::close(file);
        return false;
    }
    try {
        password.resize(static_cast<std::size_t>(info.st_size));
    } catch (...) {
        ::close(file);
        return false;
    }
    std::size_t offset = 0U;
    while (offset < password.size()) {
        if (cancellation.stop_requested()) {
            ::close(file);
            wipe_password(password);
            return false;
        }
        const auto amount = ::read(file, password.data() + offset, password.size() - offset);
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) {
            ::close(file);
            wipe_password(password);
            return false;
        }
        offset += static_cast<std::size_t>(amount);
    }
    struct stat final_info {};
    const bool unchanged = ::fstat(file, &final_info) == 0 && final_info.st_size == info.st_size;
    ::close(file);
    if (!unchanged) {
        wipe_password(password);
        return false;
    }
#endif
    if (cancellation.stop_requested()) {
        wipe_password(password);
        return false;
    }
    while (!password.empty() && (password.back() == '\n' || password.back() == '\r')) password.pop_back();
    if (password.empty() || password.size() > kMaximumPasswordBytes ||
        password.find('\0') != std::string::npos) {
        wipe_password(password);
        return false;
    }
    return true;
}

} // namespace

class SubmissionPackageValidatorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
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
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->clear_report("Inputs changed. Run validation again to review the selected package.");
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[index]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(100, width - 44);
        constexpr int gap = 10;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Submission Package Validator");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 34, full, 36,
            "Validate a selected local package against a bounded JSON checklist. The scan is read-only and rejects symbolic-link entries. Requested PDF checks use local qpdf structure inspection, including bounded decoded-content and page-tree checks for embedded PDF attachments; unsupported or incomplete evidence stays unavailable.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 73, full, "Package directory");
        package_input_ = new Fl_Input(left, y + 94, full - 180, 30);
        package_input_->textsize(12);
        package_input_->maximum_size(16'384);
        package_input_->when(FL_WHEN_CHANGED);
        package_input_->callback(changed_callback, this);
        package_button_ = make_button(left + full - 168, y + 93, 168, "Choose directory...");

        make_caption(left, y + 129, full, "Requirements file (UTF-8 JSON, maximum 1 MiB)");
        requirements_input_ = new Fl_Input(left, y + 150, full - 416, 30);
        requirements_input_->textsize(12);
        requirements_input_->maximum_size(16'384);
        requirements_input_->when(FL_WHEN_CHANGED);
        requirements_input_->callback(changed_callback, this);
        requirements_button_ = make_button(left + full - 406, y + 149, 158, "Choose checklist...");
        password_file_button_ = make_button(left + full - 238, y + 149, 174, "Choose PDF password file...");
        clear_password_file_button_ = make_button(left + full - 56, y + 149, 56, "Clear");
        clear_password_file_button_->deactivate();

        const int row1 = y + 190;
        const int field_width = (full - gap * 3) / 4;
        make_caption(left, row1, field_width, "Maximum entries");
        entries_input_ = make_limit_input(left, row1 + 20, field_width, "100000", 8);
        const int x2 = left + field_width + gap;
        make_caption(x2, row1, field_width, "Maximum depth");
        depth_input_ = make_limit_input(x2, row1 + 20, field_width, "64", 3);
        const int x3 = x2 + field_width + gap;
        make_caption(x3, row1, field_width, "Maximum file bytes");
        file_bytes_input_ = make_limit_input(x3, row1 + 20, field_width, "8589934592", 20);
        const int x4 = x3 + field_width + gap;
        make_caption(x4, row1, field_width, "Maximum total bytes");
        total_bytes_input_ = make_limit_input(x4, row1 + 20, field_width, "274877906944", 20);

        const int row2 = y + 242;
        make_caption(left, row2, field_width, "Maximum findings");
        findings_input_ = make_limit_input(left, row2 + 20, field_width, "20000", 8);
        make_caption(x2, row2, field_width, "Maximum path bytes");
        path_bytes_input_ = make_limit_input(x2, row2 + 20, field_width, "4096", 8);
        make_caption(x3, row2, field_width, "Document page limit");
        pages_input_ = make_limit_input(x3, row2 + 20, field_width, "10000", 8);
        make_caption(x4, row2, field_width, "Embedded attachment limit");
        attachments_input_ = make_limit_input(x4, row2 + 20, field_width, "1000", 8);

        const int row3 = y + 294;
        const int final_field_width = (full - gap) / 2;
        make_caption(left, row3, final_field_width, "Attachment name byte limit");
        attachment_name_bytes_input_ = make_limit_input(left, row3 + 20, final_field_width, "4096", 8);
        report_unlisted_ = new Fl_Check_Button(left + final_field_width + gap, row3 + 24,
                                                final_field_width, 24, "Report files not listed by the checklist");
        report_unlisted_->value(0);
        report_unlisted_->callback(changed_callback, this);

        validate_button_ = make_button(left, y + 338, 184, "Run read-only validation", true);
        cancel_button_ = make_button(left + 194, y + 338, 102, "Cancel scan");
        cancel_button_->deactivate();
        previous_button_ = make_button(left + 306, y + 338, 106, "Previous page");
        previous_button_->deactivate();
        next_button_ = make_button(left + 422, y + 338, 106, "Next page");
        next_button_->deactivate();
        status_ = new Fl_Box(left + 540, y + 338, std::max(100, full - 540), 34,
                             "Choose a package and checklist to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Box(left, y + 376, full, 38,
                              "No report yet. The selected package will remain untouched.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);
        make_caption(left, y + 415, full, "Coverage and readiness details");
        coverage_ = new Fl_Multiline_Input(left, y + 435, full, 74);
        coverage_->textsize(11);
        coverage_->readonly(1);
        coverage_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        coverage_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        coverage_->value("No readiness report is available.");

        make_caption(left, y + 514, full, "Findings — select a row for full detail");
        findings_browser_ = new Fl_Hold_Browser(left, y + 534, full, 120);
        findings_browser_->textsize(11);
        findings_browser_->callback(findings_callback, this);
        make_caption(left, y + 659, full, "Selected finding");
        details_ = new Fl_Multiline_Input(left, y + 679, full, std::max(80, height - 701));
        details_->textsize(11);
        details_->readonly(1);
        details_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        details_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        details_->value("No findings are displayed until a package is validated.");

        bind(package_button_, Action::choose_package, 0U);
        bind(requirements_button_, Action::choose_requirements, 1U);
        bind(validate_button_, Action::validate, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        bind(password_file_button_, Action::choose_password_file, 6U);
        bind(clear_password_file_button_, Action::clear_password_file, 7U);
        page_->end();
        parent_tabs_->end();
    }

    Fl_Input* make_limit_input(int x, int y, int width, const char* value, int maximum_size) {
        auto* input = new Fl_Input(x, y, width, 28);
        input->value(value);
        input->maximum_size(maximum_size);
        input->when(FL_WHEN_CHANGED);
        input->callback(changed_callback, this);
        input->textsize(12);
        return input;
    }

    void set_status(std::string_view text) {
        const std::string copy(text);
        status_->copy_label(copy.c_str());
    }

    void clear_report(std::string_view reason) {
        if (busy_) return;
        report_.reset();
        page_index_ = 0U;
        findings_browser_->clear();
        previous_button_->deactivate();
        next_button_->deactivate();
        summary_->copy_label("No current report. The previous result was cleared after an input or limit change.");
        coverage_->value(std::string(reason).c_str());
        details_->value("Select a package and checklist, then run a new validation.");
        set_status(reason);
    }

    [[nodiscard]] bool read_options(validator::SubmissionPackageOptions& options) {
        if (!parse_integer(*entries_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumEntries,
                           options.maximum_entries)) {
            set_status("Maximum entries must be from 1 through 250,000."); return false;
        }
        if (!parse_integer(*depth_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumDepth,
                           options.maximum_depth)) {
            set_status("Maximum depth must be from 1 through 128."); return false;
        }
        if (!parse_integer(*file_bytes_input_, std::uint64_t{1U}, validator::kSubmissionValidatorMaximumFileBytes,
                           options.maximum_file_bytes)) {
            set_status("Maximum file bytes must be from 1 through the supported 64 GiB cap."); return false;
        }
        if (!parse_integer(*total_bytes_input_, std::uint64_t{1U}, validator::kSubmissionValidatorMaximumTotalBytes,
                           options.maximum_total_bytes)) {
            set_status("Maximum total bytes must be from 1 through the supported 1 TiB cap."); return false;
        }
        if (!parse_integer(*findings_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumFindings,
                           options.maximum_findings)) {
            set_status("Maximum findings must be from 1 through 50,000."); return false;
        }
        if (!parse_integer(*path_bytes_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumPathBytes,
                           options.maximum_path_bytes)) {
            set_status("Maximum path bytes must be from 1 through 16,384."); return false;
        }
        if (!parse_integer(*pages_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumDocumentPages,
                           options.maximum_document_pages)) {
            set_status("Document page limit must be from 1 through 100,000."); return false;
        }
        if (!parse_integer(*attachments_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumAttachments,
                           options.maximum_document_attachments)) {
            set_status("Embedded attachment limit must be from 1 through 10,000."); return false;
        }
        if (!parse_integer(*attachment_name_bytes_input_, std::size_t{1U}, validator::kSubmissionValidatorMaximumPathBytes,
                           options.maximum_attachment_name_bytes)) {
            set_status("Attachment name byte limit must be from 1 through 16,384."); return false;
        }
        options.report_unlisted_files = report_unlisted_->value() != 0;
        return true;
    }

    [[nodiscard]] std::optional<std::filesystem::path> read_path(const Fl_Input& input, std::string_view label) {
        const char* raw = input.value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status(std::string("Choose a ") + std::string(label) + " before starting validation.");
            return std::nullopt;
        }
        const std::string path_text(raw);
        if (path_text.size() > 16'384U) {
            set_status("A selected path exceeds the desktop's 16 KiB input limit.");
            return std::nullopt;
        }
        try {
            return std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("A selected path could not be represented as UTF-8.");
            return std::nullopt;
        }
    }

    void choose_path(bool choose_package) {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title(choose_package ? "Choose submission package directory" : "Choose UTF-8 JSON checklist");
        chooser.type(choose_package ? Fl_Native_File_Chooser::BROWSE_DIRECTORY : Fl_Native_File_Chooser::BROWSE_FILE);
        if (!choose_package) chooser.filter("JSON checklist\t*.json\nAll files\t*");
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The native file picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        Fl_Input* destination = choose_package ? package_input_ : requirements_input_;
        destination->value(selected);
        clear_report("Selection changed. Run validation again to review the current inputs.");
        set_status(choose_package ? "Package selected. Choose a checklist and review scan limits."
                                  : "Checklist selected. Review scan limits, then run validation.");
    }

    void choose_password_file() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose optional local PDF password file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("Password file\t*.txt\nAll files\t*");
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The native file picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        try {
            password_file_path_ = std::filesystem::u8path(selected);
        } catch (const std::exception&) {
            set_status("The selected password-file path could not be represented as UTF-8.");
            return;
        }
        password_file_button_->copy_label("Password file selected");
        clear_password_file_button_->activate();
        clear_report("Password-file selection changed. Run validation again to review the current inputs.");
        set_status("PDF password file selected. Its file name and contents are hidden.");
    }

    void clear_password_file() {
        if (busy_ || !password_file_path_.has_value()) return;
        password_file_path_.reset();
        password_file_button_->copy_label("Choose PDF password file...");
        clear_password_file_button_->deactivate();
        clear_report("Password-file selection changed. Run validation again to review the current inputs.");
        set_status("Optional PDF password file cleared.");
    }

    void start_validation() {
        if (busy_) return;
        const auto package = read_path(*package_input_, "package directory");
        if (!package) return;
        const auto requirements_path = read_path(*requirements_input_, "requirements file");
        if (!requirements_path) return;
        validator::SubmissionPackageOptions options;
        if (!read_options(options)) return;
        const auto requirements_text = read_requirements_file(*requirements_path);
        if (!requirements_text) {
            set_status("The checklist could not be read as a regular file within the 1 MiB input limit.");
            return;
        }
        std::string parse_error;
        auto parsed_options = parse_requirements(*requirements_text, std::move(options), parse_error);
        if (!parsed_options) {
            set_status(parse_error);
            return;
        }
        parsed_options->report_unlisted_files =
            parsed_options->report_unlisted_files || report_unlisted_->value() != 0;
        if (password_file_path_.has_value()) {
            const auto password_file = *password_file_path_;
            parsed_options->document_password_provider = [password_file](
                const std::filesystem::path&, std::stop_token token) -> std::optional<std::string> {
                std::string password;
                if (!read_submission_password_file(password_file, token, password)) return std::nullopt;
                return std::optional<std::string>{std::move(password)};
            };
        }

        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        page_index_ = 0U;
        findings_browser_->clear();
        coverage_->value("Scanning the selected package locally. PDF structure and required embedded PDF attachment checks use bounded qpdf inspection. An optional local password file is read only when an encrypted PDF needs decrypted evidence; its name and contents are hidden. No package files are changed.");
        details_->value("Validation is running in the background. Cancellation is available; an active qpdf parse must return before the request can finish.");
        summary_->copy_label("Read-only package scan in progress.");
        set_busy(true);
        set_status("Scanning locally. The package remains unchanged; cancel is available.");
        try {
            worker_ = std::jthread([this, package = *package, options = std::move(*parsed_options), token](
                                       std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    auto operation = validator::validate_submission_package(package, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) {
                        completion.error = *error;
                    } else {
                        completion.report = std::get<validator::SubmissionPackageReport>(std::move(operation));
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Submission validation stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Submission validation stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "Submission validation was cancelled. The selected package was not modified."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The validation worker could not be started. The package was not modified.");
            coverage_->value("No report is available because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_package: choose_path(true); break;
        case Action::choose_requirements: choose_path(false); break;
        case Action::choose_password_file: choose_password_file(); break;
        case Action::clear_password_file: clear_password_file(); break;
        case Action::validate: start_validation(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The read-only scan is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_page(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_page(); }
            break;
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        package_input_->activate();
        requirements_input_->activate();
        entries_input_->activate();
        depth_input_->activate();
        file_bytes_input_->activate();
        total_bytes_input_->activate();
        findings_input_->activate();
        path_bytes_input_->activate();
        pages_input_->activate();
        attachments_input_->activate();
        attachment_name_bytes_input_->activate();
        report_unlisted_->activate();
        package_button_->activate();
        requirements_button_->activate();
        password_file_button_->activate();
        if (password_file_path_.has_value()) clear_password_file_button_->activate();
        else clear_password_file_button_->deactivate();
        validate_button_->activate();
        findings_browser_->activate();
        if (busy) {
            package_input_->deactivate();
            requirements_input_->deactivate();
            entries_input_->deactivate();
            depth_input_->deactivate();
            file_bytes_input_->deactivate();
            total_bytes_input_->deactivate();
            findings_input_->deactivate();
            path_bytes_input_->deactivate();
            pages_input_->deactivate();
            attachments_input_->deactivate();
            attachment_name_bytes_input_->deactivate();
            report_unlisted_->deactivate();
            package_button_->deactivate();
            requirements_button_->deactivate();
            password_file_button_->deactivate();
            clear_password_file_button_->deactivate();
            validate_button_->deactivate();
            findings_browser_->deactivate();
            cancel_button_->activate();
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        cancel_button_->deactivate();
        update_page_controls();
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completion = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error) {
            set_status(safe_display(completion->error->message));
            coverage_->value("No complete readiness report is available. The scan did not modify the package.");
            details_->value("Review the status above. Run validation again after correcting the inputs or limits.");
            summary_->copy_label("No readiness report is available.");
            return;
        }
        report_ = std::move(completion->report);
        if (!report_) {
            set_status("Validation returned no report. The package was not modified.");
            return;
        }
        page_index_ = 0U;
        render_page();
        set_status(report_->ready ? "Validation complete. The package meets the configured checklist."
                                  : "Validation complete. Review findings and unavailable checks below.");
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kReviewPageSize - 1U) / kReviewPageSize;
    }

    void update_page_controls() {
        if (busy_ || page_count() == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= page_count()) next_button_->deactivate(); else next_button_->activate();
    }

    [[nodiscard]] std::string report_summary() const {
        if (!report_) return "No complete readiness report is available.";
        return std::string("Readiness: ") + (report_->ready ? "READY" : "NOT READY") +
            "  |  Entries scanned: " + std::to_string(report_->entries_scanned) +
            "  |  Files: " + std::to_string(report_->files_scanned) +
            "  |  Total bytes: " + std::to_string(report_->total_file_bytes) +
            "  |  Findings retained: " + std::to_string(report_->findings.size());
    }

    void render_page() {
        findings_browser_->clear();
        if (!report_) return;
        summary_->copy_label(report_summary().c_str());
        std::string coverage = "The scan is local and read-only. Symbolic-link entries were rejected without following them. ";
        coverage.append(report_->scan_truncated ? "The entry/depth limits truncated coverage. "
                                               : "Entry/depth limits did not truncate coverage. ");
        if (report_->findings_truncated != 0U) {
            coverage.append("Retained findings were capped; omitted findings: ")
                .append(std::to_string(report_->findings_truncated)).append(". ");
        }
        coverage.append("The built-in qpdf inspector checks PDF encryption, page size, signature structure, and attachment names; embedded .pdf attachments receive bounded decoded-content and page-tree checks, which are required for listed PDF attachments. The optional password file is read only when qpdf needs decrypted facts. Cancellation during an active qpdf parse is honored after that call returns. Signature cryptography is not verified. Other requested unavailable checks appear as findings.");
        coverage_->value(safe_display(coverage).c_str());
        if (report_->findings.empty()) {
            details_->value(report_->ready
                ? "No findings were retained. Review the coverage statement before relying on readiness."
                : "No findings were retained, but the package is not marked ready. Review coverage and checklist inputs.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kReviewPageSize;
        const std::size_t last = std::min(report_->findings.size(), first + kReviewPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto& finding = report_->findings[index];
            const std::string label = "#" + std::to_string(index + 1U) + "  [" +
                std::string(validator::to_string(finding.severity)) + "]  " +
                std::string(validator::to_string(finding.kind)) + "  " + safe_display(finding.relative_path);
            findings_browser_->add(label.c_str());
        }
        findings_browser_->value(0);
        show_selected_finding();
        const std::string status = "Showing findings " + std::to_string(first + 1U) + "-" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size()) + ".";
        set_status(status);
        update_page_controls();
    }

    static void findings_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
    }

    void show_selected_finding() {
        if (!report_ || report_->findings.empty()) return;
        const int selected = findings_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = page_index_ * kReviewPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail = "Finding " + std::to_string(index + 1U) + " of " +
            std::to_string(report_->findings.size()) + "\nSeverity: " +
            std::string(validator::to_string(finding.severity)) + "\nType: " +
            std::string(validator::to_string(finding.kind)) + "\n\nRelative path:\n" +
            safe_display(finding.relative_path);
        if (!finding.related_path.empty()) {
            detail.append("\n\nRelated checklist path:\n").append(safe_display(finding.related_path));
        }
        detail.append("\n\nFinding:\n").append(safe_display(finding.message));
        if (detail.size() > kMaximumDetailBytes) {
            static constexpr std::string_view marker = "\n[Detail view reached its 1 MiB display cap.]\n";
            detail.resize(kMaximumDetailBytes - marker.size());
            detail.append(marker);
        }
        details_->value(detail.c_str());
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* package_input_{};
    Fl_Input* requirements_input_{};
    Fl_Input* entries_input_{};
    Fl_Input* depth_input_{};
    Fl_Input* file_bytes_input_{};
    Fl_Input* total_bytes_input_{};
    Fl_Input* findings_input_{};
    Fl_Input* path_bytes_input_{};
    Fl_Input* pages_input_{};
    Fl_Input* attachments_input_{};
    Fl_Input* attachment_name_bytes_input_{};
    Fl_Check_Button* report_unlisted_{};
    Fl_Button* package_button_{};
    Fl_Button* requirements_button_{};
    Fl_Button* password_file_button_{};
    Fl_Button* clear_password_file_button_{};
    Fl_Button* validate_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Multiline_Input* coverage_{};
    Fl_Hold_Browser* findings_browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 8U> contexts_{};
    std::optional<std::filesystem::path> password_file_path_;
    std::optional<validator::SubmissionPackageReport> report_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    std::size_t page_index_{};
    bool busy_{};
    bool poll_scheduled_{};
};

SubmissionPackageValidatorWorkspace::SubmissionPackageValidatorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

SubmissionPackageValidatorWorkspace::~SubmissionPackageValidatorWorkspace() = default;

} // namespace nudglet::desktop
