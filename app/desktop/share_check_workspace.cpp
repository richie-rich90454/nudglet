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

#include "share_check_workspace.h"
#include "share_check_face_detection.h"

#include "nudglet/diagnostics/share_check_extraction_backend.h"
#include "nudglet/platform/process.h"
#include "nudglet/platform/user_directories.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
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

#include <nlohmann/json.hpp>

namespace nudglet::desktop {
namespace {

namespace diagnostics = nudglet::diagnostics;
using json = nlohmann::json;

constexpr double kPollSeconds = 0.10;

// Share Check page geometry. Every row reserves its full height (a top-left
// label band plus the widget box when needed) and kRowGap before the next row,
// so no widget can ever be placed on top of the one before it.
constexpr int kPagePadding = 18;
constexpr int kCaptionTop = 16;
constexpr int kMinimumContentWidth = 560;
constexpr int kMinimumReviewHeight = 240;
constexpr int kMinimumBrowserHeight = 28;
constexpr int kCaptionHeight = 22;
constexpr int kDescriptionHeight = 42;
constexpr int kLabelHeight = 20;
constexpr int kInputHeight = 30;
constexpr int kCheckHeight = 26;
constexpr int kButtonHeight = 36;
constexpr int kStatusHeight = 44;
constexpr int kRowGap = 8;
constexpr int kColumnGap = 10;
constexpr int kTabHeaderHeight = 28;
constexpr int kPanelPadding = 8;
constexpr int kSummaryHeight = 84;
constexpr int kNoteHeight = 20;
constexpr int kFilesButtonWidth = 220;
constexpr int kFolderButtonWidth = 84;
constexpr int kAnalyzeWidth = 190;
constexpr int kCancelWidth = 110;
constexpr int kExportWidth = 180;
constexpr int kDispositionCaptionWidth = 140;
constexpr int kDispositionWidth = 240;
constexpr int kApplyWidth = 160;

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumLanguageInputBytes = 4U << 10U;
constexpr std::size_t kMaximumReportBytes = 8U << 20U;

enum class Action { choose_files, choose_tessdata, choose_face_cascade, analyze, cancel, apply_disposition,
                    export_report, select_finding };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<diagnostics::ShareCheckExtractionReport> report;
    std::string status;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string extension_ascii(const std::filesystem::path& path) {
    const auto encoded = path.extension().u8string();
    std::string extension(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
    });
    return extension;
}

[[nodiscard]] bool is_pdf(const std::filesystem::path& path) { return extension_ascii(path) == ".pdf"; }

[[nodiscard]] std::optional<std::filesystem::path> resolve_sibling_worker(std::string_view filename) {
    const auto executable = nudglet::platform::current_executable_path();
    const auto* path = std::get_if<std::filesystem::path>(&executable);
    if (path == nullptr || path->empty() || !path->is_absolute()) return std::nullopt;
    const auto worker = path->parent_path() / path_from_utf8(filename);
    std::error_code error;
    const auto status = std::filesystem::symlink_status(worker, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
        return std::nullopt;
    return worker.lexically_normal();
}

[[nodiscard]] std::string disposition_label(diagnostics::ShareCheckDisposition value) {
    switch (value) {
    case diagnostics::ShareCheckDisposition::needs_review: return "Needs review";
    case diagnostics::ShareCheckDisposition::approved_for_disclosure: return "Approved for disclosure";
    case diagnostics::ShareCheckDisposition::exclude_before_sharing: return "Exclude before sharing";
    case diagnostics::ShareCheckDisposition::false_positive: return "False positive";
    }
    return "Needs review";
}

[[nodiscard]] diagnostics::ShareCheckDisposition disposition_from_choice(int value) {
    switch (value) {
    case 1: return diagnostics::ShareCheckDisposition::approved_for_disclosure;
    case 2: return diagnostics::ShareCheckDisposition::exclude_before_sharing;
    case 3: return diagnostics::ShareCheckDisposition::false_positive;
    default: return diagnostics::ShareCheckDisposition::needs_review;
    }
}

[[nodiscard]] int choice_from_disposition(diagnostics::ShareCheckDisposition value) {
    switch (value) {
    case diagnostics::ShareCheckDisposition::needs_review: return 0;
    case diagnostics::ShareCheckDisposition::approved_for_disclosure: return 1;
    case diagnostics::ShareCheckDisposition::exclude_before_sharing: return 2;
    case diagnostics::ShareCheckDisposition::false_positive: return 3;
    }
    return 0;
}

[[nodiscard]] std::optional<json> make_report_json(const diagnostics::ShareCheckExtractionReport& report) {
    try {
        json root;
        root["schema"] = "nudglet.share_check.disclosure_report.v1";
        root["inspection_complete"] = report.disclosures.inspection_complete;
        root["source_data_mutated"] = report.disclosures.source_data_mutated;
        root["all_findings_reviewed"] = report.disclosures.all_findings_reviewed;
        root["selected_file_count"] = report.disclosures.selected_file_count;
        root["finding_count"] = report.disclosures.finding_count;
        root["files"] = json::array();
        for (const auto& file : report.files) {
            root["files"].push_back({
                {"file_id", file.file_id}, {"kind", file.kind},
                {"inspected_units", file.inspected_units}, {"expected_units", file.expected_units},
                {"metadata_complete", file.metadata_complete}, {"structure_complete", file.structure_complete},
                {"text_complete", file.text_complete}, {"ocr_complete", file.ocr_complete},
                {"qr_analysis_complete", file.qr_analysis_complete},
                {"face_analysis_complete", file.face_analysis_complete},
            });
        }
        root["coverage_gaps"] = report.coverage_gaps;
        root["findings"] = json::array();
        for (const auto& finding : report.disclosures.findings) {
            json item{
                {"finding_id", finding.finding_id}, {"file_id", finding.file_id},
                {"source_id", finding.source_id}, {"source", std::string(diagnostics::to_string(finding.source))},
                {"category", std::string(diagnostics::to_string(finding.category))},
                {"occurrence_count", finding.occurrence_count},
                {"disposition", std::string(diagnostics::to_string(finding.disposition))},
            };
            if (finding.first_byte_offset) item["first_byte_offset"] = *finding.first_byte_offset;
            if (finding.first_byte_length) item["first_byte_length"] = *finding.first_byte_length;
            root["findings"].push_back(std::move(item));
        }
        return root;
    } catch (const json::exception&) {
        return std::nullopt;
    }
}

[[nodiscard]] bool write_report_no_overwrite(const std::filesystem::path& path,
                                             std::string_view contents, std::string& status) {
    if (path.empty() || !path.is_absolute() || contents.empty() || contents.size() > kMaximumReportBytes) {
        status = "The report path or serialized size is outside the supported bounds.";
        return false;
    }
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        status = "A new report could not be created; existing files are never replaced.";
        return false;
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < contents.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written = 0U;
        okay = WriteFile(handle, contents.data() + offset, chunk, &written, nullptr) != 0 && written != 0U;
        offset += written;
    }
    okay = okay && FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    if (!okay) {
        DeleteFileW(path.c_str());
        status = "The new report could not be written completely.";
        return false;
    }
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        status = "A new report could not be created; existing files are never replaced.";
        return false;
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < contents.size()) {
        const auto count = ::write(descriptor, contents.data() + offset,
                                   std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) okay = false;
        else offset += static_cast<std::size_t>(count);
    }
    okay = okay && ::fsync(descriptor) == 0;
    ::close(descriptor);
    if (!okay) {
        ::unlink(path.c_str());
        status = "The new report could not be written completely.";
        return false;
    }
#endif
    status = "A new category-only report was created without replacing an existing file.";
    return true;
}

} // namespace

namespace {

class ShareCheckPage final : public Fl_Scroll {
  public:
    ShareCheckPage(int x, int y, int width, int height, const char* label)
        : Fl_Scroll(x, y, width, height, label) {}
    std::function<void(int, int)> relayout;
    void resize(int x, int y, int width, int height) override {
        Fl_Scroll::resize(x, y, width, height);
        if (relayout) relayout(width, height);
    }
};

} // namespace

class ShareCheckWorkspace::Impl final {
  public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (polling_) Fl::remove_timeout(poll_callback, this);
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
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
        else self->polling_ = false;
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    static Fl_Box* make_caption(int x, int y, int width, const char* label) {
        auto* box = new Fl_Box(x, y, width, 22, label);
        box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        box->labelfont(FL_HELVETICA_BOLD);
        box->labelsize(13);
        return box;
    }

    static Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 36, label);
        button->labelsize(13);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        return button;
    }

    void build_page() {
        page_ = new ShareCheckPage(parent_tabs_->x(), parent_tabs_->y(), parent_tabs_->w(),
                                   parent_tabs_->h(), "Share Check");
        page_->box(FL_NO_BOX);
        page_->type(Fl_Scroll::BOTH);
        page_->begin();

        // A single content group is the scrolling child of the Fl_Scroll (the
        // documented FLTK pattern). Keeping every widget inside it means the
        // scrollbars, which are themselves children of the Fl_Scroll, are laid
        // out beside the content instead of on top of it.
        content_ = new Fl_Group(0, 0, 0, 0);
        content_->box(FL_NO_BOX);
        content_->begin();

        title_ = make_caption(0, 0, 0, "Inspect a selected set of local PDFs and raster images before sharing");
        description_ = new Fl_Box(0, 0, 0, 0,
            "Sensitive values stay local and are never placed in the report. Findings show categories, opaque source IDs, and counts.");
        description_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        description_->labelsize(12);

        choose_files_ = make_button(0, 0, 0, "Choose PDFs and images…");
        selected_label_ = new Fl_Box(0, 0, 0, 0, "No files selected; selected paths stay hidden");
        selected_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        selected_label_->labelsize(12);

        ocr_enabled_ = new Fl_Check_Button(0, 0, 0, 0, "Include optional local OCR");
        ocr_enabled_->value(0);
        tessdata_path_ = new Fl_Input(0, 0, 0, 0, "Tessdata");
        tessdata_path_->align(FL_ALIGN_TOP_LEFT);
        tessdata_path_->deactivate();
        choose_tessdata_ = make_button(0, 0, 0, "Folder…");
        choose_tessdata_->deactivate();
        languages_ = new Fl_Input(0, 0, 0, 0, "Language IDs");
        languages_->align(FL_ALIGN_TOP_LEFT);
        languages_->value("eng");
        languages_->deactivate();
        ocr_enabled_->callback([](Fl_Widget* widget, void* data) {
            auto* self = static_cast<Impl*>(data);
            const bool enabled = static_cast<Fl_Check_Button*>(widget)->value() != 0;
            if (enabled) {
                self->tessdata_path_->activate(); self->choose_tessdata_->activate(); self->languages_->activate();
            } else {
                self->tessdata_path_->deactivate(); self->choose_tessdata_->deactivate(); self->languages_->deactivate();
            }
        }, this);

        face_enabled_ = new Fl_Check_Button(0, 0, 0, 0, "Include local face counts");
        face_enabled_->value(0);
        face_cascade_path_ = new Fl_Input(0, 0, 0, 0, "Cascade model");
        face_cascade_path_->align(FL_ALIGN_TOP_LEFT);
        face_cascade_path_->deactivate();
        choose_face_cascade_ = make_button(0, 0, 0, "Model…");
        choose_face_cascade_->deactivate();
        face_enabled_->callback([](Fl_Widget* widget, void* data) {
            auto* self = static_cast<Impl*>(data);
            const bool enabled = static_cast<Fl_Check_Button*>(widget)->value() != 0;
            if (enabled) {
                self->face_cascade_path_->activate(); self->choose_face_cascade_->activate();
            } else {
                self->face_cascade_path_->deactivate(); self->choose_face_cascade_->deactivate();
            }
        }, this);

        analyze_ = make_button(0, 0, 0, "Analyze selected files", true);
        cancel_ = make_button(0, 0, 0, "Cancel");
        cancel_->deactivate();
        export_ = make_button(0, 0, 0, "Export category-only report…");
        export_->deactivate();

        review_tabs_ = new Fl_Tabs(0, 0, 0, 0);
        review_tabs_->begin();
        review_page_ = new Fl_Group(0, 0, 0, 0, "Review findings");
        review_page_->begin();
        summary_ = new Fl_Multiline_Output(0, 0, 0, 0);
        summary_->wrap(1);
        summary_->tooltip("Summary of the current disclosure report; long text wraps.");
        summary_->value("No disclosure report is available. A missing report is not a clear result.");
        findings_ = new Fl_Browser(0, 0, 0, 0);
        findings_->type(FL_HOLD_BROWSER);
        findings_->has_scrollbar(Fl_Browser::BOTH);
        findings_->tooltip("Category findings; select a row to choose a disposition.");
        disposition_caption_ = make_caption(0, 0, 0, "Selected finding:");
        disposition_ = new Fl_Choice(0, 0, 0, 0);
        disposition_->tooltip("Sharing disposition applied to the selected finding.");
        disposition_->add("Needs review");
        disposition_->add("Approved for disclosure");
        disposition_->add("Exclude before sharing");
        disposition_->add("False positive");
        disposition_->value(0);
        apply_ = make_button(0, 0, 0, "Apply disposition");
        apply_->deactivate();
        note_caption_ = make_caption(0, 0, 0, "A missing report is not a clear result.");
        note_caption_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        note_caption_->tooltip("A missing report is not a clear result.");
        review_page_->end();

        coverage_page_ = new Fl_Group(0, 0, 0, 0, "Coverage");
        coverage_page_->begin();
        coverage_ = new Fl_Browser(0, 0, 0, 0);
        coverage_->type(FL_HOLD_BROWSER);
        coverage_->has_scrollbar(Fl_Browser::BOTH);
        coverage_->tooltip("Per-file coverage and coverage gaps for the current report.");
        coverage_page_->end();
        review_tabs_->end();
        content_->end();

        // The status line and the corner marker are direct children of the
        // scroll. The status line must stay a sibling of the content group so
        // the wrapped status text is reachable directly from the page.
        status_ = new Fl_Box(0, 0, 0, 0, "Status: choose local PDFs or images");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        // Invisible corner marker: Fl_Scroll sizes its scrollbars from the
        // bounding box of its direct children, so this carries the real content
        // extent while the content group itself stays clear of the scrollbars.
        spacer_ = new Fl_Box(0, 0, 1, 1);
        spacer_->box(FL_NO_BOX);
        page_->end();

        page_->relayout = [this](int width, int height) { layout_page(width, height); };
        layout_page(page_->w(), page_->h());
        parent_tabs_->add(page_);

        bind(choose_files_, Action::choose_files, 0U);
        bind(choose_tessdata_, Action::choose_tessdata, 1U);
        bind(choose_face_cascade_, Action::choose_face_cascade, 2U);
        bind(analyze_, Action::analyze, 3U);
        bind(cancel_, Action::cancel, 4U);
        bind(apply_, Action::apply_disposition, 5U);
        bind(export_, Action::export_report, 6U);
        contexts_[7] = {this, Action::select_finding};
        findings_->callback(action_callback, &contexts_[7]);
    }

    void layout_page(int width, int height) {
        if (title_ == nullptr) return;
        const int px = page_->x();
        const int py = page_->y();
        const int scroll_size = std::max(0, Fl::scrollbar_size());
        const int inner_width = std::max(1, width - scroll_size);
        const int inner_height = std::max(1, height - scroll_size);

        // The content group is the scrolling child of the Fl_Scroll. Its own
        // rectangle stays a one-pixel marker at the page origin: the form's
        // extent is carried by the corner marker below, so the group can never
        // intersect the scrollbars. Its children are laid out at full size.
        content_->resize(px, py, 1, 1);

        const int content_width = std::max(kMinimumContentWidth, inner_width - 2 * kPagePadding);
        const int x = px + kPagePadding;
        int y = py + kCaptionTop;

        title_->resize(x, y, content_width, kCaptionHeight);
        y += kCaptionHeight + kRowGap;

        description_->resize(x, y, content_width, kDescriptionHeight);
        y += kDescriptionHeight + kRowGap;

        choose_files_->resize(x, y, kFilesButtonWidth, kButtonHeight);
        selected_label_->resize(x + kFilesButtonWidth + kColumnGap, y,
                                std::max(1, content_width - kFilesButtonWidth - kColumnGap), kButtonHeight);
        y += kButtonHeight + kRowGap;

        ocr_enabled_->resize(x, y, content_width, kCheckHeight);
        y += kCheckHeight + kRowGap;

        const int folder_x = x + content_width - kFolderButtonWidth;
        const int field_width = std::max(1, content_width - kFolderButtonWidth - kColumnGap);
        tessdata_path_->resize(x, y + kLabelHeight, field_width, kInputHeight);
        choose_tessdata_->resize(folder_x, y + kLabelHeight, kFolderButtonWidth, kInputHeight);
        y += kLabelHeight + kInputHeight + kRowGap;

        languages_->resize(x, y + kLabelHeight, content_width, kInputHeight);
        y += kLabelHeight + kInputHeight + kRowGap;

        face_enabled_->resize(x, y, content_width, kCheckHeight);
        y += kCheckHeight + kRowGap;

        face_cascade_path_->resize(x, y + kLabelHeight, field_width, kInputHeight);
        choose_face_cascade_->resize(folder_x, y + kLabelHeight, kFolderButtonWidth, kInputHeight);
        y += kLabelHeight + kInputHeight + kRowGap;

        analyze_->resize(x, y, kAnalyzeWidth, kButtonHeight);
        cancel_->resize(x + kAnalyzeWidth + kColumnGap, y, kCancelWidth, kButtonHeight);
        export_->resize(x + content_width - kExportWidth, y, kExportWidth, kButtonHeight);
        y += kButtonHeight + kRowGap;

        status_->resize(x, y, content_width, kStatusHeight);
        y += kStatusHeight + kRowGap;

        // The review area absorbs the remaining inner height, with
        // kMinimumReviewHeight as the floor that makes the page scroll instead.
        const int tabs_height = std::max(kMinimumReviewHeight, py + inner_height - y - kRowGap);
        review_tabs_->resize(x, y, content_width, tabs_height);

        const int tab_inner_y = y + kTabHeaderHeight;
        const int tab_inner_height = std::max(1, tabs_height - kTabHeaderHeight);
        review_page_->resize(x, tab_inner_y, content_width, tab_inner_height);
        coverage_page_->resize(x, tab_inner_y, content_width, tab_inner_height);

        const int inner_x = x + kPanelPadding;
        const int inner_field_width = std::max(1, content_width - 2 * kPanelPadding);

        summary_->resize(inner_x, tab_inner_y + kPanelPadding, inner_field_width, kSummaryHeight);

        // Controls occupy their own row at the bottom of the review page; the
        // caveat gets a full-width wrapped line underneath.
        const int controls_height = kButtonHeight + kRowGap + kNoteHeight;
        const int controls_y = tab_inner_y + tab_inner_height - controls_height - kPanelPadding;
        const int findings_y = tab_inner_y + kPanelPadding + kSummaryHeight + kRowGap;
        findings_->resize(inner_x, findings_y, inner_field_width,
                          std::max(kMinimumBrowserHeight, controls_y - findings_y - kRowGap));

        disposition_caption_->resize(inner_x, controls_y + (kButtonHeight - kCaptionHeight) / 2,
                                     kDispositionCaptionWidth, kCaptionHeight);
        const int disposition_x = inner_x + kDispositionCaptionWidth + kColumnGap;
        disposition_->resize(disposition_x, controls_y + (kButtonHeight - kInputHeight) / 2,
                             kDispositionWidth, kInputHeight);
        const int apply_x = disposition_x + kDispositionWidth + kColumnGap;
        apply_->resize(apply_x, controls_y,
                       std::min(kApplyWidth, std::max(1, inner_x + inner_field_width - apply_x)),
                       kButtonHeight);
        note_caption_->resize(inner_x, controls_y + kButtonHeight + kRowGap, inner_field_width, kNoteHeight);

        coverage_->resize(inner_x, tab_inner_y + kPanelPadding, inner_field_width,
                          std::max(kMinimumBrowserHeight, tab_inner_height - 2 * kPanelPadding));

        // Corner marker for the scroll extent. It is kept outside the content
        // group and out of both scrollbar strips.
        int spacer_x = std::max(x + content_width - 1, px + inner_width - 1);
        int spacer_y = std::max(y + tabs_height - 1, py + inner_height - 1);
        if (spacer_x >= px + inner_width && spacer_x < px + width && spacer_y < py + inner_height)
            spacer_y = py + inner_height;
        if (spacer_y >= py + inner_height && spacer_y < py + height && spacer_x < px + inner_width)
            spacer_x = px + inner_width;
        spacer_->resize(spacer_x, spacer_y, 1, 1);

        review_tabs_->init_sizes();
        review_page_->init_sizes();
        coverage_page_->init_sizes();
        content_->init_sizes();
    }

    void set_status(std::string_view text) {
        const std::string label = "Status: " + std::string(text.substr(0U, 300U));
        status_->copy_label(label.c_str());
        status_->copy_tooltip(label.c_str());
    }

    void set_controls(bool active) {
        if (active) {
            choose_files_->activate();
            analyze_->activate();
            ocr_enabled_->activate();
            if (ocr_enabled_->value() != 0) {
                tessdata_path_->activate(); choose_tessdata_->activate(); languages_->activate();
            }
            face_enabled_->activate();
            if (face_enabled_->value() != 0) {
                face_cascade_path_->activate(); choose_face_cascade_->activate();
            }
            if (report_) export_->activate();
            cancel_->deactivate();
        } else {
            choose_files_->deactivate(); analyze_->deactivate(); ocr_enabled_->deactivate();
            tessdata_path_->deactivate(); choose_tessdata_->deactivate(); languages_->deactivate();
            face_enabled_->deactivate(); face_cascade_path_->deactivate(); choose_face_cascade_->deactivate();
            export_->deactivate(); cancel_->activate(); apply_->deactivate();
        }
    }

    void choose_files() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local PDFs and raster images for Share Check");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("PDF and raster images\t*.{pdf,png,jpg,jpeg,bmp,tif,tiff,webp}\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native file picker could not open.");
            return;
        }
        const int count = chooser.count();
        if (count < 1 || static_cast<std::size_t>(count) > diagnostics::kShareCheckMaximumFiles) {
            set_status("Choose between 1 and 64 local files.");
            return;
        }
        std::vector<std::filesystem::path> selected;
        selected.reserve(static_cast<std::size_t>(count));
        std::size_t total_path_bytes = 0U;
        try {
            for (int index = 0; index < count; ++index) {
                const char* raw = chooser.filename(index);
                if (raw == nullptr || raw[0] == '\0') continue;
                const std::string_view text(raw);
                if (text.size() > kMaximumPathBytes || text.size() >
                    diagnostics::kShareCheckMaximumFiles * kMaximumPathBytes - total_path_bytes) {
                    set_status("The selected path list exceeds the supported size limit.");
                    return;
                }
                total_path_bytes += text.size();
                auto path = path_from_utf8(text);
        if (!path.is_absolute() || path.filename().empty()) {
                    set_status("A selected path could not be represented as an absolute local file.");
                    return;
                }
                selected.push_back(std::move(path));
            }
        } catch (const std::exception&) {
            set_status("A selected path could not be represented safely.");
            return;
        }
        if (selected.empty()) {
            set_status("No local files were selected.");
            return;
        }
        selected_paths_ = std::move(selected);
        const std::string label = std::to_string(selected_paths_.size()) + " local file(s) selected; paths hidden";
        selected_label_->copy_label(label.c_str());
        report_.reset();
        clear_report("Run local extraction to create a reviewable disclosure report.");
        set_status("Selected files are held locally; source files remain read-only.");
    }

    void choose_tessdata() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose an installed local Tesseract tessdata directory");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native folder picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        const std::string_view path(chooser.filename());
        if (path.size() > kMaximumPathBytes) {
            set_status("The tessdata path exceeds the supported path limit.");
            return;
        }
        tessdata_path_->value(std::string(path).c_str());
        set_status("Local tessdata directory selected; enter installed language IDs explicitly.");
    }

    void choose_face_cascade() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local OpenCV Haar face cascade model");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("OpenCV cascade XML\t*.xml\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native model picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        const std::string_view path(chooser.filename());
        if (path.empty() || path.size() > kMaximumPathBytes) {
            set_status("The selected model path is outside the supported path limit.");
            return;
        }
        face_cascade_path_->value(std::string(path).c_str());
        set_status("A caller-selected local cascade model is configured; no model is downloaded.");
    }

    [[nodiscard]] std::optional<diagnostics::ShareCheckExtractionOcrOptions>
    make_ocr_options(std::string& error) const {
        if (ocr_enabled_->value() == 0) return std::nullopt;
        const char* raw_tessdata = tessdata_path_->value();
        const std::string_view tessdata_text(raw_tessdata == nullptr ? "" : raw_tessdata);
        if (tessdata_text.empty() || tessdata_text.size() > kMaximumPathBytes) {
            error = "Optional OCR needs a local tessdata directory.";
            return std::nullopt;
        }
        const char* raw_languages = languages_->value();
        const std::string_view language_text(raw_languages == nullptr ? "" : raw_languages);
        if (language_text.empty() || language_text.size() > kMaximumLanguageInputBytes) {
            error = "Enter one or more installed OCR language IDs separated by plus signs.";
            return std::nullopt;
        }
        diagnostics::ShareCheckExtractionOcrOptions options;
        try {
            options.tessdata_directory = path_from_utf8(tessdata_text);
        } catch (const std::exception&) {
            error = "The tessdata path could not be represented safely.";
            return std::nullopt;
        }
        if (!options.tessdata_directory.is_absolute()) {
            error = "The local tessdata directory must use an absolute path.";
            return std::nullopt;
        }
        std::size_t start = 0U;
        while (start <= language_text.size()) {
            const auto end = language_text.find('+', start);
            const auto part = language_text.substr(start, end == std::string_view::npos
                                                             ? language_text.size() - start : end - start);
            if (part.empty() || part.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguageBytes ||
                !std::all_of(part.begin(), part.end(), [](unsigned char byte) {
                    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                           (byte >= '0' && byte <= '9') || byte == '_' || byte == '-';
                })) {
                error = "OCR language IDs must be installed IDs separated by plus signs.";
                return std::nullopt;
            }
            options.selected_languages.emplace_back(part);
            if (options.selected_languages.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguages) {
                error = "The OCR language list is too large.";
                return std::nullopt;
            }
            if (end == std::string_view::npos) break;
            start = end + 1U;
        }
#if defined(_WIN32)
        constexpr std::string_view ocr_worker_name = "nudglet-worker-ocr.exe";
#else
        constexpr std::string_view ocr_worker_name = "nudglet-worker-ocr";
#endif
        const auto worker = resolve_sibling_worker(ocr_worker_name);
        if (!worker) {
            error = "Optional OCR is unavailable because the local OCR worker is not installed beside the app.";
            return std::nullopt;
        }
        options.worker.executable = *worker;
        return options;
    }

    [[nodiscard]] std::optional<ShareCheckFaceDetectionOptions>
    make_face_detection_options(std::string& error) const {
        if (face_enabled_->value() == 0) return std::nullopt;
        const char* raw_model = face_cascade_path_->value();
        const std::string_view model_text(raw_model == nullptr ? "" : raw_model);
        if (model_text.empty() || model_text.size() > kMaximumPathBytes) {
            error = "Optional face counting needs a caller-selected local cascade model file.";
            return std::nullopt;
        }
        ShareCheckFaceDetectionOptions options;
        try {
            options.cascade_file = path_from_utf8(model_text);
        } catch (const std::exception&) {
            error = "The local cascade model path could not be represented safely.";
            return std::nullopt;
        }
        if (!options.cascade_file.is_absolute()) {
            error = "The local cascade model must use an absolute path.";
            return std::nullopt;
        }
        std::error_code model_error;
        const auto model_status = std::filesystem::symlink_status(options.cascade_file, model_error);
        if (model_error || std::filesystem::is_symlink(model_status) ||
            !std::filesystem::is_regular_file(model_status)) {
            error = "Choose an ordinary local cascade model file without a symbolic link.";
            return std::nullopt;
        }
        const auto model_size = std::filesystem::file_size(options.cascade_file, model_error);
        if (model_error || model_size == 0U ||
            model_size > nudglet::workers::kOpenCvFaceDetectionMaximumModelBytes) {
            error = "The local cascade model is empty or exceeds the 16 MiB model limit.";
            return std::nullopt;
        }
#if defined(_WIN32)
        constexpr std::string_view face_worker_name = "nudglet-worker-face-detection.exe";
#else
        constexpr std::string_view face_worker_name = "nudglet-worker-face-detection";
#endif
        if (const auto worker = resolve_sibling_worker(face_worker_name)) options.worker.executable = *worker;
        return options;
    }

    void analyze() {
        if (selected_paths_.empty()) {
            set_status("Choose local PDFs or images first.");
            return;
        }
        diagnostics::ShareCheckExtractionOptions options;
        bool has_pdf = std::any_of(selected_paths_.begin(), selected_paths_.end(), is_pdf);
        if (has_pdf) {
#if defined(_WIN32)
            constexpr std::string_view pdf_worker_name = "nudglet-worker-pdf.exe";
#else
            constexpr std::string_view pdf_worker_name = "nudglet-worker-pdf";
#endif
            const auto worker = resolve_sibling_worker(pdf_worker_name);
            if (!worker) {
                set_status("The isolated local PDFium worker was not found beside the desktop application.");
                return;
            }
            options.pdfium.executable = *worker;
        }
        std::string option_error;
        auto ocr = make_ocr_options(option_error);
        if (!option_error.empty()) {
            set_status(option_error);
            return;
        }
        options.ocr = std::move(ocr);
        auto face_detection = make_face_detection_options(option_error);
        if (!option_error.empty()) {
            set_status(option_error);
            return;
        }
        if (has_pdf || options.ocr || face_detection) {
            const auto cache = nudglet::platform::ensure_user_application_directory(
                nudglet::platform::ApplicationDirectoryKind::cache);
            if (const auto* path = std::get_if<std::filesystem::path>(&cache)) {
                options.private_temporary_root = *path;
                if (face_detection) face_detection->private_temporary_root = *path;
            } else {
                set_status(face_detection
                    ? "A secured per-user cache is unavailable; private face-image staging cannot start."
                    : "A secured per-user cache is unavailable; private image staging cannot start.");
                return;
            }
        }
        const auto selected = selected_paths_;
        report_.reset();
        clear_report("Analysis is running locally. Sensitive values and selected paths stay out of the report.");
        set_controls(false);
        launch([selected, options = std::move(options), face_detection = std::move(face_detection)](std::stop_token token) mutable {
            auto result = diagnostics::inspect_selected_local_files(selected, options, token);
            if (auto* report = std::get_if<diagnostics::ShareCheckExtractionReport>(&result)) {
                std::string completion_status =
                    "Local extraction finished. Review coverage and assign a disposition to every finding.";
                if (face_detection) {
                    face_detection->pdfium = options.pdfium;
                    auto face_result = apply_local_face_detection(*report, selected, *face_detection, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&face_result)) {
                        if (failure->code == nudglet::OperationErrorCode::cancelled || token.stop_requested())
                            return Completion{{}, "Analysis was canceled. No partial report is shown."};
                        report->coverage_gaps.emplace_back(
                            "Optional local face detection could not run; face coverage is incomplete.");
                        completion_status =
                            "Extraction finished, but optional local face counting could not complete. Review coverage.";
                    } else if (!std::get<bool>(face_result)) {
                        completion_status =
                            "Extraction finished with incomplete local face-count coverage. Review coverage.";
                    } else {
                        completion_status =
                            "Local extraction and optional face counting finished. Review coverage and findings.";
                    }
                }
                return Completion{std::move(*report), std::move(completion_status)};
            }
            const auto& failure = std::get<nudglet::OperationError>(result);
            if (failure.code == nudglet::OperationErrorCode::cancelled)
                return Completion{{}, "Analysis was canceled. No partial report is shown."};
            if (failure.code == nudglet::OperationErrorCode::unsupported)
                return Completion{{}, "One or more selections use an unsupported file type."};
            if (failure.code == nudglet::OperationErrorCode::permission_denied)
                return Completion{{}, "Private local staging is unavailable; no system temporary directory was used."};
            return Completion{{}, "Local extraction could not complete within the supported bounds."};
        }, "Reading selected local files within bounded limits…");
    }

    template <typename Work>
    void launch(Work work, std::string_view initial_status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        cancel_->activate();
        set_status(initial_status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try {
                result = work(token);
            } catch (...) {
                result = {{}, "Local extraction stopped after an internal processing error. No conclusion is available."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        polling_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void poll_completion() {
        std::optional<Completion> result;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                result = std::move(completion_);
                completion_.reset();
            }
        }
        if (!result) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        cancel_->deactivate();
        set_controls(true);
        set_status(result->status);
        if (result->report) {
            report_ = std::move(result->report);
            refresh_report();
        } else {
            report_.reset();
            clear_report(result->status);
        }
    }

    void clear_report(std::string_view message) {
        summary_->value(std::string(message).c_str());
        findings_->clear();
        coverage_->clear();
        disposition_->deactivate();
        apply_->deactivate();
        export_->deactivate();
    }

    void refresh_report() {
        if (!report_) {
            clear_report("No report is available. A missing report is not a clear result.");
            return;
        }
        const auto& report = *report_;
        std::string summary;
        summary.append("Selected files: ").append(std::to_string(report.disclosures.selected_file_count))
            .append("; findings: ").append(std::to_string(report.disclosures.finding_count))
            .append("; status: ").append(report.disclosures.inspection_complete ? "coverage complete" : "INCOMPLETE coverage")
            .append(". Source files were not modified. Sensitive literals, QR payloads, filenames, and paths are not included.")
            .append("\nFindings are categories and counts. Use dispositions to record your sharing decision.");
        summary_->value(summary.c_str());
        findings_->clear();
        for (const auto& finding : report.disclosures.findings) {
            std::string row("#");
            row.append(std::to_string(finding.finding_id + 1U)).append(" — ")
                .append(diagnostics::to_string(finding.category)).append("; ")
                .append(diagnostics::to_string(finding.source)).append("; ")
                .append(std::to_string(finding.occurrence_count)).append(" occurrence(s); ")
                .append(disposition_label(finding.disposition));
            if (finding.first_byte_offset) row.append("; byte offset ").append(std::to_string(*finding.first_byte_offset));
            findings_->add(row.c_str());
        }
        if (report.disclosures.findings.empty()) findings_->add("No recognized category finding. Coverage gaps still apply.");
        coverage_->clear();
        for (const auto& file : report.files) {
            std::string row(file.file_id);
            row.append(" — ").append(file.kind).append("; units ")
                .append(std::to_string(file.inspected_units)).append("/").append(std::to_string(file.expected_units))
                .append("; metadata ").append(file.metadata_complete ? "complete" : "incomplete")
                .append("; structure ").append(file.structure_complete ? "complete" : "incomplete")
                .append("; text ").append(file.text_complete ? "complete" : "incomplete")
                .append("; OCR ").append(file.ocr_complete ? "complete" : "incomplete")
                .append("; QR ").append(file.qr_analysis_complete ? "complete" : "incomplete")
                .append("; faces ").append(file.face_analysis_complete ? "complete" : "incomplete");
            coverage_->add(row.c_str());
        }
        for (const auto& gap : report.coverage_gaps) coverage_->add(("GAP — " + gap).c_str());
        disposition_->activate();
        apply_->deactivate();
        export_->activate();
        if (!report.disclosures.findings.empty()) findings_->select(1);
        sync_selected_finding();
    }

    void sync_selected_finding() {
        if (!report_ || findings_->value() < 1 ||
            static_cast<std::size_t>(findings_->value()) > report_->disclosures.findings.size()) {
            findings_->copy_tooltip(nullptr);
            apply_->deactivate();
            disposition_->deactivate();
            return;
        }
        const auto& finding = report_->disclosures.findings[static_cast<std::size_t>(findings_->value() - 1)];
        findings_->copy_tooltip(findings_->text(findings_->value()));
        disposition_->activate();
        disposition_->value(choice_from_disposition(finding.disposition));
        apply_->activate();
    }

    void apply_disposition() {
        if (!report_ || findings_->value() < 1) return;
        const auto index = static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->disclosures.findings.size()) return;
        if (!diagnostics::set_share_check_disposition(report_->disclosures, index,
                                                       disposition_from_choice(disposition_->value()))) {
            set_status("The selected finding could not be updated.");
            return;
        }
        refresh_report();
        findings_->select(static_cast<int>(index + 1U));
        sync_selected_finding();
        set_status("Disposition recorded in the review report; source files remain unchanged.");
    }

    void export_report() {
        if (!report_) {
            set_status("Run Share Check before exporting a disclosure report.");
            return;
        }
        const auto serialized = make_report_json(*report_);
        if (!serialized) {
            set_status("The category-only report could not be serialized.");
            return;
        }
        std::string contents;
        try {
            contents = serialized->dump(2);
            contents.push_back('\n');
        } catch (const json::exception&) {
            set_status("The category-only report could not be serialized.");
            return;
        }
        if (contents.size() > kMaximumReportBytes) {
            set_status("The report exceeds the fixed export size limit.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Export a new Share Check category-only report");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(0);
        chooser.filter("JSON report\t*.json\nAll files\t*");
        chooser.preset_file("share-check-report.json");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native report-save picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        std::filesystem::path output;
        try {
            output = path_from_utf8(chooser.filename());
        } catch (const std::exception&) {
            set_status("The report path could not be represented safely.");
            return;
        }
        std::string status;
        if (!write_report_no_overwrite(output, contents, status)) {
            set_status(status);
            return;
        }
        set_status(status);
    }

    void handle_action(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::choose_tessdata: choose_tessdata(); break;
        case Action::choose_face_cascade: choose_face_cascade(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; local extraction will stop at its next worker boundary.");
            }
            break;
        case Action::apply_disposition: apply_disposition(); break;
        case Action::export_report: export_report(); break;
        case Action::select_finding: sync_selected_finding(); break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    ShareCheckPage* page_{};
    Fl_Group* content_{};
    Fl_Box* spacer_{};
    Fl_Tabs* review_tabs_{};
    Fl_Group* review_page_{};
    Fl_Group* coverage_page_{};
    Fl_Box* title_{};
    Fl_Box* description_{};
    Fl_Box* disposition_caption_{};
    Fl_Box* note_caption_{};
    Fl_Button* choose_files_{};
    Fl_Button* choose_tessdata_{};
    Fl_Button* choose_face_cascade_{};
    Fl_Button* analyze_{};
    Fl_Button* cancel_{};
    Fl_Button* export_{};
    Fl_Button* apply_{};
    Fl_Box* selected_label_{};
    Fl_Box* status_{};
    Fl_Check_Button* ocr_enabled_{};
    Fl_Check_Button* face_enabled_{};
    Fl_Input* tessdata_path_{};
    Fl_Input* languages_{};
    Fl_Input* face_cascade_path_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_{};
    Fl_Browser* coverage_{};
    Fl_Choice* disposition_{};
    std::array<ActionContext, 8U> contexts_{};
    std::vector<std::filesystem::path> selected_paths_;
    std::optional<diagnostics::ShareCheckExtractionReport> report_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool polling_{};
};

ShareCheckWorkspace::ShareCheckWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ShareCheckWorkspace::~ShareCheckWorkspace() = default;

} // namespace nudglet::desktop
