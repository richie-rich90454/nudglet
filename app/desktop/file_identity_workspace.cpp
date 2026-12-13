// SPDX-License-Identifier: GPL-3.0-only
#include "file_identity_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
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

namespace identity = nudglet::diagnostics;
constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayBytes = 4'000U;
constexpr std::size_t kMaximumReportBytes = 32U * 1024U;
enum class Action { choose, inspect, cancel, clear };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::uint64_t run_id{};
    std::optional<identity::FileIdentityReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

// Escape display controls, bidi formatters, and direction-changing characters before
// filenames or parser text are placed in widgets. Truncation happens only between UTF-8
// sequences and keeps a strict byte cap.
[[nodiscard]] std::string safe_display(std::string_view input,
                                      std::size_t maximum = kMaximumDisplayBytes) {
    static constexpr std::pair<std::string_view, std::string_view> hidden_sequences[]{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}};

    std::string output;
    output.reserve(std::min(input.size(), maximum));
    const std::size_t content_limit = maximum >= 3U ? maximum - 3U : maximum;
    bool truncated = false;
    std::size_t offset = 0U;
    for (; offset < input.size();) {
        std::string_view piece;
        std::string escaped;
        bool matched_hidden = false;
        for (const auto& [sequence, replacement] : hidden_sequences) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                piece = replacement;
                offset += sequence.size();
                matched_hidden = true;
                break;
            }
        }
        if (matched_hidden) {
            // The replacement points to static storage in hidden_sequences.
        } else {
            const auto byte = static_cast<unsigned char>(input[offset]);
            if (byte < 0x20U || byte == 0x7fU) {
                escaped = " ";
                piece = escaped;
                ++offset;
            } else if (byte == static_cast<unsigned char>('@')) {
                escaped = "\\x40";
                piece = escaped;
                ++offset;
            } else if (byte < 0x80U) {
                piece = input.substr(offset, 1U);
                ++offset;
            } else {
                std::size_t sequence_length = 0U;
                if (byte >= 0xc2U && byte <= 0xdfU) sequence_length = 2U;
                else if (byte >= 0xe0U && byte <= 0xefU) sequence_length = 3U;
                else if (byte >= 0xf0U && byte <= 0xf4U) sequence_length = 4U;
                bool valid_sequence = sequence_length != 0U && input.size() - offset >= sequence_length;
                if (valid_sequence) {
                    for (std::size_t index = 1U; index < sequence_length; ++index) {
                        const auto continuation = static_cast<unsigned char>(input[offset + index]);
                        if ((continuation & 0xc0U) != 0x80U) valid_sequence = false;
                    }
                }
                if (valid_sequence && sequence_length == 3U) {
                    const auto second = static_cast<unsigned char>(input[offset + 1U]);
                    if ((byte == 0xe0U && second < 0xa0U) || (byte == 0xedU && second >= 0xa0U))
                        valid_sequence = false;
                } else if (valid_sequence && sequence_length == 4U) {
                    const auto second = static_cast<unsigned char>(input[offset + 1U]);
                    if ((byte == 0xf0U && second < 0x90U) || (byte == 0xf4U && second >= 0x90U))
                        valid_sequence = false;
                }
                if (valid_sequence) {
                    piece = input.substr(offset, sequence_length);
                    offset += sequence_length;
                } else {
                    constexpr char hex[] = "0123456789ABCDEF";
                    escaped = "\\x00";
                    escaped[2] = hex[byte >> 4U];
                    escaped[3] = hex[byte & 0x0fU];
                    piece = escaped;
                    ++offset;
                }
            }
        }
        if (piece.size() > content_limit - std::min(content_limit, output.size())) {
            truncated = true;
            break;
        }
        output.append(piece);
    }
    if (offset < input.size()) truncated = true;
    if (truncated && maximum >= 3U) output.append("...");
    return output;
}

[[nodiscard]] OperationResult<identity::FileIdentityReport> inspect_locally(
    const std::filesystem::path& path, std::string_view declared_mime_type,
    std::size_t maximum_header_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "File identity inspection was cancelled."};
    }
    if (maximum_header_bytes != kFileIdentityWorkspaceMaximumHeaderBytes) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The signature inspection byte limit is invalid."};
    }
    auto result = declared_mime_type.empty()
                      ? identity::inspect_file_identity(path)
                      : identity::inspect_file_identity(path, declared_mime_type);
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "File identity inspection was cancelled."};
    }
    return result;
}

[[nodiscard]] std::string safe_error_summary(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input: return "The selected file or MIME value is invalid.";
    case nudglet::OperationErrorCode::not_found: return "The selected file no longer exists.";
    case nudglet::OperationErrorCode::permission_denied: return "Permission was denied while reading the selected file.";
    case nudglet::OperationErrorCode::io_error: return "The selected file could not be read completely.";
    case nudglet::OperationErrorCode::cancelled: return "Inspection was cancelled. No report was retained.";
    case nudglet::OperationErrorCode::unsupported: return "This file could not be inspected by the available signature checks.";
    case nudglet::OperationErrorCode::internal_error: return "File identity inspection failed unexpectedly.";
    }
    return "File identity inspection failed.";
}

} // namespace

class FileIdentityWorkspace::Impl final {
public:
    Impl(Fl_Tabs& parent, FileIdentityWorkspaceServices services)
        : parent_(&parent), services_(std::move(services)) {
        if (!services_.inspect) services_.inspect = inspect_locally;
        build_ui();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void mime_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->updating_controls_) self->mime_changed();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->poll();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(12);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(action_callback, context.get());
        contexts_.push_back(std::move(context));
        return button;
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "File Identity & Signature Doctor");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "File Identity & Signature Doctor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 38, full, 45,
            "Compare bounded file-signature and structure evidence with the filename and an optional declared MIME type. This checks headers; it does not establish that the entire file is safe or intact.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        choose_ = add_button(left, y + 92, 180, "Choose a local file…", Action::choose);
        inspect_ = add_button(left + 192, y + 92, 150, "Inspect locally", Action::inspect, true);
        cancel_ = add_button(left + 354, y + 92, 108, "Cancel inspection", Action::cancel);
        clear_ = add_button(left + 474, y + 92, 92, "Clear", Action::clear);
        selected_ = new Fl_Box(left, y + 130, full, 28, "No file selected");
        selected_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        mime_ = new Fl_Input(left + 126, y + 166, std::max(120, full - 126), 28,
                             "Declared MIME type");
        mime_->align(FL_ALIGN_LEFT);
        mime_->maximum_size(static_cast<int>(kFileIdentityWorkspaceMaximumMimeBytes));
        mime_->when(FL_WHEN_CHANGED);
        mime_->callback(mime_changed_callback, this);
        status_ = new Fl_Box(left, y + 204, full, 32, "Choose one local file to inspect.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        report_ = new Fl_Multiline_Input(left, y + 242, full,
            std::max(120, height - 270), "Signature and structure findings");
        report_->align(FL_ALIGN_TOP_LEFT);
        report_->readonly(1);
        report_->wrap(1);
        page_->end();
        parent_->end();
        refresh_buttons();
    }

    void set_status(std::string_view text) {
        const auto safe = "Status: " + safe_display(text, 500U);
        status_->copy_label(safe.c_str());
    }

    void refresh_buttons() {
        choose_->activate();
        if (path_.empty() || busy_) inspect_->deactivate();
        else inspect_->activate();
        set_active(cancel_, (busy_ ? 1 : 0) != 0);
        clear_->activate();
        mime_->activate();
    }

    void invalidate_run() {
        ++revision_;
        cancellation_id_.reset();
        if (busy_ && worker_.joinable()) worker_.request_stop();
    }

    void choose_file() {
        std::optional<std::filesystem::path> selected_path;
        try {
            if (services_.choose_file) {
                selected_path = services_.choose_file();
            } else {
                Fl_Native_File_Chooser chooser;
                chooser.title("Select a local file for signature inspection");
                chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
                chooser.options(0);
                chooser.filter("All files\t*");
                const int result = chooser.show();
                if (result < 0) {
                    set_status("The local file picker could not open.");
                    return;
                }
                if (result != 0) return;
                const char* filename = chooser.filename();
                if (filename == nullptr || filename[0] == '\0') return;
                selected_path = std::filesystem::u8path(filename);
            }
        } catch (...) {
            set_status("The local file picker could not return a usable path.");
            return;
        }
        if (!selected_path || selected_path->empty()) return;
        try {
            if (path_to_utf8(*selected_path).size() > kFileIdentityWorkspaceMaximumPathBytes) {
                set_status("The selected path exceeds the 16 KiB path limit.");
                return;
            }
        } catch (...) {
            set_status("The selected path could not be represented as UTF-8.");
            return;
        }

        invalidate_run();
        path_ = std::move(*selected_path);
        report_->value("");
        try {
            const auto name = safe_display(path_to_utf8(path_.filename()), 1'000U);
            const auto label = "Selected local file: " + name;
            selected_->copy_label(label.c_str());
        } catch (...) {
            selected_->copy_label("Selected local file");
        }
        set_status(busy_ ? "A new local file was selected; the previous inspection will be discarded."
                         : "The selected file is read locally and will not be modified.");
        refresh_buttons();
    }

    void inspect() {
        if (busy_) return;
        if (path_.empty()) {
            set_status("Choose one local file first.");
            return;
        }
        const char* mime_value = mime_->value();
        const std::string declared_mime = mime_value == nullptr ? "" : mime_value;
        if (declared_mime.size() > kFileIdentityWorkspaceMaximumMimeBytes) {
            set_status("The declared MIME value exceeds the 256 byte limit.");
            return;
        }
        const auto selected_path = path_;
        report_->value("");
        const auto run_id = ++revision_;
        active_run_id_ = run_id;
        cancellation_id_.reset();
        busy_ = true;
        refresh_buttons();
        set_status("Reading at most 512 bytes of signature and structure evidence locally…");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        worker_ = std::jthread([this, selected_path, declared_mime, run_id](std::stop_token cancellation) {
            Completion completion;
            completion.run_id = run_id;
            try {
                auto result = services_.inspect(selected_path, declared_mime,
                    kFileIdentityWorkspaceMaximumHeaderBytes, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.error = *error;
                } else {
                    completion.report = std::get<identity::FileIdentityReport>(std::move(result));
                }
            } catch (...) {
                completion.error = nudglet::OperationError{
                    nudglet::OperationErrorCode::internal_error,
                    "File identity inspection failed unexpectedly."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completion);
            }
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void cancel() {
        if (!busy_ || !worker_.joinable()) return;
        cancellation_id_ = active_run_id_;
        ++revision_;
        worker_.request_stop();
        report_->value("");
        cancel_->deactivate();
        set_status("Cancellation requested; any completed result will be discarded.");
    }

    void poll() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) {
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        refresh_buttons();
        if (completion->run_id != revision_) {
            if (cancellation_id_ && *cancellation_id_ == completion->run_id) {
                set_status("Inspection was cancelled. No report was retained.");
                cancellation_id_.reset();
            }
            return;
        }
        if (completion->error) {
            set_status(safe_error_summary(completion->error->code));
            return;
        }
        if (!completion->report) {
            set_status("No file identity report was returned.");
            return;
        }
        render_report(*completion->report);
        set_status("Local inspection complete. No file data was changed.");
    }

    void render_report(const identity::FileIdentityReport& result) {
        std::string text;
        try {
            text.append("File: ").append(safe_display(path_to_utf8(path_.filename())));
        } catch (...) {
            text.append("File: selected local file");
        }
        text.append("\nState: ").append(identity::to_string(result.state));
        text.append("\nDetected format: ").append(safe_display(result.format_name));
        text.append("\nActual extension: ").append(safe_display(result.actual_extension));
        text.append("\nExpected extensions: ");
        if (result.expected_extensions.empty()) text.append("not available");
        const auto extension_count = std::min<std::size_t>(result.expected_extensions.size(), 32U);
        for (std::size_t index = 0U; index < extension_count; ++index) {
            if (index > 0U) text.append(", ");
            text.append(safe_display(result.expected_extensions[index], 256U));
        }
        if (extension_count < result.expected_extensions.size()) text.append(", …");
        text.append("\nExtension mismatch: ").append(result.extension_mismatch ? "yes" : "no");
        text.append("\nStructure: ").append(identity::to_string(result.structure_state));
        text.append("\nStructure note: ").append(safe_display(result.structure_explanation));
        text.append("\nSignature note: ").append(safe_display(result.explanation));
        if (result.declared_mime_type)
            text.append("\nDeclared MIME: ").append(safe_display(*result.declared_mime_type, 256U));
        if (result.detected_mime_type)
            text.append("\nDetected MIME: ").append(safe_display(*result.detected_mime_type, 256U));
        text.append("\nMIME comparison available: ").append(result.mime_comparison_available ? "yes" : "no");
        if (result.mime_comparison_available)
            text.append("\nMIME mismatch: ").append(result.mime_mismatch ? "yes" : "no");
        text.append("\nFilename indicators:");
        if (result.filename_indicators.empty()) text.append(" none detected");
        const auto indicator_count = std::min<std::size_t>(result.filename_indicators.size(), 32U);
        for (std::size_t index = 0U; index < indicator_count; ++index)
            text.append("\n  • ").append(identity::to_string(result.filename_indicators[index]));
        if (indicator_count < result.filename_indicators.size()) text.append("\n  … more indicators omitted");
        text.append("\n\nThis bounded header review does not establish full-file integrity, safety, or authenticity.");
        if (text.size() > kMaximumReportBytes) {
            text.resize(kMaximumReportBytes - 3U);
            text.append("...");
        }
        report_->value(text.c_str());
    }

    void mime_changed() {
        invalidate_run();
        report_->value("");
        set_status(path_.empty()
                       ? "Choose one local file to inspect."
                       : "The declared MIME value changed; any previous result was cleared.");
    }

    void clear() {
        invalidate_run();
        path_.clear();
        selected_->copy_label("No file selected");
        updating_controls_ = true;
        mime_->value("");
        updating_controls_ = false;
        report_->value("");
        set_status("Choose one local file to inspect.");
        refresh_buttons();
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose: choose_file(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel: cancel(); break;
        case Action::clear: clear(); break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_{};
    Fl_Button* inspect_{};
    Fl_Button* cancel_{};
    Fl_Button* clear_{};
    Fl_Box* selected_{};
    Fl_Box* status_{};
    Fl_Input* mime_{};
    Fl_Multiline_Input* report_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    FileIdentityWorkspaceServices services_;
    std::filesystem::path path_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::uint64_t revision_{};
    std::uint64_t active_run_id_{};
    std::optional<std::uint64_t> cancellation_id_;
    bool busy_{};
    bool updating_controls_{};
};

FileIdentityWorkspace::FileIdentityWorkspace(Fl_Tabs& parent_tabs, FileIdentityWorkspaceServices services)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(services))) {}
FileIdentityWorkspace::~FileIdentityWorkspace() = default;

} // namespace nudglet::desktop
