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
#include "configuration_file_doctor_workspace.h"

#include "nudglet/diagnostics/configuration_file_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
void set_active(Fl_Widget* widget, bool active) {
    if (active) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}
} // namespace
namespace nudglet::desktop {
namespace {

namespace doctor = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayedReportBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedFindings = 500U;
constexpr std::size_t kMaximumMetadataBytes = 64U << 10U;

enum class Action { add_files, remove_file, clear_files, selection_changed, inspect, cancel };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct SelectedFile {
    std::filesystem::path local_path;
    std::string project_relative_path;
    // -1 means infer only from a supported filename extension.
    int format_selection{-1};
};

struct Completion {
    std::string status;
    std::string report;
};

struct OwnedDocument {
    std::string relative_path;
    doctor::ConfigurationFileFormat format{};
    std::string contents;
};

[[nodiscard]] std::string lower_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        return static_cast<char>(std::tolower(character));
    });
    return value;
}

[[nodiscard]] std::string path_component_utf8(const std::filesystem::path& path) {
    const auto encoded = path.filename().u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

[[nodiscard]] std::optional<doctor::ConfigurationFileFormat>
format_from_extension(const std::filesystem::path& path) {
    const auto name = lower_ascii(path_component_utf8(path));
    const auto dot = name.find_last_of('.');
    const auto extension = dot == std::string::npos ? std::string{} : name.substr(dot);
    if (extension == ".env" || name == ".env" || name.starts_with(".env.")) {
        return doctor::ConfigurationFileFormat::env;
    }
    if (extension == ".ini") return doctor::ConfigurationFileFormat::ini;
    if (extension == ".toml") return doctor::ConfigurationFileFormat::toml;
    if (extension == ".yaml" || extension == ".yml") {
        return doctor::ConfigurationFileFormat::yaml;
    }
    if (extension == ".json") return doctor::ConfigurationFileFormat::json;
    return std::nullopt;
}

[[nodiscard]] std::optional<doctor::ConfigurationFileFormat> selected_format(int selection) {
    switch (selection) {
    case 0: return std::nullopt;
    case 1: return doctor::ConfigurationFileFormat::env;
    case 2: return doctor::ConfigurationFileFormat::ini;
    case 3: return doctor::ConfigurationFileFormat::toml;
    case 4: return doctor::ConfigurationFileFormat::yaml;
    case 5: return doctor::ConfigurationFileFormat::json;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::string format_label(const SelectedFile& file) {
    if (file.format_selection >= 0) {
        const auto format = selected_format(file.format_selection);
        return format ? std::string(doctor::to_string(*format)) : "Unsupported selection";
    }
    const auto format = format_from_extension(file.local_path);
    return format ? std::string(doctor::to_string(*format)) + " (detected)" : "Unsupported (set format)";
}

[[nodiscard]] std::string finding_description(doctor::ConfigurationFindingKind kind) {
    switch (kind) {
    case doctor::ConfigurationFindingKind::malformed_value:
        return "Malformed or unsupported value syntax.";
    case doctor::ConfigurationFindingKind::duplicate_key:
        return "A key is defined more than once.";
    case doctor::ConfigurationFindingKind::missing_reference:
        return "A referenced environment variable name is not declared.";
    case doctor::ConfigurationFindingKind::incorrect_type:
        return "A value does not match a common expected type.";
    case doctor::ConfigurationFindingKind::invalid_path:
        return "A path is invalid or absent from the declared project inventory.";
    case doctor::ConfigurationFindingKind::inconsistent_environment_setting:
        return "Environment-specific settings appear inconsistent.";
    }
    return "A configuration issue was reported.";
}

[[nodiscard]] std::string escape_single_line(std::string_view text) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string escaped;
    escaped.reserve(text.size());
    for (const unsigned char character : text) {
        if (character < 0x20U || character == 0x7FU) {
            escaped.append("\\x");
            escaped.push_back(digits[character >> 4U]);
            escaped.push_back(digits[character & 0x0FU]);
        } else {
            escaped.push_back(static_cast<char>(character));
        }
    }
    return escaped;
}

[[nodiscard]] bool valid_project_relative_path(std::string_view path) {
    if (path.empty() || path.size() > 4'096U || path.front() == '/' || path.back() == '/' ||
        path.find('\\') != std::string_view::npos ||
        (path.size() >= 2U && path[1] == ':')) {
        return false;
    }
    std::size_t segment_start = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        if (index < path.size()) {
            const auto byte = static_cast<unsigned char>(path[index]);
            if (byte < 0x20U || byte == 0x7FU) return false;
        }
        if (index == path.size() || path[index] == '/') {
            const auto segment = path.substr(segment_start, index - segment_start);
            if (segment.empty() || segment == "." || segment == "..") return false;
            segment_start = index + 1U;
        }
    }
    return true;
}

[[nodiscard]] bool valid_environment_name(std::string_view name) {
    if (name.empty()) return false;
    const auto valid_first = [](unsigned char character) {
        return (character >= 'A' && character <= 'Z') ||
               (character >= 'a' && character <= 'z') || character == '_';
    };
    const auto valid_rest = [&valid_first](unsigned char character) {
        return valid_first(character) || (character >= '0' && character <= '9');
    };
    if (!valid_first(static_cast<unsigned char>(name.front()))) return false;
    return std::all_of(name.begin() + 1, name.end(), [&](char character) {
        return valid_rest(static_cast<unsigned char>(character));
    });
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    const auto remaining = kMaximumDisplayedReportBytes -
        std::min(output.size(), kMaximumDisplayedReportBytes);
    if (text.size() > remaining) {
        constexpr std::string_view marker =
            "\n[Additional findings hidden to keep this local report within 1 MiB.]\n";
        if (marker.size() <= remaining) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] std::string format_report(const doctor::ConfigurationFileDoctorReport& report,
                                        std::size_t selected_count,
                                        std::size_t skipped_count,
                                        std::size_t unsupported_count,
                                        std::size_t size_limited_count,
                                        std::size_t unreadable_count,
                                        std::size_t remote_count,
                                        std::size_t environment_name_count,
                                        std::size_t inventory_path_count,
                                        bool inventory_complete) {
    std::string output;
    output.reserve(2048U);
    bool truncated = false;
    std::ostringstream summary;
    summary << "Coverage: " << report.files_inspected << " explicitly selected file(s) inspected; "
            << skipped_count << " skipped; " << unsupported_count << " unsupported format(s).\n"
            << "Skipped due to size/operation limits: " << size_limited_count
            << "; unreadable or unavailable: " << unreadable_count
            << "; rejected network paths: " << remote_count << ".\n"
            << "Selected files: " << selected_count << "; input read: " << report.input_bytes
            << " bytes.\nProject inventory declared complete: "
            << (inventory_complete ? "yes" : "no") << ". "
            << inventory_path_count << " inventory path(s), " << environment_name_count
            << " known environment name(s). Missing path targets are only checked against an inventory declared complete.\n"
            << "Supported formats: .env, INI, TOML, YAML, JSON. XML, HCL, JSONC, and other formats "
               "are not natively supported; an override is valid only when the file content follows "
               "the selected format.\n"
            << "Findings: " << report.findings.size();
    if (report.findings_truncated) summary << " (core finding limit reached)";
    if (report.result_truncated) summary << " (core report limit reached)";
    summary << "\n\nConfigured values and key names are omitted from these findings.\n";
    append_bounded(output, summary.str(), truncated);

    const auto count = std::min(report.findings.size(), kMaximumDisplayedFindings);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto& finding = report.findings[index];
        std::ostringstream line;
        line << "\n" << doctor::to_string(finding.severity) << " — "
             << doctor::to_string(finding.kind) << "\n  " << escape_single_line(finding.relative_path)
             << ":" << finding.line << ":" << finding.column << "\n  "
             << finding_description(finding.kind) << "\n";
        append_bounded(output, line.str(), truncated);
        if (truncated) break;
    }
    if (!truncated && report.findings.size() > count) {
        append_bounded(output, "\n[Further findings omitted from the desktop report.]\n", truncated);
    }
    return output;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, label);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 22, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(13);
    return caption;
}

Fl_Multiline_Input* make_multiline(int x, int y, int width, int height,
                                   std::size_t maximum_bytes, bool read_only = false) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(13);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->readonly(read_only ? 1 : 0);
    input->wrap(1);
    return input;
}

[[nodiscard]] std::vector<std::string> split_metadata_lines(std::string_view text,
                                                            bool normalize_slashes) {
    std::vector<std::string> lines;
    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        const auto length = end == std::string_view::npos ? text.size() - start : end - start;
        auto line = text.substr(start, length);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
            line.remove_prefix(1U);
        }
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
            line.remove_suffix(1U);
        }
        if (!line.empty()) {
            std::string value(line);
            if (normalize_slashes) {
                std::replace(value.begin(), value.end(), '\\', '/');
            }
            lines.push_back(std::move(value));
        }
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return lines;
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const SelectedFile& selected,
                                                            std::size_t remaining_total,
                                                            std::string& skip_reason) {
    if (is_remote_path(selected.local_path)) {
        skip_reason = "remote network paths are not opened";
        return std::nullopt;
    }
    std::error_code file_error;
    const auto size = std::filesystem::file_size(selected.local_path, file_error);
    if (file_error) {
        skip_reason = "file size could not be read";
        return std::nullopt;
    }
    if (size > doctor::kConfigurationDoctorMaximumDocumentBytes) {
        skip_reason = "file exceeds the 1 MiB per-file limit";
        return std::nullopt;
    }
    if (size > remaining_total) {
        skip_reason = "file exceeds the remaining 8 MiB operation budget";
        return std::nullopt;
    }
    const auto permitted = std::min<std::size_t>(
        doctor::kConfigurationDoctorMaximumDocumentBytes, remaining_total);
    std::ifstream input(selected.local_path, std::ios::binary);
    if (!input) {
        skip_reason = "selected file could not be opened";
        return std::nullopt;
    }
    std::string contents;
    contents.resize(permitted + 1U);
    input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    const auto read_count = input.gcount();
    if (read_count < 0) {
        skip_reason = "selected file could not be read";
        return std::nullopt;
    }
    const auto count = static_cast<std::size_t>(read_count);
    if (count > permitted) {
        skip_reason = "file grew beyond the bounded input allowance";
        return std::nullopt;
    }
    if (!input.eof() && input.fail()) {
        skip_reason = "selected file could not be read completely";
        return std::nullopt;
    }
    contents.resize(count);
    return contents;
}

[[nodiscard]] std::optional<doctor::ConfigurationFileFormat>
format_for(const SelectedFile& selected) {
    if (selected.format_selection >= 0) return selected_format(selected.format_selection);
    return format_from_extension(selected.local_path);
}

} // namespace

class ConfigurationFileDoctorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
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
        const int left = x + 22;
        const int full = std::max(100, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Configuration File Doctor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 36, full, 40,
            "Inspect only files you choose. Analysis stays local, is read-only, and never prints configured values or key names.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        add_button_ = make_button(left, y + 82, 174, "Add config files...");
        remove_button_ = make_button(left + 184, y + 82, 150, "Remove selected");
        clear_button_ = make_button(left + 344, y + 82, 104, "Clear list");
        status_ = new Fl_Box(left + 462, y + 82, std::max(100, full - 462), 36,
                             "Choose files to begin. No project folders are scanned.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        make_caption(left, y + 124, full, "Explicitly selected files — select a row to edit its project mapping");
        files_ = new Fl_Browser(left, y + 147, full, 154);
        files_->type(FL_HOLD_BROWSER);
        files_->textsize(12);

        make_caption(left, y + 307, 560, "Project-relative path mapping (forward slashes)");
        path_mapping_ = new Fl_Input(left, y + 329, 560, 32);
        path_mapping_->maximum_size(4096);
        path_mapping_->textsize(13);
        make_caption(left + 576, y + 307, std::max(100, full - 576), "Format");
        format_ = new Fl_Choice(left + 576, y + 329, std::max(100, full - 576), 32);
        format_->add("Detect from extension");
        format_->add(".env");
        format_->add("INI");
        format_->add("TOML");
        format_->add("YAML");
        format_->add("JSON");
        format_->value(0);

        const int column_gap = 18;
        const int column_width = (full - column_gap) / 2;
        const int right_column = left + column_width + column_gap;
        make_caption(left, y + 370, column_width,
                     "Known environment variable names only (one per line)");
        environment_names_ = make_multiline(left, y + 392, column_width, 92,
                                            kMaximumMetadataBytes);
        make_caption(right_column, y + 370, column_width,
                     "Project inventory paths (one relative path per line)");
        inventory_paths_ = make_multiline(right_column, y + 392, column_width, 92,
                                          kMaximumMetadataBytes);
        inventory_complete_ = new Fl_Check_Button(right_column, y + 489, column_width, 24,
            "I supplied the complete project file inventory");
        inventory_complete_->value(0);

        inspect_button_ = make_button(left, y + 489, 180, "Inspect selected files", true);
        inspect_button_->deactivate();
        cancel_button_ = make_button(left + 192, y + 489, 112, "Cancel");
        cancel_button_->deactivate();

        make_caption(left, y + 531, full, "Privacy-safe findings and coverage");
        report_ = make_multiline(left, y + 554, full, std::max(100, height - 578),
                                 kMaximumDisplayedReportBytes, true);
        report_->value("Coverage is limited to the files you explicitly select. Only .env, INI, TOML, YAML, and JSON are supported. XML, HCL, JSONC, and application-specific formats are not parsed.\n\nNo file contents, configured values, or key names will be shown in the findings.");

        bind(add_button_, Action::add_files, 0U);
        bind(remove_button_, Action::remove_file, 1U);
        bind(clear_button_, Action::clear_files, 2U);
        bind(files_, Action::selection_changed, 3U);
        bind(inspect_button_, Action::inspect, 4U);
        bind(cancel_button_, Action::cancel, 5U);

        page_->end();
        parent_tabs_->end();
        refresh_file_list();
    }

    void set_status(std::string_view text) {
        status_->copy_label(std::string(text).c_str());
    }

    void save_current_editor() {
        if (current_selection_ < 0 ||
            static_cast<std::size_t>(current_selection_) >= files_data_.size()) return;
        auto& selected = files_data_[static_cast<std::size_t>(current_selection_)];
        const char* mapping = path_mapping_->value();
        selected.project_relative_path = mapping == nullptr ? "" : mapping;
        std::replace(selected.project_relative_path.begin(), selected.project_relative_path.end(),
                     '\\', '/');
        selected.format_selection = format_->value();
    }

    void load_current_editor() {
        if (current_selection_ < 0 ||
            static_cast<std::size_t>(current_selection_) >= files_data_.size()) {
            path_mapping_->value("");
            path_mapping_->deactivate();
            format_->deactivate();
            return;
        }
        const auto& selected = files_data_[static_cast<std::size_t>(current_selection_)];
        path_mapping_->value(selected.project_relative_path.c_str());
        path_mapping_->activate();
        format_->value(std::clamp(selected.format_selection, 0, 5));
        format_->activate();
    }

    void refresh_file_list() {
        files_->clear();
        for (const auto& selected : files_data_) {
            const auto basename = escape_single_line(path_component_utf8(selected.local_path));
            const auto mapping = escape_single_line(selected.project_relative_path);
            const auto line = mapping + "    |    " +
                              format_label(selected) + "    |    " + basename;
            files_->add(line.c_str());
        }
        if (current_selection_ >= 0 &&
            static_cast<std::size_t>(current_selection_) < files_data_.size()) {
            files_->value(current_selection_ + 1);
        }
        set_active(remove_button_, (files_data_.empty() ? 0 : 1) != 0);
        set_active(clear_button_, (files_data_.empty() ? 0 : 1) != 0);
        set_active(inspect_button_, (!files_data_.empty() && !busy_ ? 1 : 0) != 0);
    }

    void add_files() {
        if (busy_) return;
        save_current_editor();
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose configuration files to inspect");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("Configuration files\t*.{env,ini,toml,yaml,yml,json}\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        const int chosen_count = chooser.count();
        if (chosen_count <= 0) return;

        const auto maximum = doctor::kConfigurationDoctorMaximumDocuments;
        const auto remaining = files_data_.size() < maximum ? maximum - files_data_.size() : 0U;
        const auto accepted = std::min<std::size_t>(static_cast<std::size_t>(chosen_count), remaining);
        std::size_t added = 0U;
        std::size_t remote_rejected = 0U;
        std::size_t duplicates_ignored = 0U;
        std::size_t paths_ignored = 0U;
        for (std::size_t index = 0U; index < accepted; ++index) {
            const char* filename = chooser.filename(static_cast<int>(index));
            if (filename == nullptr || filename[0] == '\0') continue;
            try {
                auto path = std::filesystem::u8path(filename);
                if (is_remote_path(path)) {
                    ++remote_rejected;
                    continue;
                }
                auto path_key = path.lexically_normal().native();
                const bool duplicate = std::any_of(files_data_.begin(), files_data_.end(),
                    [&path_key](const SelectedFile& file) {
                        return file.local_path.lexically_normal().native() == path_key;
                    });
                if (duplicate) {
                    ++duplicates_ignored;
                    continue;
                }
                SelectedFile selected;
                selected.project_relative_path = path_component_utf8(path);
                selected.local_path = std::move(path);
                files_data_.push_back(std::move(selected));
                ++added;
            } catch (const std::exception&) {
                // Skip paths that cannot be represented by this build's filesystem API.
                ++paths_ignored;
            }
        }
        current_selection_ = files_data_.empty() ? -1 : static_cast<int>(files_data_.size() - 1U);
        refresh_file_list();
        load_current_editor();
        std::string status = std::to_string(added) + " file(s) added. Review each project path and format mapping.";
        if (static_cast<std::size_t>(chosen_count) > accepted) {
            status += " The 1,000-file selection limit was reached.";
        }
        if (remote_rejected != 0U) {
            status += " " + std::to_string(remote_rejected) + " network path(s) were rejected.";
        }
        if (duplicates_ignored != 0U) {
            status += " " + std::to_string(duplicates_ignored) + " duplicate selection(s) ignored.";
        }
        if (paths_ignored != 0U) {
            status += " " + std::to_string(paths_ignored) + " path(s) could not be represented.";
        }
        set_status(status);
    }

    void select_file() {
        if (busy_) return;
        save_current_editor();
        const int row = files_->value();
        current_selection_ = row > 0 && static_cast<std::size_t>(row) <= files_data_.size()
            ? row - 1 : -1;
        load_current_editor();
        refresh_file_list();
    }

    void remove_file() {
        if (busy_) return;
        save_current_editor();
        if (current_selection_ < 0 ||
            static_cast<std::size_t>(current_selection_) >= files_data_.size()) return;
        files_data_.erase(files_data_.begin() + current_selection_);
        if (files_data_.empty()) current_selection_ = -1;
        else current_selection_ = std::min(current_selection_, static_cast<int>(files_data_.size() - 1U));
        refresh_file_list();
        load_current_editor();
        set_status("Selected file removed from this inspection set.");
    }

    void clear_files() {
        if (busy_) return;
        files_data_.clear();
        current_selection_ = -1;
        refresh_file_list();
        load_current_editor();
        set_status("The explicit file selection is empty.");
    }

    [[nodiscard]] bool prepare_options(doctor::ConfigurationFileDoctorOptions& options) {
        const char* env_value = environment_names_->value();
        const char* path_value = inventory_paths_->value();
        const std::string_view env_text = env_value == nullptr ? "" : env_value;
        const std::string_view path_text = path_value == nullptr ? "" : path_value;
        if (env_text.size() > kMaximumMetadataBytes || path_text.size() > kMaximumMetadataBytes) {
            set_status("Environment names and inventory metadata are each limited to 64 KiB.");
            return false;
        }
        options.known_environment_variable_names = split_metadata_lines(env_text, false);
        options.project_relative_paths = split_metadata_lines(path_text, true);
        options.project_file_inventory_complete = inventory_complete_->value() != 0;
        if (!std::all_of(options.known_environment_variable_names.begin(),
                         options.known_environment_variable_names.end(),
                         [](const std::string& name) { return valid_environment_name(name); })) {
            set_status("Enter environment variable names only, one per line; values are not accepted.");
            return false;
        }
        if (!std::all_of(options.project_relative_paths.begin(),
                         options.project_relative_paths.end(),
                         [](const std::string& path) { return valid_project_relative_path(path); })) {
            set_status("Inventory entries must be safe project-relative paths using forward slashes.");
            return false;
        }
        return true;
    }

    void set_busy(bool busy) {
        busy_ = busy;
        const auto activate = busy ? 0 : 1;
        set_active(add_button_, (activate) != 0);
        set_active(remove_button_, (activate && !files_data_.empty() ? 1 : 0) != 0);
        set_active(clear_button_, (activate && !files_data_.empty() ? 1 : 0) != 0);
        set_active(files_, (activate) != 0);
        set_active(path_mapping_, (activate && current_selection_ >= 0 ? 1 : 0) != 0);
        set_active(format_, (activate && current_selection_ >= 0 ? 1 : 0) != 0);
        set_active(environment_names_, (activate) != 0);
        set_active(inventory_paths_, (activate) != 0);
        set_active(inventory_complete_, (activate) != 0);
        set_active(inspect_button_, (activate && !files_data_.empty() ? 1 : 0) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
    }

    void inspect() {
        if (busy_) return;
        save_current_editor();
        if (files_data_.empty()) {
            set_status("Add one or more configuration files you want inspected.");
            return;
        }

        std::vector<SelectedFile> selected_files = files_data_;
        std::set<std::string, std::less<>> unique_paths;
        for (const auto& selected : selected_files) {
            if (!valid_project_relative_path(selected.project_relative_path)) {
                set_status("Each mapping must be a safe project-relative path using forward slashes.");
                return;
            }
            if (!unique_paths.insert(selected.project_relative_path).second) {
                set_status("Project path mappings must be unique. Edit the duplicate row before inspection.");
                return;
            }
        }
        doctor::ConfigurationFileDoctorOptions options;
        if (!prepare_options(options)) return;
        options.maximum_findings = 1'000U;
        options.maximum_result_bytes = 512U << 10U;
        const bool inventory_complete = options.project_file_inventory_complete;

        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        report_->value("Reading only the selected files and analyzing locally…");
        set_status("Bounded local analysis is running. You can cancel it at any time.");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        try {
            worker_ = std::jthread([this, token, selected_files = std::move(selected_files),
                                    options = std::move(options), inventory_complete](
                                       std::stop_token thread_stop) mutable {
                Completion result;
                try {
                    result = run_analysis(selected_files, options, inventory_complete, token,
                                          thread_stop);
                } catch (...) {
                    result.status = "Configuration analysis stopped after an internal processing error.";
                    result.report = "No configuration contents were displayed.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{"Analysis canceled. The partial result was discarded.",
                                        "No partial findings are shown."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
        }
    }

    [[nodiscard]] static Completion run_analysis(
        const std::vector<SelectedFile>& selected_files,
        const doctor::ConfigurationFileDoctorOptions& options, bool inventory_complete,
        std::stop_token cancellation, std::stop_token thread_stop) {
        std::vector<OwnedDocument> owned_documents;
        owned_documents.reserve(std::min(selected_files.size(),
                                         doctor::kConfigurationDoctorMaximumDocuments));
        std::size_t total_bytes = 0U;
        std::size_t skipped = 0U;
        std::size_t unsupported = 0U;
        std::size_t size_limited = 0U;
        std::size_t unreadable = 0U;
        std::size_t remote_paths = 0U;
        for (const auto& selected : selected_files) {
            if (cancellation.stop_requested() || thread_stop.stop_requested()) {
                return {"Analysis canceled. The partial result was discarded.",
                        "No partial findings are shown."};
            }
            const auto format = format_for(selected);
            if (!format) {
                ++skipped;
                ++unsupported;
                continue;
            }
            std::string skip_reason;
            auto contents = read_bounded_file(selected,
                doctor::kConfigurationDoctorMaximumTotalInputBytes - total_bytes,
                skip_reason);
            if (!contents) {
                ++skipped;
                if (skip_reason == "remote network paths are not opened") {
                    ++remote_paths;
                } else if (skip_reason.find("limit") != std::string::npos ||
                           skip_reason.find("grew beyond") != std::string::npos) {
                    ++size_limited;
                } else {
                    ++unreadable;
                }
                continue;
            }
            total_bytes += contents->size();
            owned_documents.push_back(OwnedDocument{selected.project_relative_path, *format,
                                                     std::move(*contents)});
        }

        if (owned_documents.empty()) {
            std::ostringstream coverage;
            coverage << "Coverage: 0 of " << selected_files.size()
                     << " selected file(s) inspected; " << skipped << " skipped; "
                     << unsupported << " unsupported format(s).\n"
                     << "Skipped due to size/operation limits: " << size_limited
                     << "; unreadable or unavailable: " << unreadable
                     << "; rejected network paths: " << remote_paths << ".\n"
                     << "Project inventory declared complete: "
                     << (options.project_file_inventory_complete ? "yes" : "no") << ". "
                     << options.project_relative_paths.size() << " inventory path(s), "
                     << options.known_environment_variable_names.size()
                     << " known environment name(s).\n"
                     << "Supported formats: .env, INI, TOML, YAML, JSON. XML, HCL, JSONC, and other "
                        "formats are not natively supported.\n\n"
                     << "Choose a supported file or set a format override when the file content "
                        "actually follows that supported format. No configuration values were displayed.";
            if (remote_paths != 0U) {
                coverage << "\n" << remote_paths << " network path(s) were rejected.";
            }
            return {"No supported selected file was available for inspection.", coverage.str()};
        }

        std::vector<doctor::ConfigurationFileDocument> documents;
        documents.reserve(owned_documents.size());
        for (const auto& document : owned_documents) {
            documents.push_back(doctor::ConfigurationFileDocument{
                document.relative_path, document.format, document.contents});
        }
        if (cancellation.stop_requested() || thread_stop.stop_requested()) {
            return {"Analysis canceled. The partial result was discarded.",
                    "No partial findings are shown."};
        }
        auto analysis = doctor::inspect_configuration_files(documents, options, cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&analysis)) {
            if (error->code == nudglet::OperationErrorCode::cancelled) {
                return {"Analysis canceled. The partial result was discarded.",
                        "No partial findings are shown."};
            }
            return {"Configuration analysis could not complete (" +
                        nudglet::to_string(error->code) + ").",
                    "Check the selected file mappings and metadata limits. File contents were not displayed."};
        }
        const auto& report = std::get<doctor::ConfigurationFileDoctorReport>(analysis);
        std::string status = "Local analysis finished. " +
            std::to_string(report.files_inspected) + " file(s) inspected; " +
            std::to_string(skipped) + " skipped.";
        if (remote_paths != 0U) {
            status += " " + std::to_string(remote_paths) + " remote network path(s) were rejected.";
        }
        auto formatted = format_report(report, selected_files.size(), skipped, unsupported,
                                       size_limited, unreadable, remote_paths,
                                       options.known_environment_variable_names.size(),
                                       options.project_relative_paths.size(),
                                       inventory_complete);
        if (cancellation.stop_requested() || thread_stop.stop_requested()) {
            return {"Analysis canceled. The partial result was discarded.",
                    "No partial findings are shown."};
        }
        return {std::move(status), std::move(formatted)};
    }

    void cancel() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested. The partial result will be discarded.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::add_files: add_files(); break;
        case Action::remove_file: remove_file(); break;
        case Action::clear_files: clear_files(); break;
        case Action::selection_changed: select_file(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel: cancel(); break;
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        report_->value(completed->report.c_str());
        set_status(completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Browser* files_{};
    Fl_Input* path_mapping_{};
    Fl_Choice* format_{};
    Fl_Multiline_Input* environment_names_{};
    Fl_Multiline_Input* inventory_paths_{};
    Fl_Check_Button* inventory_complete_{};
    Fl_Button* add_button_{};
    Fl_Button* remove_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* report_{};
    std::vector<SelectedFile> files_data_;
    int current_selection_{-1};
    bool busy_{};
    std::array<ActionContext, 6U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
};

ConfigurationFileDoctorWorkspace::ConfigurationFileDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ConfigurationFileDoctorWorkspace::~ConfigurationFileDoctorWorkspace() = default;

} // namespace nudglet::desktop
