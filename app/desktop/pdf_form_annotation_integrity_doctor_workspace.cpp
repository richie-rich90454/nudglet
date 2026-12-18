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

#include "pdf_form_annotation_integrity_doctor_workspace.h"

#include "nudglet/diagnostics/pdf_form_annotation_integrity_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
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

namespace pdf = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumUiTextBytes = 6U << 20U;

enum class Action { choose_pdf, inspect, cancel, findings_selection, fields_selection, annotations_selection };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<pdf::PdfFormDoctorReport> report;
    std::string status;
};

struct ReadResult {
    std::vector<std::byte> bytes;
    std::string error;
    [[nodiscard]] explicit operator bool() const noexcept { return error.empty(); }
};

[[nodiscard]] std::string safe_text(std::string_view value, std::size_t maximum = 640U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 15U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(std::min(value.size(), maximum));
    std::size_t offset = 0U;
    while (offset < value.size() && result.size() < maximum) {
        bool replaced = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (sequence.size() <= value.size() - offset && value.substr(offset, sequence.size()) == sequence) {
                if (escaped.size() <= maximum - result.size()) result.append(escaped);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(value[offset++]);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            if (maximum - result.size() < 4U) break;
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
        } else {
            result.push_back(static_cast<char>(byte));
        }
    }
    if (offset < value.size() && maximum - result.size() >= 3U) result.append("...");
    return result;
}

[[nodiscard]] std::optional<std::filesystem::path> path_from_utf8(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try {
        return std::filesystem::u8path(value.begin(), value.end());
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

[[nodiscard]] bool is_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    // Portable C++ cannot reliably identify network mounts. The final path component is still
    // opened without following symbolic links and the resulting descriptor must be a regular file.
    (void)path;
    return false;
#endif
}

[[nodiscard]] ReadResult read_local_pdf(const std::filesystem::path& path, std::stop_token cancellation) {
    ReadResult result;
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "Choose a PDF with a path no longer than 16 KiB.";
        return result;
    }
    if (is_remote_or_unclassified(path)) {
        result.error = "Network and unclassified Windows drives are not opened. Choose a local PDF.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected PDF could not be opened for local read-only inspection.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary_file = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= pdf::kPdfFormDoctorMaximumInputBytes;
    if (!ordinary_file) {
        CloseHandle(file);
        result.error = "Choose an ordinary, nonempty PDF within the fixed 32 MiB input limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "PDF inspection was canceled while the file was read.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The selected PDF could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > pdf::kPdfFormDoctorMaximumInputBytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed 32 MiB input limit while it was read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(), chunk.begin() + count);
    }
    CloseHandle(file);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        result.error = "The selected PDF could not be opened without following its final path component.";
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > pdf::kPdfFormDoctorMaximumInputBytes) {
        ::close(file);
        result.error = "Choose an ordinary, nonempty PDF within the fixed 32 MiB input limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            result.bytes.clear();
            result.error = "PDF inspection was canceled while the file was read.";
            return result;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(file);
            result.bytes.clear();
            result.error = "The selected PDF could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > pdf::kPdfFormDoctorMaximumInputBytes - result.bytes.size()) {
            ::close(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed 32 MiB input limit while it was read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(), chunk.begin() + count);
    }
    ::close(file);
#endif
    if (result.bytes.empty()) result.error = "The selected PDF is empty.";
    if (cancellation.stop_requested()) {
        result.bytes.clear();
        result.error = "PDF inspection was canceled after reading the file.";
    }
    return result;
}

[[nodiscard]] std::string file_label(const std::filesystem::path& path) {
    try {
        const auto name = path.filename().u8string();
        return safe_text({reinterpret_cast<const char*>(name.data()), name.size()}, 240U);
    } catch (const std::exception&) {
        return "[selected PDF]";
    }
}

[[nodiscard]] std::string coverage(bool complete) { return complete ? "complete" : "incomplete"; }

[[nodiscard]] std::string finding_row(const pdf::PdfFormDoctorFinding& finding) {
    std::string row = "[";
    row.append(safe_text(pdf::to_string(finding.severity), 24U)).append("] ")
        .append(safe_text(pdf::to_string(finding.kind), 60U));
    if (finding.page_number != 0U) row.append(" | page ").append(std::to_string(finding.page_number));
    if (finding.field_index != 0U) row.append(" | field ").append(std::to_string(finding.field_index));
    if (finding.annotation_index != 0U)
        row.append(" | annotation ").append(std::to_string(finding.annotation_index));
    if (finding.object_number != 0U)
        row.append(" | object ").append(std::to_string(finding.object_number))
            .append(" ").append(std::to_string(finding.generation));
    row.append(" — ").append(safe_text(finding.message, 260U));
    return row;
}

[[nodiscard]] std::string field_row(const pdf::PdfFormFieldRecord& field) {
    std::string row = "Field ";
    row.append(std::to_string(field.field_index)).append(" | ")
        .append(field.terminal_field ? "terminal" : "parent")
        .append(" | type ").append(safe_text(field.field_type, 12U))
        .append(" | value ").append(safe_text(pdf::to_string(field.value_status), 20U));
    if (field.required) row.append(" | required");
    if (!field.full_name_present) row.append(" | name incomplete");
    if (field.widget_count != 0U) row.append(" | widgets ").append(std::to_string(field.widget_count));
    if (!field.duplicate_name_group.empty()) row.append(" | duplicate-name group");
    return row;
}

[[nodiscard]] std::string annotation_row(const pdf::PdfAnnotationRecord& annotation) {
    std::string row = "Annotation ";
    row.append(std::to_string(annotation.annotation_index)).append(" | page ")
        .append(std::to_string(annotation.page_number)).append(" | ")
        .append(safe_text(annotation.subtype_name, 40U)).append(" | appearance ")
        .append(safe_text(pdf::to_string(annotation.appearance_status), 20U));
    if (annotation.hidden_or_not_viewable) row.append(" | hidden or not viewable");
    if (!annotation.action_types.empty()) row.append(" | actions ").append(std::to_string(annotation.action_types.size()));
    return row;
}

} // namespace

class PdfFormAnnotationIntegrityDoctorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->report) self->apply_report(std::move(*completed->report));
            else self->clear_report("No report is available. The source PDF was not modified.");
        }
        if (self->busy_) {
            self->poll_scheduled_ = true;
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
        }
    }

private:
    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(action_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y();
        const int width = std::max(parent_->w(), 460);
        const int height = std::max(parent_->h(), 580);
        const int left = x + 14;
        const int full = width - 28;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PDF Form & Annotation Doctor");
        page_->begin();
        auto* title = new Fl_Box(left, y + 6, full, 28, "PDF Form & Annotation Integrity Doctor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);
        auto* introduction = new Fl_Box(left, y + 36, full, 47,
            "Read-only qpdf review of AcroForm fields, widget appearances, annotations, links, and action structure. Values and action payloads are never displayed.");
        introduction->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        introduction->labelsize(11);

        input_ = new Fl_Input(left + 83, y + 88, std::max(100, full - 191), 27, "Local PDF");
        input_->align(FL_ALIGN_LEFT);
        input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_ = add_button(left + full - 100, y + 88, 100, "Choose PDF…", Action::choose_pdf);
        inspect_ = add_button(left, y + 123, 144, "Inspect forms", Action::inspect, true);
        cancel_ = add_button(left + 152, y + 123, 86, "Cancel", Action::cancel);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 248, y + 123, std::max(100, full - 248), 34,
                             "Choose one local PDF, up to 32 MiB.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int tabs_y = y + 165;
        const int tabs_height = height - 177;
        review_tabs_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        review_tabs_->begin();
        summary_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Coverage");
        summary_tab_->begin();
        summary_ = new Fl_Multiline_Output(left + 10, tabs_y + 33, full - 20, tabs_height - 48,
                                           "Document and inspection coverage");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->textsize(11);
        summary_->value("No PDF has been inspected.");
        summary_tab_->end();

        findings_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Findings");
        findings_tab_->begin();
        auto* findings_note = new Fl_Box(left + 10, tabs_y + 28, full - 20, 31,
            "Select a finding for its bounded location and diagnostic message.");
        findings_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        findings_ = new Fl_Browser(left + 10, tabs_y + 61, full - 20, tabs_height - 154);
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(11);
        finding_detail_ = new Fl_Multiline_Output(left + 10, tabs_y + tabs_height - 83, full - 20, 63,
                                                  "Selected finding");
        finding_detail_->align(FL_ALIGN_TOP_LEFT);
        finding_detail_->textsize(11);
        findings_tab_->end();

        fields_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Form fields");
        fields_tab_->begin();
        auto* fields_note = new Fl_Box(left + 10, tabs_y + 28, full - 20, 31,
            "Field values and names are omitted. Select a row to review type, required state, value status, widgets, and duplicate-name grouping.");
        fields_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        fields_ = new Fl_Browser(left + 10, tabs_y + 61, full - 20, tabs_height - 154);
        fields_->type(FL_HOLD_BROWSER);
        fields_->textsize(11);
        field_detail_ = new Fl_Multiline_Output(left + 10, tabs_y + tabs_height - 83, full - 20, 63,
                                                 "Selected field");
        field_detail_->align(FL_ALIGN_TOP_LEFT);
        field_detail_->textsize(11);
        fields_tab_->end();

        annotations_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Annotations");
        annotations_tab_->begin();
        auto* annotations_note = new Fl_Box(left + 10, tabs_y + 28, full - 20, 31,
            "Select an annotation to inspect flags, appearance status, and whitelisted action types. Targets and payloads are never shown.");
        annotations_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        annotations_ = new Fl_Browser(left + 10, tabs_y + 61, full - 20, tabs_height - 154);
        annotations_->type(FL_HOLD_BROWSER);
        annotations_->textsize(11);
        annotation_detail_ = new Fl_Multiline_Output(left + 10, tabs_y + tabs_height - 83, full - 20, 63,
                                                      "Selected annotation");
        annotation_detail_->align(FL_ALIGN_TOP_LEFT);
        annotation_detail_->textsize(11);
        annotations_tab_->end();
        review_tabs_->end();
        page_->end();
        parent_->end();

        input_->callback(input_changed_callback, this);
        findings_->callback(action_callback, action_context(Action::findings_selection));
        fields_->callback(action_callback, action_context(Action::fields_selection));
        annotations_->callback(action_callback, action_context(Action::annotations_selection));
        findings_->deactivate();
        fields_->deactivate();
        annotations_->deactivate();
        set_controls(true);
        clear_report("No PDF has been inspected.");
    }

    ActionContext* action_context(Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        auto* raw = context.get();
        contexts_.push_back(std::move(context));
        return raw;
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_report("The selected path changed. Inspect the PDF again to replace the previous report.");
        self->set_status("Path changed; the prior report was cleared.");
    }

    void set_status(std::string_view text) {
        const std::string display = "Status: " + safe_text(text, 340U);
        status_->copy_label(display.c_str());
    }

    void set_controls(bool enabled) {
        for (auto* widget : {static_cast<Fl_Widget*>(input_), static_cast<Fl_Widget*>(choose_),
                             static_cast<Fl_Widget*>(inspect_)}) {
            if (enabled) widget->activate(); else widget->deactivate();
        }
        if (enabled) cancel_->deactivate(); else cancel_->activate();
    }

    void choose_pdf() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose one local PDF for read-only form and annotation inspection");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The selected path is empty or exceeds the 16 KiB path limit.");
            return;
        }
        input_->value(selected.c_str());
        clear_report("The selected PDF changed. Inspect it to produce a fresh report.");
        set_status("One PDF selected. Inspection remains local and read-only.");
    }

    void inspect() {
        const char* raw = input_->value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status("Choose a local PDF to inspect.");
            return;
        }
        const auto path = path_from_utf8(raw);
        if (!path) {
            set_status("The path could not be parsed or exceeds the 16 KiB limit.");
            return;
        }
        const auto basename = file_label(*path);
        clear_report("Inspection is running. This workspace never writes to the source PDF.");
        launch([path = *path, basename](std::stop_token token) {
            auto input = read_local_pdf(path, token);
            if (!input) return Completion{{}, input.error};
            if (token.stop_requested()) return Completion{{}, "PDF inspection was canceled before qpdf analysis."};
            const auto bytes = std::span<const std::byte>(input.bytes);
            auto result = pdf::inspect_pdf_forms_and_annotations(bytes, {}, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                if (error->code == nudglet::OperationErrorCode::cancelled)
                    return Completion{{}, "PDF inspection was canceled. No partial report is shown."};
                if (error->code == nudglet::OperationErrorCode::invalid_input)
                    return Completion{{}, "The selected PDF is invalid or exceeds an inspection limit."};
                return Completion{{}, "qpdf could not complete the bounded form and annotation inspection."};
            }
            auto report = std::get<pdf::PdfFormDoctorReport>(std::move(result));
            return Completion{std::move(report), "Inspection completed for " + basename + ". Review findings and coverage."};
        }, "Reading the bounded local PDF and inspecting forms and annotations with qpdf…");
    }

    template <typename Work>
    void launch(Work work, std::string_view message) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(false);
        set_status(message);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion completion;
            try {
                completion = work(token);
            } catch (const std::exception&) {
                completion.status = "PDF inspection ended after an internal processing error.";
            } catch (...) {
                completion.status = "PDF inspection ended after an internal processing error.";
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completion);
            }
        });
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose_pdf: choose_pdf(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. An active qpdf parse must finish before it can observe cancellation.");
            }
            break;
        case Action::findings_selection: show_selected_finding(); break;
        case Action::fields_selection: show_selected_field(); break;
        case Action::annotations_selection: show_selected_annotation(); break;
        }
    }

    void clear_report(std::string_view message) {
        report_.reset();
        findings_->clear();
        fields_->clear();
        annotations_->clear();
        findings_->add("No findings loaded.");
        fields_->add("No form fields loaded.");
        annotations_->add("No annotations loaded.");
        summary_->value(safe_text(message, 3'000U).c_str());
        finding_detail_->value("Select a finding after inspection.");
        field_detail_->value("Select a field after inspection.");
        annotation_detail_->value("Select an annotation after inspection.");
    }

    void apply_report(pdf::PdfFormDoctorReport report) {
        report_ = std::move(report);
        const auto& value = *report_;
        std::string summary;
        summary.reserve(3'000U);
        summary.append("Input: ").append(std::to_string(value.input_bytes)).append(" bytes\n")
            .append("Pages enumerated: ").append(std::to_string(value.page_count)).append("; page tree ")
            .append(coverage(value.page_tree_complete)).append(" (nodes visited: ")
            .append(std::to_string(value.page_tree_nodes_visited)).append(")\n")
            .append("AcroForm: ").append(value.acroform_present ? "present" : "not present")
            .append("; XFA: ").append(value.xfa_present ? "present (unsupported)" : "not reported")
            .append("; NeedAppearances: ").append(value.need_appearances_enabled ? "enabled" : "not enabled")
            .append("\nFields returned: ").append(std::to_string(value.field_count))
            .append("; terminal fields visited: ").append(std::to_string(value.terminal_field_count))
            .append("; duplicate-name groups: ").append(std::to_string(value.duplicate_field_name_groups))
            .append("; form tree ").append(coverage(value.form_tree_complete))
            .append(value.field_records_truncated ? "; field records truncated" : "")
            .append("\nAnnotations examined: ").append(std::to_string(value.annotation_count))
            .append("; hidden/not-viewable: ").append(std::to_string(value.hidden_annotation_count))
            .append("; widget annotations: ").append(std::to_string(value.widget_annotation_count))
            .append("; traversal ").append(coverage(value.annotation_traversal_complete))
            .append(value.annotation_records_truncated ? "; annotation records truncated" : "")
            .append("\nActions visited: ").append(std::to_string(value.action_nodes_visited))
            .append("; action traversal ").append(coverage(value.action_traversal_complete))
            .append("; qpdf warnings: ").append(std::to_string(value.qpdf_warning_count))
            .append("\nParsing: ").append(coverage(value.parsing_completed))
            .append("; findings: ").append(std::to_string(value.findings.size()))
            .append(value.findings_truncated ? " (truncated)" : "")
            .append("\nAppearance structure coverage: ").append(safe_text(pdf::to_string(value.appearance_semantics_coverage), 20U))
            .append("; appearance semantics validated: no; freshness compared with current values: no")
            .append("\nAction semantics coverage: ").append(safe_text(pdf::to_string(value.action_semantics_coverage), 20U))
            .append("; actions executed or external targets contacted: no")
            .append("\n\nLimits: unknown or unsupported structures remain unknown. The inspector does not render appearance streams, verify that an appearance matches a field value, execute actions, or contact link targets. It reports local link-destination structure only. Field names, values, and action payloads are omitted.");
        if (summary.size() > kMaximumUiTextBytes) summary.resize(kMaximumUiTextBytes);
        summary_->value(safe_text(summary, kMaximumUiTextBytes).c_str());

        findings_->clear();
        for (const auto& finding : value.findings) {
            const auto row = finding_row(finding);
            findings_->add(row.c_str());
        }
        if (value.findings.empty()) findings_->add("No findings were reported by the completed checks.");

        fields_->clear();
        for (const auto& field : value.fields) {
            const auto row = field_row(field);
            fields_->add(row.c_str());
        }
        if (value.fields.empty()) fields_->add("No field records were returned.");

        annotations_->clear();
        for (const auto& annotation : value.annotations) {
            const auto row = annotation_row(annotation);
            annotations_->add(row.c_str());
        }
        if (value.annotations.empty()) annotations_->add("No annotation records were returned.");
        finding_detail_->value("Select a finding to view its bounded location and message.");
        field_detail_->value("Select a field to view the available non-sensitive evidence.");
        annotation_detail_->value("Select an annotation to view the available non-sensitive evidence.");
        review_tabs_->value(summary_tab_);
    }

    void show_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        finding_detail_->value(safe_text(finding_row(report_->findings[index]), 1'400U).c_str());
    }

    void show_selected_field() {
        if (!report_ || fields_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(fields_->value() - 1);
        if (index >= report_->fields.size()) return;
        const auto& field = report_->fields[index];
        std::string detail = field_row(field);
        detail.append("\nObject reference: ").append(std::to_string(field.object_number)).append(" ")
            .append(std::to_string(field.generation));
        detail.append("\nFull field name present: ").append(field.full_name_present ? "yes" : "no")
            .append("; field name itself is never returned.");
        if (!field.duplicate_name_group.empty()) detail.append("\nGenerated duplicate-name group: ").append(safe_text(field.duplicate_name_group, 80U));
        detail.append("\nField value contents are deliberately omitted.");
        field_detail_->value(safe_text(detail, 1'400U).c_str());
    }

    void show_selected_annotation() {
        if (!report_ || annotations_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(annotations_->value() - 1);
        if (index >= report_->annotations.size()) return;
        const auto& annotation = report_->annotations[index];
        std::string detail = annotation_row(annotation);
        detail.append("\nObject reference: ").append(std::to_string(annotation.object_number)).append(" ")
            .append(std::to_string(annotation.generation));
        detail.append("\nFlags: ").append(std::to_string(annotation.flags));
        detail.append("\nAction structure: ").append(annotation.action_structure_complete ? "complete" : "incomplete")
            .append("; external target semantics known: ").append(annotation.external_target_semantics_known ? "yes" : "no");
        detail.append("\nAction types:");
        if (annotation.action_types.empty()) detail.append(" none reported");
        else {
            for (const auto& action : annotation.action_types)
                detail.append("\n  ").append(safe_text(action, 40U));
        }
        detail.append("\nAction parameters, destinations, and external target contents are never shown or executed.");
        annotation_detail_->value(safe_text(detail, 1'800U).c_str());
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* input_{};
    Fl_Button* choose_{};
    Fl_Button* inspect_{};
    Fl_Button* cancel_{};
    Fl_Box* status_{};
    Fl_Tabs* review_tabs_{};
    Fl_Group* summary_tab_{};
    Fl_Group* findings_tab_{};
    Fl_Group* fields_tab_{};
    Fl_Group* annotations_tab_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_{};
    Fl_Browser* fields_{};
    Fl_Browser* annotations_{};
    Fl_Multiline_Output* finding_detail_{};
    Fl_Multiline_Output* field_detail_{};
    Fl_Multiline_Output* annotation_detail_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::optional<pdf::PdfFormDoctorReport> report_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

PdfFormAnnotationIntegrityDoctorWorkspace::PdfFormAnnotationIntegrityDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfFormAnnotationIntegrityDoctorWorkspace::~PdfFormAnnotationIntegrityDoctorWorkspace() = default;

} // namespace nudglet::desktop
