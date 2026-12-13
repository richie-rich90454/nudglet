// SPDX-License-Identifier: GPL-3.0-only
#include "encoding_line_ending_doctor_workspace.h"

#include "nudglet/diagnostics/encoding_line_endings.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace nudglet::desktop {
namespace {

namespace encoding = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayedReportBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedPreviewBytes = 8U << 20U;
constexpr std::size_t kRawExcerptBytes = 64U;

enum class Action {
    load_file,
    diagnose,
    cancel,
    use_pasted_text,
    source_changed,
    options_changed,
    copy_utf8,
    use_utf8,
    copy_mojibake,
    use_mojibake
};

enum class CompletionKind { loaded, diagnosis };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::diagnosis};
    bool succeeded{};
    std::string status;
    std::string report;
    std::string utf8_preview;
    std::string mojibake_preview;
    std::string loaded_bytes;
    bool has_report{};
    bool has_utf8_preview{};
    bool has_mojibake_preview{};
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
    const auto& native = path.native();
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

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_local_source_bytes(const std::filesystem::path& path) {
    if (path.empty() || path_to_utf8(path).size() > 4'096U || is_remote_path(path)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
            "Choose an ordinary local file with a path no longer than 4 KiB."};
    }
    std::error_code filesystem_error;
    const auto link_status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(link_status)) {
        return nudglet::OperationError{filesystem_error ? nudglet::OperationErrorCode::io_error
                                                        : nudglet::OperationErrorCode::invalid_input,
            "The selected source is not an ordinary local file."};
    }
    const auto file_size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
            "The selected local file size could not be read."};
    }
    if (file_size > encoding::kEncodingDoctorMaximumInputBytes) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
            "Encoding Doctor accepts at most 1 MiB of source bytes."};
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
            "The selected local file could not be opened for reading."};
    }
    std::string bytes(static_cast<std::size_t>(file_size), '\0');
    if (!bytes.empty()) {
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (input.gcount() != static_cast<std::streamsize>(bytes.size())) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                "The selected local file changed or could not be read completely."};
        }
    }
    return bytes;
}

void append_bounded(std::string& output, std::string_view text, std::size_t maximum,
                    bool& truncated) {
    if (truncated) return;
    const auto remaining = maximum - std::min(output.size(), maximum);
    if (text.size() > remaining) {
        constexpr std::string_view marker = "\n[Further output omitted at the desktop display limit.]\n";
        if (marker.size() <= remaining) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] std::string format_encoding_report(const encoding::EncodingLineEndingReport& report) {
    std::string output;
    output.reserve(16'384U);
    bool truncated = false;
    std::ostringstream summary;
    summary << "Source bytes: " << report.input_bytes << "\nEncoding: "
            << (report.detected_encoding ? report.detected_encoding_name : "not determined")
            << "\nDetection method: "
            << (report.detection_method.empty() ? "unavailable" : report.detection_method)
            << "\nDetection confidence: " << report.detection_confidence << "%\nByte-order mark: "
            << (report.has_byte_order_mark ? "present" : "not present")
            << (report.byte_order_mark_removed ? " (removed from UTF-8 preview)" : "")
            << "\nInvalid byte offset: ";
    if (report.invalid_byte_offset) summary << *report.invalid_byte_offset;
    else summary << "none reported";
    summary << "\nInvalid sequences replaced in preview: "
            << (report.converted_invalid_sequences ? "yes, by explicit option" : "no")
            << "\nLikely mojibake: " << (report.likely_mojibake ? "yes" : "no")
            << "\nLine endings: " << report.line_count << " lines; CRLF=" << report.crlf_count
            << ", LF=" << report.lf_count << ", CR=" << report.cr_count
            << (report.mixed_line_endings ? " (mixed styles)" : "")
            << "\nUTF-8 preview: " << (report.utf8_preview ? "available" : "unavailable")
            << "\nMojibake candidate: " << (report.mojibake_repair_preview ? "available" : "not offered")
            << "\nFindings: " << report.findings.size()
            << (report.findings_truncated ? " (core report truncated)" : "")
            << "\n\nRaw source excerpt (first " << std::min(report.source_preview.size(), kRawExcerptBytes)
            << " bytes, hexadecimal):";
    append_bounded(output, summary.str(), kMaximumDisplayedReportBytes, truncated);

    constexpr char hex[] = "0123456789ABCDEF";
    const auto excerpt_size = std::min(report.source_preview.size(), kRawExcerptBytes);
    for (std::size_t index = 0U; index < excerpt_size && !truncated; ++index) {
        const auto byte = static_cast<unsigned char>(report.source_preview[index]);
        char pair[]{' ', hex[byte >> 4U], hex[byte & 0x0FU]};
        append_bounded(output, std::string_view(pair, sizeof(pair)), kMaximumDisplayedReportBytes,
                       truncated);
    }
    if (report.source_preview.size() > excerpt_size) {
        append_bounded(output, " …", kMaximumDisplayedReportBytes, truncated);
    }
    append_bounded(output, "\n\n", kMaximumDisplayedReportBytes, truncated);

    if (!report.encoding_candidates.empty()) {
        append_bounded(output, "Automatic-detection candidates:\n", kMaximumDisplayedReportBytes, truncated);
        for (const auto& candidate : report.encoding_candidates) {
            std::ostringstream line;
            line << "  " << candidate.name << ": " << candidate.confidence << "%\n";
            append_bounded(output, line.str(), kMaximumDisplayedReportBytes, truncated);
        }
        append_bounded(output, "\n", kMaximumDisplayedReportBytes, truncated);
    }

    if (report.findings.empty()) {
        append_bounded(output, "No encoding or line-ending findings were reported.\n",
                       kMaximumDisplayedReportBytes, truncated);
    }
    for (const auto& finding : report.findings) {
        if (truncated) break;
        std::ostringstream line;
        line << finding.severity << ": " << encoding::to_string(finding.kind);
        if (finding.byte_offset) line << " at byte " << *finding.byte_offset;
        line << "\n  " << finding.explanation << "\n\n";
        append_bounded(output, line.str(), kMaximumDisplayedReportBytes, truncated);
    }
    return output;
}

[[nodiscard]] std::string preview_for_display(std::string_view text) {
    std::string display;
    display.reserve(std::min(text.size(), kMaximumDisplayedPreviewBytes));
    constexpr char hex[] = "0123456789ABCDEF";
    bool truncated = false;
    for (const unsigned char byte : text) {
        if (truncated) break;
        if (byte == '\r' || byte == '\0' || (byte < 0x20U && byte != '\n' && byte != '\t') ||
            byte == 0x7FU) {
            char escaped[]{'\\', 'x', hex[byte >> 4U], hex[byte & 0x0FU]};
            append_bounded(display, std::string_view(escaped, sizeof(escaped)),
                           kMaximumDisplayedPreviewBytes, truncated);
        } else {
            const char character = static_cast<char>(byte);
            append_bounded(display, std::string_view(&character, 1U),
                           kMaximumDisplayedPreviewBytes, truncated);
        }
    }
    return display;
}

[[nodiscard]] std::string error_status(std::string_view operation,
                                       const nudglet::OperationError& error) {
    return std::string(operation) + " could not complete (" + std::string(nudglet::to_string(error.code)) +
           "): " + error.message;
}

[[nodiscard]] std::optional<int> parse_confidence(const char* value) {
    if (value == nullptr || value[0] == '\0') return std::nullopt;
    int parsed = 0;
    const std::string_view text(value);
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < 0 || parsed > 100) {
        return std::nullopt;
    }
    return parsed;
}

[[nodiscard]] Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* box = new Fl_Box(x, y, width, 20, label);
    box->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(12);
    return box;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label) {
    auto* button = new Fl_Button(x, y, width, 30, label);
    button->labelsize(11);
    return button;
}

} // namespace

class EncodingLineEndingDoctorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        const int x = parent_tabs.x();
        const int y = parent_tabs.y();
        const int width = parent_tabs.w();
        const int height = parent_tabs.h();
        const int left = x + 12;
        const int full_width = std::max(200, width - 24);

        parent_tabs.begin();
        page_ = new Fl_Group(x, y, width, height, "Encoding & Line Ending Doctor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 7, full_width, 38,
            "Diagnose text bytes locally and review UTF-8, newline, or mojibake-repair previews. "
            "The source file is never modified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        status_ = new Fl_Box(left, y + 45, full_width, 25, "Ready. Paste UTF-8 text or open a raw local file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int action_y = y + 72;
        load_button_ = make_button(left, action_y, 156, "Open raw local file…");
        diagnose_button_ = make_button(left + 164, action_y, 126, "Diagnose text");
        diagnose_button_->labelfont(FL_HELVETICA_BOLD);
        cancel_button_ = make_button(left + 298, action_y, 82, "Cancel");
        cancel_button_->deactivate();
        use_pasted_button_ = make_button(left + 388, action_y, 148, "Switch to pasted text");
        use_pasted_button_->tooltip("Switch away from exact bytes loaded from a file and use the editable UTF-8 text field instead.");
        bind(use_pasted_button_, Action::use_pasted_text);
        auto* local_note = new Fl_Box(left + 544, action_y, std::max(100, full_width - 544), 30,
            "Automatic legacy detection is conservative; choose an encoding when you know it.");
        local_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        local_note->labelsize(10);

        const int encoding_y = action_y + 35;
        auto* encoding_label = new Fl_Box(left, encoding_y, 76, 28, "Source encoding");
        encoding_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        encoding_label->labelsize(11);
        encoding_choice_ = new Fl_Choice(left + 78, encoding_y, 180, 28);
        encoding_choice_->add("Automatic (UTF-8 preferred)");
        encoding_choice_->add("UTF-8");
        encoding_choice_->add("UTF-16 little-endian");
        encoding_choice_->add("UTF-16 big-endian");
        encoding_choice_->add("UTF-32 little-endian");
        encoding_choice_->add("UTF-32 big-endian");
        encoding_choice_->add("Windows-1252");
        encoding_choice_->add("ISO-8859-1");
        encoding_choice_->add("Shift_JIS");
        encoding_choice_->add("GB18030");
        encoding_choice_->add("Big5");
        encoding_choice_->add("Windows-1250");
        encoding_choice_->add("Windows-1251");
        encoding_choice_->add("ISO-8859-2");
        encoding_choice_->value(0);
        bind(encoding_choice_, Action::options_changed);

        auto* endings_label = new Fl_Box(left + 272, encoding_y, 82, 28, "Line endings");
        endings_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        endings_label->labelsize(11);
        line_endings_choice_ = new Fl_Choice(left + 352, encoding_y, 126, 28);
        line_endings_choice_->add("Preserve");
        line_endings_choice_->add("LF");
        line_endings_choice_->add("CRLF");
        line_endings_choice_->add("CR");
        line_endings_choice_->value(0);
        bind(line_endings_choice_, Action::options_changed);

        auto* confidence_label = new Fl_Box(left + 494, encoding_y, 184, 28,
            "Minimum auto-detection confidence");
        confidence_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        confidence_label->labelsize(10);
        confidence_input_ = new Fl_Int_Input(left + 682, encoding_y, 50, 28);
        confidence_input_->maximum_size(3);
        confidence_input_->value("80");
        confidence_input_->tooltip("Integer from 0 to 100. Lower-confidence legacy conversions are withheld.");
        bind(confidence_input_, Action::options_changed);

        const int option_y = encoding_y + 31;
        replace_invalid_ = new Fl_Check_Button(left, option_y, 260, 24,
            "Replace invalid sequences with U+FFFD");
        preserve_bom_ = new Fl_Check_Button(left + 272, option_y, 190, 24,
            "Preserve recognized BOM");
        offer_mojibake_ = new Fl_Check_Button(left + 470, option_y, 220, 24,
            "Offer mojibake repair candidate");
        offer_mojibake_->value(1);
        replace_invalid_->tooltip("Off by default. Enabling this creates a preview with U+FFFD in place of invalid bytes.");
        preserve_bom_->tooltip("Retain a matching recognized UTF-8/UTF-16/UTF-32 BOM in the UTF-8 preview.");
        offer_mojibake_->tooltip("Create a conservative Western-encoding repair candidate when common mojibake markers are present.");
        bind(replace_invalid_, Action::options_changed);
        bind(preserve_bom_, Action::options_changed);
        bind(offer_mojibake_, Action::options_changed);

        const int source_y = option_y + 29;
        const int source_height = std::max(90, std::min(190, height / 4));
        source_input_ = new Fl_Multiline_Input(left, source_y, full_width, source_height,
            "Source bytes as UTF-8 text (up to 1 MiB); files opened above retain their exact raw bytes");
        source_input_->align(FL_ALIGN_TOP_LEFT);
        source_input_->textsize(12);
        source_input_->maximum_size(static_cast<int>(encoding::kEncodingDoctorMaximumInputBytes));
        source_input_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        source_input_->tooltip("Paste UTF-8 text here, or open a local file to preserve exact bytes including UTF-16 NULs and malformed sequences.");
        bind(source_input_, Action::source_changed);

        const int report_y = source_y + source_height + 10;
        report_output_ = new Fl_Multiline_Output(left, report_y, full_width, 137,
                                                  "Diagnosis, line-ending counts, encoding candidates, findings, and raw-byte excerpt");
        report_output_->align(FL_ALIGN_TOP_LEFT);
        report_output_->textsize(11);

        const int preview_y = report_y + 145;
        const int gap = 10;
        const int half_width = (full_width - gap) / 2;
        const int preview_height = std::max(90, y + height - preview_y - 48);
        utf8_output_ = new Fl_Multiline_Output(left, preview_y, half_width, preview_height,
            "UTF-8 / line-ending preview (escaped ASCII controls are display-only)");
        utf8_output_->align(FL_ALIGN_TOP_LEFT);
        utf8_output_->textsize(11);
        mojibake_output_ = new Fl_Multiline_Output(left + half_width + gap, preview_y, half_width,
            preview_height, "Mojibake repair candidate (review separately)");
        mojibake_output_->align(FL_ALIGN_TOP_LEFT);
        mojibake_output_->textsize(11);

        copy_utf8_button_ = make_button(left, y + height - 38, 132, "Copy UTF-8 preview");
        use_utf8_button_ = make_button(left + 140, y + height - 38, 182, "Use preview as input");
        copy_mojibake_button_ = make_button(left + half_width + gap, y + height - 38, 160,
                                             "Copy repair candidate");
        use_mojibake_button_ = make_button(left + half_width + gap + 168, y + height - 38, 188,
                                            "Use candidate as input");
        for (auto* button : std::array<Fl_Button*, 4U>{copy_utf8_button_, use_utf8_button_,
                                                        copy_mojibake_button_, use_mojibake_button_}) {
            button->deactivate();
        }
        bind(load_button_, Action::load_file);
        bind(diagnose_button_, Action::diagnose);
        bind(cancel_button_, Action::cancel);
        bind(copy_utf8_button_, Action::copy_utf8);
        bind(use_utf8_button_, Action::use_utf8);
        bind(copy_mojibake_button_, Action::copy_mojibake);
        bind(use_mojibake_button_, Action::use_mojibake);

        page_->end();
        parent_tabs.end();
        set_busy(false);
        clear_results();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (parent_tabs_ != nullptr && page_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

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

    void bind(Fl_Widget* widget, Action action) {
        if (widget == nullptr || context_count_ >= contexts_.size()) return;
        contexts_[context_count_] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[context_count_]);
        ++context_count_;
    }

    void set_status(std::string_view text) {
        if (status_ != nullptr) {
            status_->copy_label(std::string(text).c_str());
            status_->redraw();
        }
    }

    void clear_results() {
        utf8_preview_.reset();
        mojibake_preview_.reset();
        if (report_output_ != nullptr) report_output_->value("No diagnosis report is current.");
        if (utf8_output_ != nullptr) utf8_output_->value("No UTF-8 preview is current.");
        if (mojibake_output_ != nullptr) mojibake_output_->value("No mojibake candidate is current.");
        for (auto* button : std::array<Fl_Button*, 4U>{copy_utf8_button_, use_utf8_button_,
                                                        copy_mojibake_button_, use_mojibake_button_}) {
            if (button != nullptr) button->deactivate();
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        for (auto* widget : std::array<Fl_Widget*, 10U>{load_button_, diagnose_button_,
                use_pasted_button_, source_input_, encoding_choice_, line_endings_choice_,
                confidence_input_, replace_invalid_, preserve_bom_, offer_mojibake_}) {
            if (widget == nullptr) continue;
            if (busy) widget->deactivate();
            else widget->activate();
        }
        if (busy) {
            cancel_button_->activate();
            copy_utf8_button_->deactivate();
            use_utf8_button_->deactivate();
            copy_mojibake_button_->deactivate();
            use_mojibake_button_->deactivate();
        } else {
            cancel_button_->deactivate();
        }
    }

    template <typename Task>
    void launch(std::string status, Task task) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status(status);
        try {
            worker_ = std::jthread([this, task = std::move(task)](std::stop_token cancellation) mutable {
                Completion completion;
                try {
                    completion = task(cancellation);
                } catch (const std::exception&) {
                    completion.succeeded = false;
                    completion.status = "The bounded local Encoding Doctor operation could not be completed.";
                } catch (...) {
                    completion.succeeded = false;
                    completion.status = "The bounded local Encoding Doctor operation could not be completed.";
                }
                {
                    std::lock_guard lock(completion_mutex_);
                    completion_ = std::move(completion);
                }
                Fl::awake();
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_ && worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded local operation to stop.");
            }
            return;
        }
        if (action == Action::source_changed || action == Action::options_changed) {
            if (busy_ || updating_ui_) return;
            if (action == Action::source_changed && raw_file_loaded_) {
                raw_file_bytes_.clear();
                raw_file_loaded_ = false;
                source_input_->readonly(0);
                set_status("Source text edited. The prior raw-file bytes were cleared; diagnosis will use the UTF-8 text field.");
            } else {
                set_status("Inputs or options changed. Diagnose again to refresh the previews.");
            }
            clear_results();
            return;
        }
        if (busy_) return;

        if (action == Action::use_pasted_text) {
            raw_file_bytes_.clear();
            raw_file_loaded_ = false;
            updating_ui_ = true;
            source_input_->readonly(0);
            source_input_->value("");
            updating_ui_ = false;
            clear_results();
            set_status("Pasted-text mode is active. Enter UTF-8 text or open a raw local file again.");
            return;
        }

        if (action == Action::load_file) {
            Fl_Native_File_Chooser chooser;
            chooser.title("Open raw local text bytes");
            chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
            chooser.options(0);
            chooser.filter("Text files\t*.txt\nCSV files\t*.csv\nAll files\t*");
            if (chooser.show() != 0 || chooser.filename() == nullptr || chooser.filename()[0] == '\0') {
                if (chooser.error() != 0) set_status("The local file picker could not open.");
                return;
            }
            std::filesystem::path path;
            try {
                path = path_from_utf8(chooser.filename());
            } catch (const std::exception&) {
                set_status("The selected path could not be decoded as UTF-8.");
                return;
            }
            launch("Reading exact local source bytes…", [path](std::stop_token cancellation) {
                Completion completion;
                completion.kind = CompletionKind::loaded;
                if (cancellation.stop_requested()) {
                    completion.status = "Local file loading was cancelled.";
                    return completion;
                }
                auto result = read_local_source_bytes(path);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.status = error_status("File loading", *error);
                    return completion;
                }
                completion.loaded_bytes = std::get<std::string>(std::move(result));
                completion.succeeded = true;
                completion.status = "Exact raw file bytes are loaded for diagnosis. The source file will not be changed.";
                return completion;
            });
            return;
        }

        if (action == Action::diagnose) {
            const auto confidence = parse_confidence(confidence_input_->value());
            if (!confidence) {
                set_status("Set minimum detection confidence to an integer from 0 to 100.");
                return;
            }
            std::string source = raw_file_loaded_ ? raw_file_bytes_
                : (source_input_->value() == nullptr ? "" : source_input_->value());
            if (source.size() > encoding::kEncodingDoctorMaximumInputBytes) {
                set_status("Encoding Doctor accepts at most 1 MiB of source bytes.");
                return;
            }

            encoding::EncodingLineEndingOptions options;
            const auto source_encoding = encoding_choice_->value();
            switch (source_encoding) {
            case 0: options.source_encoding = encoding::TextEncoding::automatic; break;
            case 1: options.source_encoding = encoding::TextEncoding::utf8; break;
            case 2: options.source_encoding = encoding::TextEncoding::utf16_le; break;
            case 3: options.source_encoding = encoding::TextEncoding::utf16_be; break;
            case 4: options.source_encoding = encoding::TextEncoding::utf32_le; break;
            case 5: options.source_encoding = encoding::TextEncoding::utf32_be; break;
            case 6: options.source_encoding = encoding::TextEncoding::windows_1252; break;
            case 7: options.source_encoding = encoding::TextEncoding::iso_8859_1; break;
            case 8: options.source_encoding = encoding::TextEncoding::shift_jis; break;
            case 9: options.source_encoding = encoding::TextEncoding::gb18030; break;
            case 10: options.source_encoding = encoding::TextEncoding::big5; break;
            case 11: options.source_encoding = encoding::TextEncoding::windows_1250; break;
            case 12: options.source_encoding = encoding::TextEncoding::windows_1251; break;
            case 13: options.source_encoding = encoding::TextEncoding::iso_8859_2; break;
            default:
                set_status("Choose a supported source encoding.");
                return;
            }
            switch (line_endings_choice_->value()) {
            case 0: options.target_line_endings = encoding::LineEndingStyle::preserve; break;
            case 1: options.target_line_endings = encoding::LineEndingStyle::lf; break;
            case 2: options.target_line_endings = encoding::LineEndingStyle::crlf; break;
            case 3: options.target_line_endings = encoding::LineEndingStyle::cr; break;
            default:
                set_status("Choose a supported line-ending preview style.");
                return;
            }
            options.minimum_detection_confidence = *confidence;
            options.replace_invalid_sequences = replace_invalid_->value() != 0;
            options.preserve_byte_order_mark = preserve_bom_->value() != 0;
            options.offer_mojibake_repair = offer_mojibake_->value() != 0;

            launch("Diagnosing source bytes locally…", [source = std::move(source), options](std::stop_token cancellation) {
                Completion completion;
                auto result = encoding::diagnose_encoding_and_line_endings(source, options, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.status = error_status("Diagnosis", *error);
                    return completion;
                }
                const auto& report = std::get<encoding::EncodingLineEndingReport>(result);
                completion.kind = CompletionKind::diagnosis;
                completion.succeeded = true;
                completion.report = format_encoding_report(report);
                completion.has_report = true;
                if (report.utf8_preview) {
                    completion.utf8_preview = *report.utf8_preview;
                    completion.has_utf8_preview = true;
                }
                if (report.mojibake_repair_preview) {
                    completion.mojibake_preview = *report.mojibake_repair_preview;
                    completion.has_mojibake_preview = true;
                }
                if (!completion.has_utf8_preview) {
                    completion.status = "Diagnosis complete, but no UTF-8 preview is available. Review findings or choose an explicit source encoding.";
                } else if (report.likely_mojibake && !completion.has_mojibake_preview) {
                    completion.status = "Diagnosis complete. The source is unchanged; no safe mojibake repair candidate was available.";
                } else {
                    completion.status = "Diagnosis complete. Review or copy a preview; original bytes remain unchanged.";
                }
                return completion;
            });
            return;
        }

        if (action == Action::copy_utf8) {
            if (utf8_preview_) {
                Fl::copy(utf8_preview_->data(), static_cast<int>(utf8_preview_->size()), 1);
                set_status("UTF-8 preview copied. The source file remains unchanged.");
            }
            return;
        }
        if (action == Action::copy_mojibake) {
            if (mojibake_preview_) {
                Fl::copy(mojibake_preview_->data(), static_cast<int>(mojibake_preview_->size()), 1);
                set_status("Mojibake candidate copied for review. The source file remains unchanged.");
            }
            return;
        }
        if (action == Action::use_utf8 || action == Action::use_mojibake) {
            const auto& candidate = action == Action::use_utf8 ? utf8_preview_ : mojibake_preview_;
            if (!candidate) return;
            if (candidate->find('\0') != std::string::npos) {
                set_status("This preview contains NUL bytes and cannot be represented in the editable text field; use Copy preview instead.");
                return;
            }
            if (candidate->size() > encoding::kEncodingDoctorMaximumInputBytes) {
                set_status("This preview exceeds the 1 MiB input limit and cannot be placed in the editable text field.");
                return;
            }
            updating_ui_ = true;
            source_input_->readonly(0);
            source_input_->value(candidate->c_str());
            updating_ui_ = false;
            raw_file_bytes_.clear();
            raw_file_loaded_ = false;
            clear_results();
            set_status(action == Action::use_utf8
                ? "UTF-8 preview placed in the input field. The original file remains unchanged; diagnose again to review it."
                : "Mojibake candidate placed in the input field. The original file remains unchanged; diagnose again to review it.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) return;
        if (poll_scheduled_) {
            Fl::remove_timeout(poll_callback, this);
            poll_scheduled_ = false;
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);

        if (completed->kind == CompletionKind::loaded && completed->succeeded) {
            raw_file_bytes_ = std::move(completed->loaded_bytes);
            raw_file_loaded_ = true;
            updating_ui_ = true;
            source_input_->readonly(1);
            source_input_->value(("[Exact raw bytes loaded: " + std::to_string(raw_file_bytes_.size()) +
                                  " bytes. Use Switch to pasted text to edit UTF-8 input.]").c_str());
            updating_ui_ = false;
            clear_results();
        } else if (completed->kind == CompletionKind::diagnosis && completed->has_report) {
            report_output_->value(completed->report.c_str());
            if (completed->has_utf8_preview) {
                utf8_preview_ = std::move(completed->utf8_preview);
                const auto display = preview_for_display(*utf8_preview_);
                utf8_output_->value(display.c_str());
                copy_utf8_button_->activate();
                use_utf8_button_->activate();
            } else {
                utf8_output_->value("No UTF-8 preview is available. See the diagnosis and findings.");
                utf8_preview_.reset();
            }
            if (completed->has_mojibake_preview) {
                mojibake_preview_ = std::move(completed->mojibake_preview);
                const auto display = preview_for_display(*mojibake_preview_);
                mojibake_output_->value(display.c_str());
                copy_mojibake_button_->activate();
                use_mojibake_button_->activate();
            } else {
                mojibake_output_->value("No mojibake repair candidate is available.");
                mojibake_preview_.reset();
            }
        } else {
            if (completed->kind == CompletionKind::diagnosis) {
                report_output_->value(completed->status.c_str());
                utf8_output_->value("No UTF-8 preview.");
                mojibake_output_->value("No mojibake candidate.");
                utf8_preview_.reset();
                mojibake_preview_.reset();
            }
        }
        set_status(completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Box* status_{};
    Fl_Button* load_button_{};
    Fl_Button* diagnose_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* use_pasted_button_{};
    Fl_Choice* encoding_choice_{};
    Fl_Choice* line_endings_choice_{};
    Fl_Int_Input* confidence_input_{};
    Fl_Check_Button* replace_invalid_{};
    Fl_Check_Button* preserve_bom_{};
    Fl_Check_Button* offer_mojibake_{};
    Fl_Multiline_Input* source_input_{};
    Fl_Multiline_Output* report_output_{};
    Fl_Multiline_Output* utf8_output_{};
    Fl_Multiline_Output* mojibake_output_{};
    Fl_Button* copy_utf8_button_{};
    Fl_Button* use_utf8_button_{};
    Fl_Button* copy_mojibake_button_{};
    Fl_Button* use_mojibake_button_{};
    std::array<ActionContext, 15U> contexts_{};
    std::size_t context_count_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<std::string> utf8_preview_;
    std::optional<std::string> mojibake_preview_;
    std::string raw_file_bytes_;
    std::jthread worker_;
    bool raw_file_loaded_{};
    bool busy_{};
    bool poll_scheduled_{};
    bool updating_ui_{};
};

EncodingLineEndingDoctorWorkspace::EncodingLineEndingDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

EncodingLineEndingDoctorWorkspace::~EncodingLineEndingDoctorWorkspace() = default;

} // namespace nudglet::desktop
