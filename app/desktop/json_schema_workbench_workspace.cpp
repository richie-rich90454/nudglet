// SPDX-License-Identifier: GPL-3.0-only
#include "json_schema_workbench_workspace.h"

#include "nudglet/diagnostics/json_schema_workbench.h"
#include "nudglet/utility/text_input.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <ios>
#include <istream>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace schema = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayedReportBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedIssues = 1'000U;
constexpr std::string_view kSampleSeparator = "---";

enum class Action {
    open_samples,
    infer,
    load_instance,
    load_schema,
    validate,
    copy_schema,
    use_candidate,
    cancel,
    inference_changed,
    validation_changed
};

enum class CompletionKind { samples_loaded, instance_loaded, schema_loaded, inferred, validated };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{};
    bool succeeded{};
    std::string status;
    std::string text;
    std::size_t sample_count{};
    std::optional<schema::JsonSchemaInferenceReport> inference;
    std::optional<schema::JsonSchemaValidationReport> validation;
};

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 4U && native[0] == L'\\' && native[1] == L'\\' &&
        native[2] == L'?' && native[3] == L'\\') {
        const bool local_drive = native.size() >= 7U &&
            ((native[4] >= L'A' && native[4] <= L'Z') ||
             (native[4] >= L'a' && native[4] <= L'z')) && native[5] == L':' &&
            (native[6] == L'\\' || native[6] == L'/');
        return !local_drive;
    }
    return native.size() >= 2U &&
           ((native[0] == L'\\' && native[1] == L'\\') ||
            (native[0] == L'/' && native[1] == L'/'));
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, OperationError>
read_local_json_file(const std::filesystem::path& path, std::string_view label) {
    if (path.empty() || path_to_utf8(path).size() > 4'096U || is_remote_path(path)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Choose a local JSON file with a path no longer than 4 KiB."};
    }
    std::error_code filesystem_error;
    const auto link_status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(link_status)) {
        return OperationError{filesystem_error ? OperationErrorCode::io_error
                                               : OperationErrorCode::invalid_input,
                              "The selected JSON input is not an ordinary local file."};
    }
    std::istringstream no_standard_input;
    const nudglet::utility::TextInputRequest request{std::nullopt, path, false};
    auto result = nudglet::utility::read_text_input(request, no_standard_input, label);
    if (const auto* error = std::get_if<OperationError>(&result)) {
        return *error;
    }
    return std::get<std::string>(std::move(result));
}

[[nodiscard]] std::string escape_single_line(std::string_view text) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string escaped;
    escaped.reserve(std::min<std::size_t>(text.size(), 4'096U));
    for (std::size_t index = 0U; index < text.size();) {
        const auto value = static_cast<unsigned char>(text[index]);
        if (value < 0x20U || value == 0x7FU) {
            escaped.append("\\x");
            escaped.push_back(digits[value >> 4U]);
            escaped.push_back(digits[value & 0x0FU]);
            ++index;
        } else if (value >= 0x80U) {
            std::size_t width = value >= 0xF0U && value <= 0xF4U ? 4U
                : value >= 0xE0U && value <= 0xEFU ? 3U
                : value >= 0xC2U && value <= 0xDFU ? 2U : 0U;
            if (width == 0U || width > text.size() - index || escaped.size() + width > 4'096U) {
                escaped.append("\\x");
                escaped.push_back(digits[value >> 4U]);
                escaped.push_back(digits[value & 0x0FU]);
                ++index;
            } else {
                escaped.append(text.substr(index, width));
                index += width;
            }
        } else {
            escaped.push_back(text[index]);
            ++index;
        }
        if (escaped.size() >= 4'096U) {
            escaped.append("…");
            break;
        }
    }
    return escaped;
}

[[nodiscard]] std::string display_pointer(std::string_view pointer) {
    if (pointer.empty()) return "\"\" (document root)";
    return escape_single_line(pointer);
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    const auto remaining = kMaximumDisplayedReportBytes -
        std::min(output.size(), kMaximumDisplayedReportBytes);
    if (text.size() > remaining) {
        constexpr std::string_view marker =
            "\n[Additional report text hidden at the 1 MiB desktop display limit.]\n";
        if (marker.size() <= remaining) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] std::variant<std::vector<std::string>, std::string>
split_samples(std::string_view text) {
    if (text.empty() || text.size() > schema::kJsonSchemaMaximumSampleBytes) {
        return std::string("Provide up to 4 MiB of JSON samples.");
    }
    std::vector<std::string> samples;
    std::size_t sample_start = 0U;
    const auto append_sample = [&](std::size_t sample_end) -> std::optional<std::string> {
        const auto sample_size = sample_end - sample_start;
        if (sample_size == 0U || sample_size > schema::kJsonSchemaMaximumDocumentBytes) {
            return "Each sample must contain one nonempty JSON document no larger than 1 MiB.";
        }
        samples.emplace_back(text.substr(sample_start, sample_size));
        if (samples.size() > schema::kJsonSchemaMaximumSamples) {
            return "The sample count exceeds the 1,000 sample limit.";
        }
        return std::nullopt;
    };
    for (std::size_t line_start = 0U;;) {
        const auto newline = text.find('\n', line_start);
        const auto line_end = newline == std::string_view::npos ? text.size() : newline;
        auto line = text.substr(line_start, line_end - line_start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        const bool separator = line == kSampleSeparator;
        const bool last_line = newline == std::string_view::npos;
        if (separator) {
            if (const auto error = append_sample(line_start); error.has_value()) return *error;
            if (last_line) return std::string("A sample separator must have another JSON document after it.");
            sample_start = newline == std::string_view::npos ? text.size() : newline + 1U;
        }
        if (last_line) {
            if (const auto error = append_sample(text.size()); error.has_value()) return *error;
            break;
        }
        line_start = newline + 1U;
    }
    return samples;
}

[[nodiscard]] std::string format_validation_report(const schema::JsonSchemaValidationReport& report) {
    std::string output;
    output.reserve(2'048U);
    bool truncated = false;
    const std::string summary =
        "Validation: " + std::string(report.valid ? "valid" : "invalid") + ".\n" +
        "Evaluated schema/instance nodes: " + std::to_string(report.evaluated_nodes) + "; pattern checks: " +
        std::to_string(report.pattern_evaluations) + ".\n" +
        "Issues: " + std::to_string(report.issues.size()) +
        (report.issues_truncated ? " (the core issue limit was reached).\n\n" : ".\n\n") +
        "Locations use RFC 6901 JSON Pointers. Instance values are omitted.\n";
    append_bounded(output, summary, truncated);
    const auto count = std::min(report.issues.size(), kMaximumDisplayedIssues);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto& issue = report.issues[index];
        const auto instance_pointer = display_pointer(issue.instance_pointer);
        std::string line = "\n" + instance_pointer +
                           " [" + escape_single_line(issue.keyword) + "]\n  schema: " +
                           display_pointer(issue.schema_pointer) + "\n  " +
                           escape_single_line(issue.message) + "\n";
        append_bounded(output, line, truncated);
        if (truncated) break;
    }
    if (!truncated && report.issues.size() > count) {
        append_bounded(output, "\n[Further issues omitted from the desktop report.]\n", truncated);
    }
    return output;
}

[[nodiscard]] std::string format_inference_warnings(const schema::JsonSchemaInferenceReport& report) {
    std::string output = "Inferred " + std::to_string(report.sample_count) + " JSON sample(s).\n";
    if (report.warnings.empty()) {
        output.append("No overfitting warnings were raised by the inference rules.");
        return output;
    }
    output.append("\nReview these candidate constraints before relying on the schema:\n");
    for (const auto& warning : report.warnings) {
        output.append("• ");
        output.append(escape_single_line(warning));
        output.push_back('\n');
    }
    return output;
}

} // namespace

class JsonSchemaWorkbenchWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        const int x = parent_tabs.x();
        const int y = parent_tabs.y();
        const int width = parent_tabs.w();
        const int height = parent_tabs.h();
        const int left = x + 12;
        const int full_width = std::max(180, width - 24);
        const int intro_y = y + 7;
        const int tabs_y = y + 76;
        const int tabs_height = std::max(250, height - 86);

        parent_tabs.begin();
        page_ = new Fl_Group(x, y, width, height, "JSON Schema Workbench");
        page_->begin();
        auto* intro = new Fl_Box(left, intro_y, full_width, 43,
            "Infer a reviewable JSON Schema candidate from local samples, or validate a JSON instance. "
            "Observed constraints can overfit; validation reports instance and schema JSON Pointers without showing values.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        status_ = new Fl_Box(left, y + 50, full_width, 21, "Ready. All processing stays local.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        tabs_ = new Fl_Tabs(left, tabs_y, full_width, tabs_height);
        tabs_->begin();
        build_inference_tab(left, tabs_y, full_width, tabs_height);
        build_validation_tab(left, tabs_y, full_width, tabs_height);
        tabs_->end();
        page_->end();
        parent_tabs.end();
        tabs_->value(inference_tab_);
        set_busy(false);
        clear_inference("Load or paste sample JSON, then infer a candidate schema.");
        clear_validation("Load or paste a JSON instance and JSON Schema, then validate.");
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

private:
    using Work = std::function<Completion(std::stop_token)>;

    static void on_action(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->poll_completion();
    }

    void bind(Fl_Widget* widget, Action action) {
        if (widget == nullptr || context_count_ >= contexts_.size()) return;
        contexts_[context_count_] = ActionContext{this, action};
        widget->callback(on_action, &contexts_[context_count_]);
        ++context_count_;
    }

    [[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, Action action) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        bind(button, action);
        return button;
    }

    void build_inference_tab(int x, int y, int width, int height) {
        inference_tab_ = new Fl_Group(x, y + 24, width, height - 24, "Infer");
        inference_tab_->begin();
        const int content_x = x + 10;
        const int content_width = width - 20;
        const int controls_y = y + 31;
        open_samples_ = make_button(content_x, controls_y, 130, "Open sample files…", Action::open_samples);
        infer_button_ = make_button(content_x + 138, controls_y, 114, "Infer schema", Action::infer);
        copy_schema_button_ = make_button(content_x + 260, controls_y, 110, "Copy schema", Action::copy_schema);
        use_schema_button_ = make_button(content_x + 378, controls_y, 128, "Use in validator",
                                         Action::use_candidate);
        cancel_button_ = make_button(content_x + 514, controls_y, 78, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        sample_count_ = new Fl_Box(content_x + 600, controls_y, 112, 28,
                                   "No sample files loaded");
        sample_count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        sample_count_->labelsize(10);
        make_caption(content_x + 714, controls_y, 58, "Max enum");
        maximum_enum_values_ = new Fl_Int_Input(content_x + 774, controls_y, 52, 28);
        maximum_enum_values_->maximum_size(2);
        maximum_enum_values_->value("8");
        maximum_enum_values_->tooltip("Distinct string values to retain in an enum (0–64).");
        bind(maximum_enum_values_, Action::inference_changed);

        const int option_y = controls_y + 34;
        infer_enums_ = new Fl_Check_Button(content_x, option_y, 155, 22, "Infer string enums");
        infer_enums_->value(1);
        bind(infer_enums_, Action::inference_changed);
        infer_numeric_bounds_ = new Fl_Check_Button(content_x + 165, option_y, 190, 22,
                                                      "Infer numeric bounds");
        infer_numeric_bounds_->value(1);
        bind(infer_numeric_bounds_, Action::inference_changed);
        infer_string_patterns_ = new Fl_Check_Button(content_x + 365, option_y, 180, 22,
                                                      "Infer string patterns");
        infer_string_patterns_->value(1);
        bind(infer_string_patterns_, Action::inference_changed);

        const int editor_y = option_y + 28;
        const int available_height = std::max(170, height - (editor_y - y) - 68);
        const int sample_height = std::max(120, available_height / 2);
        sample_input_ = new Fl_Multiline_Input(content_x, editor_y, content_width, sample_height,
            "Sample JSON documents (separate with a line containing only ---)");
        sample_input_->align(FL_ALIGN_TOP_LEFT);
        sample_input_->maximum_size(static_cast<int>(schema::kJsonSchemaMaximumSampleBytes));
        sample_input_->tooltip("Each section is one JSON document. Use a line containing only --- between samples.");
        bind(sample_input_, Action::inference_changed);

        const int output_y = editor_y + sample_height + 12;
        const int output_height = std::max(95, y + height - output_y - 34);
        inference_warnings_ = new Fl_Multiline_Output(content_x, output_y, content_width, 44,
                                                       "Inference coverage and cautions");
        inference_warnings_->align(FL_ALIGN_TOP_LEFT);
        inference_output_ = new Fl_Multiline_Output(content_x, output_y + 50, content_width,
                                                    std::max(70, output_height - 50),
                                                    "Candidate JSON Schema (Draft 2020-12)");
        inference_output_->align(FL_ALIGN_TOP_LEFT);
        inference_tab_->end();
    }

    void build_validation_tab(int x, int y, int width, int height) {
        validation_tab_ = new Fl_Group(x, y + 24, width, height - 24, "Validate");
        validation_tab_->begin();
        const int content_x = x + 10;
        const int content_width = width - 20;
        const int controls_y = y + 31;
        load_instance_button_ = make_button(content_x, controls_y, 142, "Open instance file…",
                                            Action::load_instance);
        load_schema_button_ = make_button(content_x + 150, controls_y, 130, "Open schema file…",
                                          Action::load_schema);
        validate_button_ = make_button(content_x + 288, controls_y, 128, "Validate instance",
                                        Action::validate);
        cancel_button_validation_ = make_button(content_x + 424, controls_y, 84, "Cancel", Action::cancel);
        cancel_button_validation_->deactivate();
        const int gap = 12;
        const int pane_width = (content_width - gap) / 2;
        const int input_y = controls_y + 40;
        const int input_height = std::max(125, (height - 115) / 2);
        instance_input_ = new Fl_Multiline_Input(content_x, input_y, pane_width, input_height,
                                                 "JSON instance (up to 1 MiB)");
        instance_input_->align(FL_ALIGN_TOP_LEFT);
        instance_input_->maximum_size(static_cast<int>(schema::kJsonSchemaMaximumDocumentBytes));
        bind(instance_input_, Action::validation_changed);
        schema_input_ = new Fl_Multiline_Input(content_x + pane_width + gap, input_y, pane_width,
                                                input_height, "JSON Schema (up to 1 MiB)");
        schema_input_->align(FL_ALIGN_TOP_LEFT);
        schema_input_->maximum_size(static_cast<int>(schema::kJsonSchemaMaximumDocumentBytes));
        bind(schema_input_, Action::validation_changed);
        const int report_y = input_y + input_height + 12;
        const int report_height = std::max(90, y + height - report_y - 34);
        validation_output_ = new Fl_Multiline_Output(content_x, report_y, content_width, report_height,
                                                      "Validation report");
        validation_output_->align(FL_ALIGN_TOP_LEFT);
        validation_tab_->end();
    }

    static void make_caption(int x, int y, int width, const char* label) {
        auto* caption = new Fl_Box(x, y, width, 28, label);
        caption->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        caption->labelsize(10);
    }

    void set_status(std::string_view text) {
        status_->copy_label(std::string(text).c_str());
        status_->redraw();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        const auto set_active = [busy](Fl_Widget* widget) {
            if (widget == nullptr) return;
            if (busy) widget->deactivate();
            else widget->activate();
        };
        for (auto* widget : std::array<Fl_Widget*, 14U>{open_samples_, infer_button_, copy_schema_button_,
                 use_schema_button_,
                 load_instance_button_, load_schema_button_, validate_button_, sample_input_, instance_input_,
                 schema_input_, maximum_enum_values_, infer_enums_, infer_numeric_bounds_,
                 infer_string_patterns_}) {
            set_active(widget);
        }
        if (busy) {
            cancel_button_->activate();
            cancel_button_validation_->activate();
        } else {
            cancel_button_->deactivate();
            cancel_button_validation_->deactivate();
        }
    }

    template <typename Task>
    void launch(std::string status, Task task) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        set_busy(true);
        set_status(status);
        worker_ = std::jthread([this, task = std::move(task)](std::stop_token cancellation) mutable {
            Completion completion;
            try {
                completion = task(cancellation);
            } catch (const std::exception&) {
                completion.succeeded = false;
                completion.status = "The bounded JSON Schema operation could not be completed.";
            } catch (...) {
                completion.succeeded = false;
                completion.status = "The bounded JSON Schema operation could not be completed.";
            }
            {
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            }
            Fl::awake();
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    [[nodiscard]] std::optional<std::vector<std::filesystem::path>> choose_files(bool multiple,
                                                                                 std::string_view title) {
        Fl_Native_File_Chooser chooser;
        chooser.title(std::string(title).c_str());
        chooser.type(multiple ? Fl_Native_File_Chooser::BROWSE_MULTI_FILE
                              : Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
        chooser.filter("JSON files\t*.json\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return std::nullopt;
        std::vector<std::filesystem::path> selected;
        const auto count = multiple ? static_cast<std::size_t>(chooser.count()) : 1U;
        if (count == 0U || count > schema::kJsonSchemaMaximumSamples) {
            set_status("Select between 1 and 1,000 JSON sample files.");
            return std::nullopt;
        }
        selected.reserve(count);
        try {
            for (std::size_t index = 0U; index < count; ++index) {
                const char* raw = multiple ? chooser.filename(static_cast<int>(index)) : chooser.filename();
                if (raw == nullptr) {
                    set_status("The file chooser returned an incomplete selection.");
                    return std::nullopt;
                }
                auto path = path_from_utf8(raw);
                if (path.empty() || path_to_utf8(path).size() > 4'096U || is_remote_path(path)) {
                    set_status("Choose local JSON files with paths no longer than 4 KiB.");
                    return std::nullopt;
                }
                selected.push_back(std::move(path));
            }
        } catch (const std::exception&) {
            set_status("The selected file path could not be decoded as UTF-8.");
            return std::nullopt;
        }
        return selected;
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_ && worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded operation to stop.");
            }
            return;
        }
        if (action == Action::inference_changed) {
            if (busy_) return;
            sample_count_->copy_label("Sample text or options changed");
            clear_inference("Sample text or inference options changed. Infer again to refresh the candidate schema.");
            return;
        }
        if (action == Action::validation_changed) {
            if (!busy_) clear_validation("Validation inputs changed. Validate again to refresh the report.");
            return;
        }
        if (busy_) return;
        if (action == Action::open_samples) {
            const auto files = choose_files(true, "Choose JSON sample files");
            if (!files) return;
            const auto selected = *files;
            launch("Reading bounded local sample files…", [selected](std::stop_token cancellation) {
                Completion completion;
                completion.kind = CompletionKind::samples_loaded;
                std::string combined;
                for (std::size_t index = 0U; index < selected.size(); ++index) {
                    if (cancellation.stop_requested()) {
                        completion.status = "Sample loading was cancelled.";
                        return completion;
                    }
                    auto loaded = read_local_json_file(selected[index], "JSON Schema Sample");
                    if (const auto* error = std::get_if<OperationError>(&loaded)) {
                        completion.status = error->message;
                        return completion;
                    }
                    const auto& sample = std::get<std::string>(loaded);
                    const auto separator_size = index == 0U ? 0U : kSampleSeparator.size() + 2U;
                    if (combined.size() > schema::kJsonSchemaMaximumSampleBytes ||
                        separator_size > schema::kJsonSchemaMaximumSampleBytes - combined.size() ||
                        sample.size() > schema::kJsonSchemaMaximumSampleBytes -
                                            combined.size() - separator_size) {
                        completion.status = "The combined sample files exceed the 4 MiB limit.";
                        return completion;
                    }
                    if (index != 0U) combined.append("\n---\n");
                    combined.append(sample);
                }
                completion.succeeded = true;
                completion.text = std::move(combined);
                completion.sample_count = selected.size();
                completion.status = "Loaded " + std::to_string(selected.size()) +
                                    " local JSON sample file(s). The files remain unchanged.";
                return completion;
            });
            return;
        }
        if (action == Action::load_instance || action == Action::load_schema) {
            const bool is_instance = action == Action::load_instance;
            const auto files = choose_files(false, is_instance ? "Choose a JSON instance" : "Choose a JSON Schema");
            if (!files) return;
            const auto path = files->front();
            launch(is_instance ? "Reading the bounded local JSON instance…"
                               : "Reading the bounded local JSON Schema…",
                   [path, is_instance](std::stop_token cancellation) {
                Completion completion;
                completion.kind = is_instance ? CompletionKind::instance_loaded : CompletionKind::schema_loaded;
                if (cancellation.stop_requested()) {
                    completion.status = "File loading was cancelled.";
                    return completion;
                }
                auto loaded = read_local_json_file(path, is_instance ? "JSON Schema Instance" : "JSON Schema");
                if (const auto* error = std::get_if<OperationError>(&loaded)) {
                    completion.status = error->message;
                    return completion;
                }
                completion.succeeded = true;
                completion.text = std::get<std::string>(std::move(loaded));
                completion.status = is_instance ? "Loaded a local JSON instance; the source file remains unchanged."
                                                : "Loaded a local JSON Schema; the source file remains unchanged.";
                return completion;
            });
            return;
        }
        if (action == Action::infer) {
            const char* raw = sample_input_->value();
            const std::string input = raw == nullptr ? std::string{} : std::string(raw);
            auto split_result = split_samples(input);
            if (const auto* error = std::get_if<std::string>(&split_result)) {
                set_status(*error);
                return;
            }
            auto samples = std::get<std::vector<std::string>>(std::move(split_result));
            const char* max_raw = maximum_enum_values_->value();
            const std::string max_text = max_raw == nullptr ? std::string{} : std::string(max_raw);
            std::size_t maximum_enum_values = 0U;
            if (max_text.empty() || !std::all_of(max_text.begin(), max_text.end(), [](char value) {
                    return value >= '0' && value <= '9';
                })) {
                set_status("Maximum enum values must be a whole number from 0 through 64.");
                return;
            }
            try {
                maximum_enum_values = static_cast<std::size_t>(std::stoul(max_text));
            } catch (const std::exception&) {
                set_status("Maximum enum values must be a whole number from 0 through 64.");
                return;
            }
            if (maximum_enum_values > 64U) {
                set_status("Maximum enum values must be a whole number from 0 through 64.");
                return;
            }
            schema::JsonSchemaInferenceOptions options;
            options.maximum_enum_values = maximum_enum_values;
            options.infer_enumerations = infer_enums_->value() != 0;
            options.infer_numeric_bounds = infer_numeric_bounds_->value() != 0;
            options.infer_string_patterns = infer_string_patterns_->value() != 0;
            clear_inference("Inferring a candidate schema locally…");
            launch("Inferring required fields, types, nested shapes, and observed constraints…",
                   [samples = std::move(samples), options](std::stop_token cancellation) {
                Completion completion;
                completion.kind = CompletionKind::inferred;
                std::vector<std::string_view> views;
                views.reserve(samples.size());
                for (const auto& sample : samples) views.emplace_back(sample);
                auto result = schema::infer_json_schema(views, options, cancellation);
                if (const auto* error = std::get_if<OperationError>(&result)) {
                    completion.status = error->message;
                    return completion;
                }
                completion.inference = std::get<schema::JsonSchemaInferenceReport>(std::move(result));
                completion.succeeded = true;
                completion.status = "Candidate schema inferred. Review the schema and overfitting cautions before use.";
                return completion;
            });
            return;
        }
        if (action == Action::validate) {
            const char* raw_instance = instance_input_->value();
            const char* raw_schema = schema_input_->value();
            const std::string instance = raw_instance == nullptr ? std::string{} : std::string(raw_instance);
            const std::string schema_text = raw_schema == nullptr ? std::string{} : std::string(raw_schema);
            if (instance.size() > schema::kJsonSchemaMaximumDocumentBytes ||
                schema_text.size() > schema::kJsonSchemaMaximumDocumentBytes) {
                set_status("The JSON instance and schema are each limited to 1 MiB.");
                return;
            }
            clear_validation("Validating the JSON instance locally…");
            launch("Checking the JSON instance against the supported Draft 2020-12 assertion subset…",
                   [instance, schema_text](std::stop_token cancellation) {
                Completion completion;
                completion.kind = CompletionKind::validated;
                auto result = schema::validate_json_schema(instance, schema_text, cancellation);
                if (const auto* error = std::get_if<OperationError>(&result)) {
                    completion.status = error->message;
                    return completion;
                }
                completion.validation =
                    std::get<schema::JsonSchemaValidationReport>(std::move(result));
                completion.succeeded = true;
                completion.status = completion.validation->valid
                    ? "The instance satisfies the supported schema assertions."
                    : "The instance does not satisfy the schema; review the reported JSON Pointer locations.";
                return completion;
            });
            return;
        }
        if (action == Action::copy_schema) {
            if (current_schema_.empty()) {
                set_status("Infer a candidate schema before copying it.");
                return;
            }
            Fl::copy(current_schema_.c_str(), static_cast<int>(current_schema_.size()), 1);
            set_status("Candidate schema copied to the system clipboard.");
            return;
        }
        if (action == Action::use_candidate) {
            if (current_schema_.empty()) {
                set_status("Infer a candidate schema before using it for validation.");
                return;
            }
            schema_input_->value(current_schema_.c_str());
            tabs_->value(validation_tab_);
            clear_validation("Candidate schema copied into the validator. Add or load an instance and validate it.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) {
                if (busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
                return;
            }
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (!completed->succeeded) {
            if (completed->kind == CompletionKind::inferred) {
                clear_inference(completed->status);
            } else if (completed->kind == CompletionKind::validated) {
                clear_validation(completed->status);
            } else {
                set_status(completed->status);
            }
            return;
        }
        if (completed->kind == CompletionKind::samples_loaded) {
            sample_input_->value(completed->text.c_str());
            sample_count_->copy_label((std::to_string(completed->sample_count) +
                                       " sample file(s) loaded").c_str());
            clear_inference(completed->status);
            return;
        }
        if (completed->kind == CompletionKind::instance_loaded) {
            instance_input_->value(completed->text.c_str());
            clear_validation(completed->status);
            return;
        }
        if (completed->kind == CompletionKind::schema_loaded) {
            schema_input_->value(completed->text.c_str());
            clear_validation(completed->status);
            return;
        }
        if (completed->kind == CompletionKind::inferred && completed->inference) {
            const auto& report = *completed->inference;
            current_schema_ = report.schema_json;
            inference_output_->value(report.schema_json.c_str());
            inference_warnings_->value(format_inference_warnings(report).c_str());
            set_status(completed->status);
            return;
        }
        if (completed->kind == CompletionKind::validated && completed->validation) {
            const auto formatted = format_validation_report(*completed->validation);
            validation_output_->value(formatted.c_str());
            set_status(completed->status);
        }
    }

    void clear_inference(std::string_view status) {
        current_schema_.clear();
        if (inference_output_ != nullptr) inference_output_->value("No current candidate schema.");
        if (inference_warnings_ != nullptr) inference_warnings_->value("No current inference report.");
        if (status_ != nullptr) set_status(status);
    }

    void clear_validation(std::string_view status) {
        if (validation_output_ != nullptr) validation_output_->value("No current validation report.");
        if (status_ != nullptr) set_status(status);
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* tabs_{};
    Fl_Group* inference_tab_{};
    Fl_Group* validation_tab_{};
    Fl_Box* status_{};
    Fl_Box* sample_count_{};
    Fl_Button* open_samples_{};
    Fl_Button* infer_button_{};
    Fl_Button* copy_schema_button_{};
    Fl_Button* use_schema_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* load_instance_button_{};
    Fl_Button* load_schema_button_{};
    Fl_Button* validate_button_{};
    Fl_Button* cancel_button_validation_{};
    Fl_Int_Input* maximum_enum_values_{};
    Fl_Check_Button* infer_enums_{};
    Fl_Check_Button* infer_numeric_bounds_{};
    Fl_Check_Button* infer_string_patterns_{};
    Fl_Multiline_Input* sample_input_{};
    Fl_Multiline_Input* instance_input_{};
    Fl_Multiline_Input* schema_input_{};
    Fl_Multiline_Output* inference_warnings_{};
    Fl_Multiline_Output* inference_output_{};
    Fl_Multiline_Output* validation_output_{};
    std::array<ActionContext, 17U> contexts_{};
    std::size_t context_count_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::jthread worker_;
    std::string current_schema_;
    bool busy_{};
};

JsonSchemaWorkbenchWorkspace::JsonSchemaWorkbenchWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

JsonSchemaWorkbenchWorkspace::~JsonSchemaWorkbenchWorkspace() = default;

} // namespace nudglet::desktop
