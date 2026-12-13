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
#include <sys/types.h>
#include <unistd.h>
#endif

#include "pdf_font_glyph_auditor_workspace.h"

#include "nudglet/diagnostics/pdf_font_glyph_auditor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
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
#include <memory>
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

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPaneBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedFontUses = 500U;
constexpr std::size_t kMaximumFieldDisplayBytes = 320U;

enum class Action { choose_pdf, inspect, cancel, copy_summary };
struct ActionContext { void* owner{}; Action action{}; };

struct ReadResult {
    std::vector<std::byte> bytes;
    std::string error;
};

struct FormattedReport {
    std::string summary;
    std::string fonts;
    std::string findings;
};

struct Completion {
    std::string status;
    FormattedReport report;
    bool succeeded{};
};

[[nodiscard]] bool path_is_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM &&
           type != DRIVE_RAMDISK;
#else
    // Portable C++ has no reliable way to distinguish a local POSIX path from a network mount.
    (void)path;
    return false;
#endif
}

[[nodiscard]] ReadResult read_local_pdf(const std::filesystem::path& path,
                                        std::stop_token cancellation) {
    ReadResult result;
    if (path.empty() || path.native().size() * sizeof(std::filesystem::path::value_type) >
                            kMaximumPathBytes) {
        result.error = "The selected path exceeds the 16 KiB path limit.";
        return result;
    }
    if (path_is_remote_or_unclassified(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local drive.";
        return result;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected PDF could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary_file = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U && GetFileSizeEx(file, &size) != 0 &&
        size.QuadPart > 0;
    if (!ordinary_file || static_cast<unsigned long long>(size.QuadPart) >
                              pdf::kPdfFontAuditorMaximumInputBytes) {
        CloseHandle(file);
        result.error = "Choose an ordinary nonempty PDF within the fixed 32 MiB input limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "PDF font inspection was canceled while reading the file.";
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
        if (count > pdf::kPdfFontAuditorMaximumInputBytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed 32 MiB input limit while being read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(),
                            chunk.begin() + static_cast<std::ptrdiff_t>(count));
    }
    CloseHandle(file);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        result.error = "The selected PDF could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > pdf::kPdfFontAuditorMaximumInputBytes) {
        ::close(file);
        result.error = "Choose an ordinary nonempty PDF within the fixed 32 MiB input limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            result.bytes.clear();
            result.error = "PDF font inspection was canceled while reading the file.";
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
        if (amount > pdf::kPdfFontAuditorMaximumInputBytes - result.bytes.size()) {
            ::close(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed 32 MiB input limit while being read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(),
                            chunk.begin() + static_cast<std::ptrdiff_t>(amount));
    }
    ::close(file);
#endif

    if (result.bytes.empty()) result.error = "The selected PDF is empty.";
    if (cancellation.stop_requested()) {
        result.bytes.clear();
        result.error = "PDF font inspection was canceled after reading the file.";
    }
    return result;
}

[[nodiscard]] std::string display_field(std::string_view value,
                                        std::size_t maximum = kMaximumFieldDisplayBytes) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(value.size(), maximum));
    for (const unsigned char byte : value) {
        const bool printable = byte >= 0x20U && byte <= 0x7eU && byte != '\\';
        const std::size_t needed = printable ? 1U : 4U;
        if (needed > maximum - output.size()) {
            output.append("...");
            break;
        }
        if (printable) {
            output.push_back(static_cast<char>(byte));
        } else {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        }
    }
    return output;
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    if (text.size() > kMaximumPaneBytes - std::min(output.size(), kMaximumPaneBytes)) {
        constexpr std::string_view marker = "\n[Further content hidden at the 1 MiB display limit.]\n";
        const auto remaining = kMaximumPaneBytes - std::min(output.size(), kMaximumPaneBytes);
        if (remaining >= marker.size()) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] FormattedReport format_report(const pdf::PdfFontAuditorReport& report) {
    FormattedReport formatted;
    bool summary_truncated = false;
    bool fonts_truncated = false;
    bool findings_truncated = false;

    std::string summary;
    summary.reserve(2U << 10U);
    summary.append("Read-only qpdf font-resource inspection\n\n");
    summary.append("Input: ").append(std::to_string(report.input_bytes)).append(" bytes\n");
    summary.append("Pages discovered: ").append(std::to_string(report.page_count)).append("\n");
    summary.append("Page-tree nodes visited: ").append(std::to_string(report.page_tree_nodes_visited)).append("\n");
    summary.append("Form XObjects visited: ").append(std::to_string(report.form_xobjects_visited)).append("\n");
    summary.append("Font resource uses: ").append(std::to_string(report.font_resource_uses)).append("\n");
    summary.append("Embedded font programs found: ").append(std::to_string(report.font_uses_with_embedded_programs)).append("\n");
    summary.append("No embedded program reference: ").append(std::to_string(report.font_uses_without_embedded_program_references)).append("\n");
    summary.append("Embedding status unknown: ").append(std::to_string(report.font_uses_with_unknown_embedding_status)).append("\n");
    summary.append("qpdf warnings: ").append(std::to_string(report.qpdf_warning_count)).append("\n");
    summary.append("Parsing completed: ").append(report.parsing_completed ? "yes\n" : "no\n");
    summary.append("Page-tree traversal complete: ").append(report.page_tree_complete ? "yes\n" : "no\n");
    summary.append("Resource traversal complete: ").append(report.resource_traversal_complete ? "yes\n" : "no\n");
    summary.append("Font-use list truncated: ").append(report.font_use_list_truncated ? "yes\n" : "no\n");
    summary.append("Findings truncated: ").append(report.findings_truncated ? "yes\n" : "no\n");
    summary.append("qpdf messages truncated: ").append(report.messages_truncated ? "yes\n" : "no\n");
    summary.append("Resource names truncated: ").append(report.resource_names_truncated ? "yes\n" : "no\n");
    summary.append("Pages without a resource dictionary: ").append(std::to_string(report.pages_without_resource_dictionary)).append("\n\n");
    summary.append("Text coverage\n");
    summary.append("Text extraction provider: ").append(report.text_extraction_available ? "configured\n" : "unavailable\n");
    summary.append("Text extraction complete: ").append(report.text_extraction_complete ? "yes\n" : "no\n");
    summary.append("Text pages attempted: ").append(std::to_string(report.text_pages_attempted)).append("\n");
    summary.append("Pages with extractable text: ").append(std::to_string(report.text_pages_with_extractable_text)).append("\n");
    summary.append("Pages without extractable text: ").append(std::to_string(report.text_pages_without_extractable_text)).append("\n");
    summary.append("Pages with text extraction failure: ").append(std::to_string(report.text_pages_failed)).append("\n");
    summary.append("Pages skipped at the text-byte limit: ").append(std::to_string(report.text_pages_skipped_due_to_limit)).append("\n");
    summary.append("Extracted characters: ").append(std::to_string(report.extracted_character_count)).append("\n");
    summary.append("Code points without a usable Unicode mapping: ").append(std::to_string(report.unusable_code_point_count)).append("\n");
    summary.append("Font uses with attributed text: ").append(std::to_string(report.font_uses_with_attributed_text)).append("\n");
    summary.append("Font uses with unattributed text: ").append(std::to_string(report.font_uses_with_unattributed_text)).append("\n");
    summary.append("Font uses with no extractable text: ").append(std::to_string(report.font_uses_without_extractable_text)).append("\n");
    summary.append("Font uses with failed text extraction: ").append(std::to_string(report.font_uses_with_failed_text_extraction)).append("\n");
    summary.append("Text evidence truncated: ").append(report.text_evidence_truncated ? "yes\n" : "no\n").append("\n");
    summary.append("Coverage limits\n");
    summary.append("Character extraction performed: ").append(report.character_extraction_performed ? "yes\n" : "no\n");
    summary.append("Unsupported-glyph detection performed: ").append(report.unsupported_glyph_detection_performed ? "yes\n" : "no\n");
    summary.append("ToUnicode CMap contents validated: ").append(report.unicode_map_contents_validated ? "yes\n" : "no\n");
    summary.append("Glyph coverage: not evaluated\n");
    summary.append("Text extraction: ").append(report.text_extraction_available ? "page text counted, never retained\n" : "unavailable\n");
    summary.append("A ToUnicode stream is evidence of a stream object only; it does not establish a valid mapping or complete glyph coverage.\n");
    summary.append("A six-uppercase-letter subset prefix is a naming pattern only; it does not verify subset contents.\n");
    summary.append("Font text attribution relies on page exclusivity; it is not per-glyph font evidence, and absent text does not prove missing glyphs.\n");
    append_bounded(formatted.summary, summary, summary_truncated);

    std::string fonts;
    fonts.reserve(std::min<std::size_t>(report.font_uses.size() * 220U, kMaximumPaneBytes));
    fonts.append("Font-use entries: ").append(std::to_string(report.font_uses.size()));
    if (report.font_use_list_truncated) fonts.append(" (core list reached its configured cap)");
    fonts.push_back('\n');
    const auto displayed = std::min(report.font_uses.size(), kMaximumDisplayedFontUses);
    for (std::size_t index = 0U; index < displayed; ++index) {
        const auto& font = report.font_uses[index];
        std::string line;
        line.reserve(1100U);
        line.append("\n#").append(std::to_string(index + 1U)).append("  Page ")
            .append(std::to_string(font.page_number)).append("  ")
            .append(display_field(font.resource_path, 220U)).append("\n");
        line.append("  Font: ").append(display_field(font.base_font_name, 220U))
            .append("  Subtype: ").append(display_field(font.subtype, 80U)).append("\n");
        line.append("  Encoding: ").append(display_field(font.encoding_name, 120U))
            .append("  Encoding differences: ").append(font.encoding_differences_present ? "yes" : "no")
            .append("\n");
        line.append("  Program: ").append(pdf::to_string(font.program_status))
            .append("  Substitution risk: ").append(pdf::to_string(font.substitution_risk)).append("\n");
        line.append("  Unicode map: ").append(pdf::to_string(font.unicode_map_status))
            .append("  Subset prefix pattern: ").append(font.subset_prefix_declared ? "yes" : "no")
            .append("  Standard Base-14: ").append(font.standard_base14_font ? "yes" : "no")
            .append("\n  Glyph coverage: ").append(pdf::to_string(font.glyph_coverage))
            .append("  Text extraction: ").append(pdf::to_string(font.text_extraction))
            .append("  Attributed characters: ").append(std::to_string(font.attributed_extracted_characters))
            .append("\n");
        append_bounded(fonts, line, fonts_truncated);
        if (fonts_truncated) break;
    }
    if (!fonts_truncated && displayed < report.font_uses.size()) {
        append_bounded(fonts, "\n[Desktop display capped at 500 font-use entries; summary totals retain the full report count.]\n",
                       fonts_truncated);
    }
    formatted.fonts = std::move(fonts);

    std::string findings;
    findings.reserve(std::min<std::size_t>(report.findings.size() * 500U + 1024U,
                                            kMaximumPaneBytes));
    findings.append("Findings: ").append(std::to_string(report.findings.size()));
    if (report.findings_truncated) findings.append(" (core findings reached their configured cap)");
    findings.append("\n\n");
    for (const auto& finding : report.findings) {
        std::string line;
        line.reserve(700U);
        line.append(pdf::to_string(finding.severity)).append("  ")
            .append(pdf::to_string(finding.kind));
        if (finding.page_number == 0U) {
            line.append("  Document-wide\n  ");
        } else {
            line.append("  Page ").append(std::to_string(finding.page_number)).append("\n  ");
        }
        line.append(display_field(finding.message, 640U)).append("\n\n");
        append_bounded(findings, line, findings_truncated);
        if (findings_truncated) break;
    }
    if (report.findings.empty()) {
        append_bounded(findings, "No structural font-resource findings were reported by the available checks. This does not imply validated Unicode mappings or glyph coverage.\n",
                       findings_truncated);
    }
    formatted.findings = std::move(findings);
    return formatted;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_pdf(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local PDF to inspect");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("PDF files\t*.pdf\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The native file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string filename_text(filename);
    if (filename_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(filename_text);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

void set_label(Fl_Box* box, std::string_view text) {
    if (box != nullptr) box->copy_label(std::string(text).c_str());
}

Fl_Multiline_Output* make_output(int x, int y, int width, int height) {
    auto* output = new Fl_Multiline_Output(x, y, width, height);
    output->textsize(12);
    output->maximum_size(static_cast<int>(kMaximumPaneBytes));
    output->wrap(Fl_Multiline_Output::WRAP_AT_BOUNDS, 0);
    return output;
}

} // namespace

class PdfFontGlyphAuditorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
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
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 18;
        const int full = std::max(180, width - 36);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PDF Font & Glyph Auditor");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 10, full, 48,
            "Review bounded PDF font-resource and embedding evidence locally. This workspace never rewrites the selected PDF; glyph coverage and text extraction are unavailable.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        choose_button_ = new Fl_Button(left, y + 66, 174, 34, "Choose local PDF…");
        inspect_button_ = new Fl_Button(left + 184, y + 66, 154, 34, "Inspect fonts");
        inspect_button_->labelfont(FL_BOLD);
        inspect_button_->deactivate();
        cancel_button_ = new Fl_Button(left + 348, y + 66, 90, 34, "Cancel");
        cancel_button_->deactivate();
        copy_summary_button_ = new Fl_Button(left + 448, y + 66, 142, 34, "Copy summary");
        copy_summary_button_->deactivate();
        selected_label_ = new Fl_Box(left + 600, y + 66, std::max(100, full - 600), 34,
                                     "No PDF selected; path hidden");
        selected_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_ = new Fl_Box(left, y + 106, full, 34, "Choose an ordinary local PDF to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        auto* summary_caption = new Fl_Box(left, y + 146, full, 22, "Review summary and coverage limits");
        summary_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        summary_caption->labelfont(FL_BOLD);
        summary_ = make_output(left, y + 170, full, 185);
        summary_->value("No report is available. Select a PDF and choose Inspect fonts.\n\n"
                        "The supported checks inspect qpdf's PDF objects and font resources only.");

        auto* fonts_caption = new Fl_Box(left, y + 364, full, 22, "Font resource uses");
        fonts_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        fonts_caption->labelfont(FL_BOLD);
        const int findings_height = std::max(120, std::min(220, height / 4));
        const int fonts_height = std::max(150, height - 170 - 185 - findings_height - 104);
        fonts_ = make_output(left, y + 388, full, fonts_height);
        fonts_->value("Font resources will be listed here after inspection. The desktop list is capped at 500 entries.");

        const int findings_y = y + 388 + fonts_height + 10;
        auto* findings_caption = new Fl_Box(left, findings_y, full, 22,
                                             "Findings and coverage notes");
        findings_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        findings_caption->labelfont(FL_BOLD);
        findings_ = make_output(left, findings_y + 24,
                                full, std::max(90, y + height - (findings_y + 32)));
        findings_->value("Findings and parser warnings will appear here. No change is made to the PDF.");

        bind(choose_button_, Action::choose_pdf, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(copy_summary_button_, Action::copy_summary, 3U);
        page_->end();
        parent_->end();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (choose_button_ != nullptr) busy ? choose_button_->deactivate() : choose_button_->activate();
        if (inspect_button_ != nullptr) {
            if (busy || !selected_path_) inspect_button_->deactivate();
            else inspect_button_->activate();
        }
        if (cancel_button_ != nullptr) busy ? cancel_button_->activate() : cancel_button_->deactivate();
        if (copy_summary_button_ != nullptr) {
            if (busy || !report_available_) copy_summary_button_->deactivate();
            else copy_summary_button_->activate();
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_pdf:
            choose_input();
            break;
        case Action::inspect:
            begin_inspection();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                set_label(status_, "Cancellation requested. An active qpdf parse call may finish before cancellation is observed.");
                cancel_button_->deactivate();
            }
            break;
        case Action::copy_summary:
            if (!busy_ && report_available_ && summary_ != nullptr) {
                const char* text = summary_->value();
                if (text != nullptr) {
                    const auto length = std::char_traits<char>::length(text);
                    Fl::copy(text, static_cast<int>(length), 1);
                    set_label(status_, "Read-only inspection summary copied to the clipboard.");
                }
            }
            break;
        }
    }

    void choose_input() {
        if (busy_) return;
        std::string error;
        auto path = choose_pdf(error);
        if (!path) {
            if (!error.empty()) set_label(status_, error);
            return;
        }
        selected_path_ = std::move(*path);
        report_available_ = false;
        summary_->value("No report is available. Choose Inspect fonts to run the local read-only inspection.");
        fonts_->value("");
        findings_->value("");
        set_label(selected_label_, "A PDF is selected; the file path is hidden.");
        set_label(status_, "Selected PDF has not been analyzed.");
        set_busy(false);
    }

    void begin_inspection() {
        if (busy_) return;
        if (!selected_path_) {
            set_label(status_, "Choose a local PDF before starting the inspection.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto path = *selected_path_;
        report_available_ = false;
        summary_->value("Inspection is running locally…");
        fonts_->value("");
        findings_->value("");
        set_label(status_, "Reading the selected PDF and inspecting bounded font-resource evidence…");
        set_busy(true);
        try {
            worker_ = std::jthread([this, path, token](std::stop_token thread_stop) {
                Completion result;
                try {
                    auto source = read_local_pdf(path, token);
                    if (!source.error.empty()) {
                        result.status = std::move(source.error);
                    } else if (token.stop_requested() || thread_stop.stop_requested()) {
                        result.status = "PDF font inspection was canceled; no report was retained.";
                    } else {
                        auto inspected = pdf::inspect_pdf_fonts(std::span<const std::byte>(source.bytes), {}, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                            result.status = "PDF font inspection could not complete (";
                            result.status.append(nudglet::to_string(error->code)).append("): ")
                                .append(display_field(error->message, 600U));
                        } else if (token.stop_requested() || thread_stop.stop_requested()) {
                            result.status = "PDF font inspection was canceled; no report was retained.";
                        } else {
                            const auto& report = std::get<pdf::PdfFontAuditorReport>(inspected);
                            result.report = format_report(report);
                            result.status = "Read-only inspection completed. Review traversal and coverage status before drawing conclusions.";
                            result.succeeded = true;
                        }
                    }
                } catch (const std::exception&) {
                    result.status = "PDF font inspection stopped after an internal processing error.";
                } catch (...) {
                    result.status = "PDF font inspection stopped after an internal processing error.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{"PDF font inspection was canceled; no report was retained.", {}, false};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_label(status_, "The local inspection worker could not be started.");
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
        report_available_ = completed->succeeded;
        if (completed->succeeded) {
            summary_->value(completed->report.summary.c_str());
            fonts_->value(completed->report.fonts.c_str());
            findings_->value(completed->report.findings.c_str());
        } else {
            summary_->value(completed->status.c_str());
            fonts_->value("");
            findings_->value("");
        }
        set_label(status_, completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* copy_summary_button_{};
    Fl_Box* selected_label_{};
    Fl_Box* status_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* fonts_{};
    Fl_Multiline_Output* findings_{};
    std::optional<std::filesystem::path> selected_path_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::array<ActionContext, 4U> contexts_{};
    bool busy_{};
    bool report_available_{};
    bool poll_scheduled_{};
};

PdfFontGlyphAuditorWorkspace::PdfFontGlyphAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfFontGlyphAuditorWorkspace::~PdfFontGlyphAuditorWorkspace() = default;

} // namespace nudglet::desktop
