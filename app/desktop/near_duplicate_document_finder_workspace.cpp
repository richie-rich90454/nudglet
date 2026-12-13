// SPDX-License-Identifier: GPL-3.0-only
#include "near_duplicate_document_finder_workspace.h"

#include "near_duplicate_pdfium_provider.h"
#include "nudglet/diagnostics/near_duplicate_document_finder.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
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

using nudglet::diagnostics::NearDuplicateDocumentOptions;
using nudglet::diagnostics::NearDuplicateDocumentReport;

constexpr std::size_t kMaximumSelectedDocuments = 200U;
constexpr std::size_t kMaximumSelectedPathBytes = 16U << 10U;
constexpr std::size_t kMaximumRenderedResultBytes = 2U << 20U;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action { choose_files, clear_files, choose_pdfium_worker, choose_ocr_worker,
                    choose_tessdata, scan, cancel };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<NearDuplicateDocumentReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string utf8_path(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence {
        std::string_view bytes;
        std::string_view escaped;
    };
    static constexpr std::array<HiddenSequence, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(value.size());
    for (std::size_t offset = 0U; offset < value.size();) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (offset + sequence.bytes.size() <= value.size() &&
                value.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                result.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            ++offset;
        } else {
            result.push_back(value[offset++]);
        }
    }
    return result;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] bool parse_similarity(const Fl_Input& input, double& value) {
    const char* text = input.value();
    if (text == nullptr || text[0] == '\0') return false;
    const std::string_view input_text(text);
    double parsed{};
    const auto [end, error] = std::from_chars(input_text.data(), input_text.data() + input_text.size(), parsed);
    if (error != std::errc{} || end != input_text.data() + input_text.size() ||
        !std::isfinite(parsed) || parsed <= 0.0 || parsed > 1.0) {
        return false;
    }
    value = parsed;
    return true;
}

void append_bounded(std::string& output, std::string_view value) {
    if (output.size() >= kMaximumRenderedResultBytes) return;
    std::size_t amount = std::min(value.size(), kMaximumRenderedResultBytes - output.size());
    if (amount < value.size()) {
        while (amount > 0U &&
               (static_cast<unsigned char>(value[amount]) & 0xc0U) == 0x80U) {
            --amount;
        }
    }
    output.append(value.substr(0U, amount));
}

} // namespace

class NearDuplicateDocumentFinderWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
    }

    ~Impl() {
        if (polling_) Fl::remove_timeout(poll_callback, this);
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
        if (self->busy_) {
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
        } else {
            self->polling_ = false;
        }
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
        page_ = new Fl_Group(x, y, width, height, "Near-Duplicate Document Finder");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 34, full, 58,
            "Compare local documents with formatting-independent text fingerprints. Files stay on this device and are not changed. PDF text and optional OCR use separately installed local workers and explicitly selected language data.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 96, full, "Documents (up to 200) — supported: text, XML/XHTML, DOCX, ODT, PDF, and raster images");
        choose_button_ = make_button(left, y + 120, 178, "Choose documents...", true);
        clear_button_ = make_button(left + 190, y + 120, 112, "Clear selection");
        make_caption(left + 318, y + 119, 186, "Minimum similarity (0–1)");
        similarity_input_ = new Fl_Input(left + 318, y + 141, 186, 32);
        similarity_input_->value("0.80");
        similarity_input_->maximum_size(16);
        similarity_input_->textsize(13);

        scan_button_ = make_button(left + 518, y + 120, 160, "Find similar documents", true);
        cancel_button_ = make_button(left + 690, y + 120, 112, "Cancel scan");
        cancel_button_->deactivate();
        pdfium_worker_button_ = make_button(left, y + 164, 220, "Choose PDFium worker...");
        ocr_worker_button_ = make_button(left + 232, y + 164, 220, "Choose Tesseract worker...");
        status_ = new Fl_Box(left + 464, y + 164, std::max(100, full - 464), 34,
                             "Choose documents to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        tessdata_input_ = new Fl_Input(left + 152, y + 205, std::max(100, full - 290), 30, "Tessdata folder");
        tessdata_input_->maximum_size(static_cast<int>(kMaximumSelectedPathBytes));
        tessdata_input_->readonly(1);
        tessdata_input_->textsize(12);
        tessdata_button_ = make_button(left + full - 130, y + 202, 130, "Choose folder...");
        ocr_languages_input_ = new Fl_Input(left + 152, y + 240, std::max(100, full - 152), 30,
                                            "OCR language IDs");
        ocr_languages_input_->maximum_size(600);
        ocr_languages_input_->textsize(12);
        auto* provider_note = new Fl_Box(left, y + 274, full, 46,
            "For local OCR, select the Tesseract worker and tessdata folder, then enter installed IDs separated by commas (for example: eng,chi_sim). Scanned PDFs also need the PDFium worker. OCR text is used locally and never included in reports.");
        provider_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        provider_note->labelsize(11);

        make_caption(left, y + 324, full, "Selected documents");
        selection_view_ = new Fl_Multiline_Input(left, y + 346, full, 78);
        selection_view_->readonly(1);
        selection_view_->textsize(12);
        selection_view_->maximum_size(static_cast<int>(512U << 10U));
        selection_view_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        selection_view_->value("No documents selected. Choose several files at once or add another selection.");

        make_caption(left, y + 430, full, "Local analysis report");
        results_ = new Fl_Multiline_Input(left, y + 452, full, std::max(100, height - 474));
        results_->readonly(1);
        results_->textsize(12);
        results_->maximum_size(static_cast<int>(kMaximumRenderedResultBytes));
        results_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        results_->value("Similarity estimates use NFKC case-folded Unicode word shingles and a 64-value MinHash fingerprint. Review each pair; a score is an estimate, not proof that two documents are identical.");

        bind(choose_button_, Action::choose_files, 0U);
        bind(clear_button_, Action::clear_files, 1U);
        bind(pdfium_worker_button_, Action::choose_pdfium_worker, 2U);
        bind(ocr_worker_button_, Action::choose_ocr_worker, 3U);
        bind(tessdata_button_, Action::choose_tessdata, 4U);
        bind(scan_button_, Action::scan, 5U);
        bind(cancel_button_, Action::cancel, 6U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        status_->copy_label(std::string(value).c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy_ && !polling_) {
            polling_ = true;
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        }
        choose_button_->activate();
        clear_button_->activate();
        pdfium_worker_button_->activate();
        ocr_worker_button_->activate();
        tessdata_button_->activate();
        tessdata_input_->activate();
        ocr_languages_input_->activate();
        similarity_input_->activate();
        scan_button_->activate();
        if (busy) {
            choose_button_->deactivate();
            clear_button_->deactivate();
            pdfium_worker_button_->deactivate();
            ocr_worker_button_->deactivate();
            tessdata_button_->deactivate();
            tessdata_input_->deactivate();
            ocr_languages_input_->deactivate();
            similarity_input_->deactivate();
            scan_button_->deactivate();
            cancel_button_->activate();
        } else {
            cancel_button_->deactivate();
        }
    }

    void render_selection() {
        std::string display;
        for (std::size_t index = 0U; index < paths_.size(); ++index) {
            display.append(std::to_string(index + 1U)).append(". ")
                .append(safe_display(utf8_path(paths_[index]))).push_back('\n');
        }
        if (display.empty()) display = "No documents selected. Choose several files at once or add another selection.";
        if (display.size() > (512U << 10U)) {
            std::size_t prefix = 512U << 10U;
            while (prefix > 0U &&
                   (static_cast<unsigned char>(display[prefix]) & 0xc0U) == 0x80U) {
                --prefix;
            }
            display.resize(prefix);
            display.append("\n[Selection display reached its 512 KiB cap.]\n");
        }
        selection_view_->value(display.c_str());
    }

    void choose_files() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose documents for local similarity analysis");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.filter("Supported documents\t*.txt *.text *.md *.markdown *.rst *.csv *.tsv *.log *.xml *.xhtml *.docx *.odt *.pdf *.png *.jpg *.jpeg *.tif *.tiff *.bmp *.webp\nAll files\t*");
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The native file picker could not open.");
            return;
        }
        const int selected_count = chooser.count();
        if (selected_count <= 0) return;
        std::size_t added = 0U;
        for (int index = 0; index < selected_count; ++index) {
            const char* selected = chooser.filename(index);
            if (selected == nullptr || selected[0] == '\0') continue;
            const std::string path_text(selected);
            if (path_text.size() > kMaximumSelectedPathBytes) {
                set_status("A selected path exceeds the desktop's 16 KiB path limit; it was not added.");
                continue;
            }
            try {
                const auto path = std::filesystem::u8path(path_text);
                const auto normalized = path.lexically_normal();
                if (std::find(paths_.begin(), paths_.end(), normalized) != paths_.end()) continue;
                if (paths_.size() >= kMaximumSelectedDocuments) {
                    set_status("The 200-document selection limit has been reached.");
                    break;
                }
                paths_.push_back(normalized);
                ++added;
            } catch (const std::exception&) {
                set_status("A selected path could not be represented as UTF-8; it was not added.");
            }
        }
        render_selection();
        if (added > 0U) {
            results_->value("Selection updated. Press Find similar documents to analyze the selected files locally.");
            set_status(std::to_string(paths_.size()) + " document(s) selected. Inputs are read-only and stay on this device.");
        }
    }

    void clear_files() {
        if (busy_) return;
        paths_.clear();
        render_selection();
        results_->value("Similarity estimates use NFKC case-folded Unicode word shingles and a 64-value MinHash fingerprint. Review each pair; a score is an estimate, not proof that two documents are identical.");
        set_status("Selection cleared. No files were changed.");
    }

    void choose_pdfium_worker() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose the separately installed local PDFium worker");
#if defined(_WIN32)
        chooser.filter("PDFium worker\tnudglet-worker-pdf.exe\nExecutable files\t*.exe\nAll files\t*");
#else
        chooser.filter("PDFium worker\tnudglet-worker-pdf\nAll files\t*");
#endif
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The PDFium worker picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        try {
            const auto path = std::filesystem::u8path(selected).lexically_normal();
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
                set_status("Choose a regular PDFium worker file without a symbolic link.");
                return;
            }
            pdfium_worker_path_ = path;
            pdfium_worker_button_->copy_label("PDFium worker selected");
            results_->value("The selected local PDFium worker extracts embedded text page by page. With OCR configured, pages without searchable text are rendered for local recognition.");
            set_status("PDF text extraction is enabled through the selected isolated local worker.");
        } catch (const std::exception&) {
            set_status("The selected PDFium worker path could not be represented as UTF-8.");
        }
    }

    void choose_ocr_worker() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose the separately installed local Tesseract worker");
#if defined(_WIN32)
        chooser.filter("Tesseract OCR worker\tnudglet-worker-ocr.exe\nExecutable files\t*.exe\nAll files\t*");
#else
        chooser.filter("Tesseract OCR worker\tnudglet-worker-ocr\nAll files\t*");
#endif
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        if (chooser.show() != 0) {
            if (chooser.error() != 0) set_status("The Tesseract worker picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        try {
            const auto path = std::filesystem::u8path(selected).lexically_normal();
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
                set_status("Choose a regular Tesseract worker file without a symbolic link.");
                return;
            }
            ocr_worker_path_ = path;
            ocr_worker_button_->copy_label("Tesseract worker selected");
            set_status("Local OCR is configured only after selecting tessdata and installed language IDs.");
        } catch (const std::exception&) {
            set_status("The selected Tesseract worker path could not be represented as UTF-8.");
        }
    }

    void choose_tessdata() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose the local Tesseract tessdata directory");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        if (chooser.show() != 0) {
            if (chooser.error() != 0) set_status("The local tessdata folder picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        try {
            const auto path = std::filesystem::u8path(selected).lexically_normal();
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
                set_status("Choose a local tessdata directory without a symbolic link.");
                return;
            }
            tessdata_path_ = path;
            const auto display = utf8_path(path);
            tessdata_input_->value(display.c_str());
            set_status("Tessdata is selected. Enter installed model IDs separated by commas to enable local OCR.");
        } catch (const std::exception&) {
            set_status("The selected tessdata path could not be represented as UTF-8.");
        }
    }

    void start_scan() {
        if (busy_) return;
        if (paths_.size() < 2U) {
            set_status("Select at least two documents before starting a comparison.");
            return;
        }
        NearDuplicateDocumentOptions options;
        options.minimum_similarity = 0.80;
        if (!parse_similarity(*similarity_input_, options.minimum_similarity)) {
            set_status("Minimum similarity must be a finite number greater than 0 and no greater than 1.");
            return;
        }
        if (!pdfium_worker_path_.empty()) {
            nudglet::workers::PdfiumWorkerClientOptions pdfium_options;
            pdfium_options.executable = pdfium_worker_path_;
            pdfium_options.maximum_input_bytes = std::min(
                options.maximum_file_bytes, nudglet::workers::kPdfiumWorkerMaximumInputBytes);
            pdfium_options.maximum_text_bytes = std::min(
                options.maximum_extracted_text_bytes_per_document,
                nudglet::workers::kPdfiumWorkerMaximumTextBytes);
            options.pdf_text_extractor = make_near_duplicate_pdfium_text_extractor(
                std::move(pdfium_options));
        }
        const char* raw_languages = ocr_languages_input_->value();
        const std::string language_text = raw_languages == nullptr ? std::string{} : std::string(raw_languages);
        const bool any_ocr_setting = !ocr_worker_path_.empty() || !tessdata_path_.empty() ||
                                     !language_text.empty();
        if (any_ocr_setting) {
            if (ocr_worker_path_.empty() || tessdata_path_.empty() || language_text.empty()) {
                set_status("Local OCR needs a worker, tessdata folder, and at least one installed language ID.");
                results_->value("OCR settings are incomplete. Select all three settings, or clear the OCR language field to scan without OCR.");
                return;
            }
            std::vector<std::string> languages;
            std::size_t start = 0U;
            while (start <= language_text.size()) {
                const auto comma = language_text.find(',', start);
                const auto end = comma == std::string::npos ? language_text.size() : comma;
                std::size_t first = start;
                std::size_t last = end;
                while (first < last && (language_text[first] == ' ' || language_text[first] == '\t')) ++first;
                while (last > first && (language_text[last - 1U] == ' ' || language_text[last - 1U] == '\t')) --last;
                if (first == last || languages.size() >= nudglet::workers::kTesseractOcrWorkerMaximumLanguages) {
                    set_status("Enter 1–16 installed Tesseract language IDs separated by commas.");
                    results_->value("OCR settings are invalid. No analysis was started.");
                    return;
                }
                languages.push_back(language_text.substr(first, last - first));
                if (comma == std::string::npos) break;
                start = comma + 1U;
            }
            nudglet::workers::TesseractOcrWorkerClientOptions ocr_options;
            ocr_options.executable = ocr_worker_path_;
            nudglet::workers::PdfiumWorkerClientOptions pdfium_options;
            pdfium_options.executable = pdfium_worker_path_;
            pdfium_options.maximum_input_bytes = std::min(
                options.maximum_file_bytes, nudglet::workers::kPdfiumWorkerMaximumInputBytes);
            options.local_ocr_extractor = make_near_duplicate_tesseract_ocr_extractor(
                std::move(ocr_options), tessdata_path_, languages, std::move(pdfium_options));
            if (!options.local_ocr_extractor) {
                set_status("The local OCR worker, tessdata directory, or language IDs are unavailable.");
                results_->value("OCR settings could not be configured. No analysis was started.");
                return;
            }
            options.enable_local_ocr = true;
            if (!pdfium_worker_path_.empty()) {
                nudglet::workers::PdfiumWorkerClientOptions combined_pdfium_options;
                combined_pdfium_options.executable = pdfium_worker_path_;
                combined_pdfium_options.maximum_input_bytes = std::min(
                    options.maximum_file_bytes, nudglet::workers::kPdfiumWorkerMaximumInputBytes);
                combined_pdfium_options.maximum_text_bytes = std::min(
                    options.maximum_extracted_text_bytes_per_document,
                    nudglet::workers::kPdfiumWorkerMaximumTextBytes);
                nudglet::workers::TesseractOcrWorkerClientOptions combined_ocr_options;
                combined_ocr_options.executable = ocr_worker_path_;
                options.pdf_document_extractor = make_near_duplicate_pdfium_tesseract_document_extractor(
                    std::move(combined_pdfium_options), std::move(combined_ocr_options), tessdata_path_,
                    std::move(languages));
                if (!options.pdf_document_extractor) {
                    set_status("The PDFium and OCR workers could not be configured together.");
                    results_->value("Page-level PDF text and OCR could not be configured. No analysis was started.");
                    return;
                }
            }
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto selected_paths = paths_;
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        results_->value("Analyzing selected files locally. The inputs are not modified or sent over a network.");
        set_busy(true);
        set_status("Similarity analysis is running locally. Cancel is available.");
        try {
            worker_ = std::jthread([this, selected_paths, options, token](std::stop_token thread_stop) mutable {
                Completion completed;
                try {
                    auto result = nudglet::diagnostics::find_near_duplicate_documents(selected_paths, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completed.error = *error;
                    } else {
                        completed.report = std::get<NearDuplicateDocumentReport>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Document comparison stopped after an internal processing error."};
                } catch (...) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Document comparison stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completed.report.reset();
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "Document comparison was cancelled. No partial report is shown."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local comparison worker could not be started.");
            results_->value("No report was produced because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_files:
            choose_files();
            break;
        case Action::clear_files:
            clear_files();
            break;
        case Action::choose_pdfium_worker:
            choose_pdfium_worker();
            break;
        case Action::choose_ocr_worker:
            choose_ocr_worker();
            break;
        case Action::choose_tessdata:
            choose_tessdata();
            break;
        case Action::scan:
            start_scan();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The local comparison is stopping.");
            }
            break;
        }
    }

    [[nodiscard]] std::string render_report(const NearDuplicateDocumentReport& report) const {
        std::string output;
        output.reserve(std::min<std::size_t>(kMaximumRenderedResultBytes,
                                             report.documents.size() * 192U + report.similar_pairs.size() * 160U));
        append_bounded(output, "Fingerprint: ");
        append_bounded(output, report.fingerprint_algorithm);
        append_bounded(output, "\nDocuments: ");
        append_bounded(output, std::to_string(report.documents.size()));
        append_bounded(output, "  | Text extracted: ");
        append_bounded(output, std::to_string(report.documents_with_text));
        append_bounded(output, "  | OCR used: ");
        append_bounded(output, std::to_string(report.documents_using_ocr));
        append_bounded(output, "  | Pair comparisons: ");
        append_bounded(output, std::to_string(report.pair_comparisons));
        append_bounded(output, "  | Similar pairs: ");
        append_bounded(output, std::to_string(report.similar_pairs.size()));
        append_bounded(output, "  | Review groups: ");
        append_bounded(output, std::to_string(report.groups.size()));
        append_bounded(output, "\nBytes read: ");
        append_bounded(output, std::to_string(report.input_bytes_read));
        append_bounded(output, "  | Extracted text bytes: ");
        append_bounded(output, std::to_string(report.extracted_text_bytes));
        append_bounded(output, "  | Tokens: ");
        append_bounded(output, std::to_string(report.total_tokens));
        append_bounded(output, "\n\nDocuments\n---------\n");
        for (std::size_t index = 0U; index < report.documents.size(); ++index) {
            const auto& document = report.documents[index];
            append_bounded(output, "[");
            append_bounded(output, std::to_string(index + 1U));
            append_bounded(output, "] ");
            append_bounded(output, std::string(nudglet::diagnostics::to_string(document.status)));
            append_bounded(output, " — ");
            append_bounded(output, safe_display(utf8_path(document.path)));
            append_bounded(output, " (");
            append_bounded(output, std::string(nudglet::diagnostics::to_string(document.format)));
            append_bounded(output, ", ");
            append_bounded(output, std::to_string(document.extracted_text_bytes));
            append_bounded(output, " text byte(s), ");
            append_bounded(output, std::to_string(document.token_count));
            append_bounded(output, " token(s)");
            if (document.ocr_used) append_bounded(output, ", local OCR used");
            append_bounded(output, ")");
            if (!document.extraction_method.empty()) {
                append_bounded(output, " — method: ");
                append_bounded(output, document.extraction_method);
            }
            if (!document.message.empty()) {
                append_bounded(output, "\n    ");
                append_bounded(output, document.message);
            }
            append_bounded(output, "\n");
        }
        append_bounded(output, "\nSimilar pairs\n-------------\n");
        if (report.similar_pairs.empty()) append_bounded(output, "No document pairs met the selected threshold.\n");
        for (const auto& pair : report.similar_pairs) {
            if (pair.left_document_index >= report.documents.size() ||
                pair.right_document_index >= report.documents.size()) {
                append_bounded(output, "[The report contained an invalid pair index.]\n");
                continue;
            }
            append_bounded(output, std::to_string(pair.similarity * 100.0));
            append_bounded(output, "%  ");
            append_bounded(output, safe_display(utf8_path(report.documents[pair.left_document_index].path)));
            append_bounded(output, "  <->  ");
            append_bounded(output, safe_display(utf8_path(report.documents[pair.right_document_index].path)));
            append_bounded(output, "\n");
        }
        if (report.fingerprints_truncated) append_bounded(output, "\nWarning: one or more document fingerprints were truncated by configured work limits.\n");
        if (report.pair_comparisons_truncated) append_bounded(output, "Warning: pair scoring stopped at the configured comparison limit.\n");
        if (report.result_pairs_truncated) append_bounded(output, "Warning: additional matching pairs were omitted at the configured result limit.\n");
        if (output.size() >= kMaximumRenderedResultBytes) {
            constexpr std::string_view marker = "\n[Report display reached its 2 MiB cap.]\n";
            std::size_t keep = kMaximumRenderedResultBytes - marker.size();
            while (keep > 0U && keep < output.size() &&
                   (static_cast<unsigned char>(output[keep]) & 0xc0U) == 0x80U) {
                --keep;
            }
            output.resize(std::min(output.size(), keep));
            output.append(marker);
        }
        return output;
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->error) {
            const std::string message = "Analysis incomplete — " + nudglet::to_string(completed->error->code) +
                ": " + completed->error->message +
                "\n\nInputs were not changed or sent over a network.";
            results_->value(message.c_str());
            set_status("Analysis incomplete. Review the error in the report area.");
            return;
        }
        if (!completed->report) {
            results_->value("No complete report was produced. Inputs were not changed.");
            set_status("No complete report was produced.");
            return;
        }
        const auto rendered = render_report(*completed->report);
        results_->value(rendered.c_str());
        const auto& report = *completed->report;
        set_status("Analysis complete: " + std::to_string(report.similar_pairs.size()) +
                   " similar pair(s) in " + std::to_string(report.groups.size()) +
                   " review group(s). Inputs remain unchanged and local.");
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* pdfium_worker_button_{};
    Fl_Button* ocr_worker_button_{};
    Fl_Button* tessdata_button_{};
    Fl_Button* scan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Input* similarity_input_{};
    Fl_Input* tessdata_input_{};
    Fl_Input* ocr_languages_input_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* selection_view_{};
    Fl_Multiline_Input* results_{};
    std::array<ActionContext, 7U> contexts_{};
    std::vector<std::filesystem::path> paths_;
    std::filesystem::path pdfium_worker_path_;
    std::filesystem::path ocr_worker_path_;
    std::filesystem::path tessdata_path_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool polling_{};
};

NearDuplicateDocumentFinderWorkspace::NearDuplicateDocumentFinderWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

NearDuplicateDocumentFinderWorkspace::~NearDuplicateDocumentFinderWorkspace() = default;

} // namespace nudglet::desktop
