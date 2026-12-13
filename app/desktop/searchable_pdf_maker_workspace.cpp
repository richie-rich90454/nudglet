// SPDX-License-Identifier: GPL-3.0-only
#include "searchable_pdf_maker_workspace.h"

#include "nudglet/diagnostics/searchable_pdf_workflow.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/utility/utf8.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace fs = std::filesystem;
using WorkflowRequest = nudglet::diagnostics::SearchablePdfWorkflowRequest;
using WorkflowOptions = nudglet::diagnostics::SearchablePdfWorkflowOptions;
using WorkflowReport = nudglet::diagnostics::SearchablePdfWorkflowReport;
using WorkflowProgress = nudglet::diagnostics::SearchablePdfWorkflowProgress;
using WorkflowStage = nudglet::diagnostics::SearchablePdfWorkflowStage;
using LanguageSelection = nudglet::diagnostics::SearchablePdfLanguageSelection;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumStatusBytes = 8U << 10U;

enum class Action {
    choose_source,
    choose_font,
    choose_tessdata,
    choose_output,
    discover_languages,
    add_language,
    remove_language,
    start,
    cancel
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<WorkflowReport> report;
    std::optional<nudglet::OperationError> error;
    std::vector<std::string> available_languages;
    std::string status;
    bool language_discovery{};
};

[[nodiscard]] std::string safe_text(std::string_view text, std::size_t maximum = 700U) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(std::min(text.size(), maximum));
    for (const auto raw : text) {
        if (result.size() >= maximum) break;
        const auto byte = static_cast<unsigned char>(raw);
        if (byte == static_cast<unsigned char>('\n')) {
            result.push_back('\n');
        } else if (byte < 0x20U || byte == 0x7FU) {
            if (maximum - result.size() < 4U) break;
            result.append("\\x").push_back(digits[byte >> 4U]);
            result.push_back(digits[byte & 0x0FU]);
        } else {
            result.push_back(static_cast<char>(byte));
        }
    }
    if (result.size() < text.size() && maximum - result.size() >= 3U) result.append("...");
    return result;
}

[[nodiscard]] std::optional<fs::path> normalized_path(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try {
        const auto path = fs::u8path(value.begin(), value.end());
        std::error_code error;
        auto absolute = fs::absolute(path, error);
        if (error) return std::nullopt;
        absolute = absolute.lexically_normal();
        if (absolute.empty() || !absolute.is_absolute() || absolute != absolute.lexically_normal()) {
            return std::nullopt;
        }
        return absolute;
    } catch (const fs::filesystem_error&) {
        return std::nullopt;
    }
}

[[nodiscard]] bool valid_bcp47_tag(std::string_view value) noexcept {
    if (value.empty() || value.size() > 35U) return false;
    std::size_t part_index = 0U;
    std::size_t part_length = 0U;
    for (const char character : value) {
        if (character == '-') {
            if ((part_index == 0U && (part_length < 2U || part_length > 3U)) ||
                (part_index != 0U && (part_length == 0U || part_length > 8U))) return false;
            ++part_index;
            part_length = 0U;
            continue;
        }
        const auto byte = static_cast<unsigned char>(character);
        const bool alpha = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';
        if ((part_index == 0U && !alpha) || (part_index != 0U && !alpha && !digit)) return false;
        ++part_length;
    }
    return (part_index == 0U && part_length >= 2U && part_length <= 3U) ||
           (part_index != 0U && part_length > 0U && part_length <= 8U);
}

[[nodiscard]] std::string stage_label(WorkflowStage stage) {
    switch (stage) {
    case WorkflowStage::preflight: return "Preflight";
    case WorkflowStage::inspect_source: return "Inspect source PDF";
    case WorkflowStage::render_and_recognize: return "Render and recognize pages";
    case WorkflowStage::write_text_layer: return "Write invisible text layer";
    case WorkflowStage::verify_output: return "Verify structure, text, geometry, and visuals";
    case WorkflowStage::publish_output: return "Publish and read back output";
    case WorkflowStage::complete: return "Complete";
    }
    return "Working";
}

} // namespace

class SearchablePdfMakerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        operation_cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void path_changed_callback(Fl_Widget* widget, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_report_only();
        if (widget == self->tessdata_) {
            self->clear_language_discovery();
            self->set_status("The tessdata folder changed. Load its local models and assign explicit BCP-47 tags again.");
        } else {
            self->set_status("A selected path changed. Previous coverage was cleared.");
        }
    }

    static void workflow_option_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_report_only();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        std::optional<WorkflowProgress> progress;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
            if (self->pending_progress_) {
                progress = self->pending_progress_;
                self->pending_progress_.reset();
            }
        }
        if (progress.has_value()) self->show_progress(*progress);
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->language_discovery) {
                self->available_languages_ = std::move(completed->available_languages);
                self->available_models_->clear();
                for (const auto& language : self->available_languages_) {
                    const auto label = safe_text(language, 80U);
                    self->available_models_->add(label.c_str());
                }
                if (completed->error.has_value()) {
                    self->set_status("Local Tesseract language discovery failed: " + completed->error->message);
                } else if (self->available_languages_.empty()) {
                    self->set_status("No usable local Tesseract language models were found in this folder.");
                } else {
                    self->set_status("Found " + std::to_string(self->available_languages_.size()) +
                                     " local language model(s). Select a model and add its explicit BCP-47 tag.");
                }
            } else if (completed->error.has_value()) {
                const auto& error = *completed->error;
                if (error.code == nudglet::OperationErrorCode::cancelled) {
                    self->set_status("Searchable-PDF creation was cancelled. No incomplete output was published.");
                } else {
                    self->set_status("Searchable-PDF creation could not complete (" +
                                     std::string(nudglet::to_string(error.code)) + "): " + error.message);
                }
            } else if (completed->report.has_value()) {
                self->apply_report(std::move(*completed->report));
            }
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(160, width - 28);
        const int browse_width = 112;
        const int field_x = left + 110;
        const int field_width = std::max(90, full - 110 - browse_width - 8);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Searchable PDF Maker");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 27, "Searchable PDF Maker");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 40,
            "Create a new PDF with an invisible OCR text layer. PDFium, Tesseract, and PoDoFo run as local providers; no OCR text is shown in progress or coverage summaries.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        source_ = new Fl_Input(field_x, y + 80, field_width, 27, "Source PDF");
        source_->align(FL_ALIGN_LEFT);
        source_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_choice_button(left + full - browse_width, y + 80, browse_width, "Choose PDF...", Action::choose_source);

        font_ = new Fl_Input(field_x, y + 112, field_width, 27, "Font file");
        font_->align(FL_ALIGN_LEFT);
        font_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_choice_button(left + full - browse_width, y + 112, browse_width, "Choose font...", Action::choose_font);

        tessdata_ = new Fl_Input(field_x, y + 144, field_width, 27, "Tessdata folder");
        tessdata_->align(FL_ALIGN_LEFT);
        tessdata_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_choice_button(left + full - browse_width, y + 144, browse_width, "Choose folder...", Action::choose_tessdata);

        output_ = new Fl_Input(field_x, y + 176, field_width, 27, "New output PDF");
        output_->align(FL_ALIGN_LEFT);
        output_->maximum_size(static_cast<int>(kMaximumPathBytes));
        add_choice_button(left + full - browse_width, y + 176, browse_width, "Choose output...", Action::choose_output);

        auto* language_label = new Fl_Box(left, y + 211, full, 20,
            "Local language selection — choose an installed model, assign its explicit BCP-47 tag, then add it");
        language_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        language_label->labelfont(FL_BOLD);
        const int half = (full - 16) / 2;
        available_models_ = new Fl_Browser(left, y + 233, half, 110, "Available local models");
        available_models_->textsize(11);
        selected_models_ = new Fl_Browser(left + half + 16, y + 233, half, 110, "Selected model and BCP-47 tag");
        selected_models_->textsize(11);

        tag_ = new Fl_Input(left + 74, y + 350, std::max(90, half - 94), 27, "BCP-47 tag");
        tag_->align(FL_ALIGN_LEFT);
        tag_->maximum_size(35);
        add_choice_button(left + half - 10, y + 350, 104, "Add model", Action::add_language);
        add_choice_button(left + half + 102, y + 350, 104, "Remove selected", Action::remove_language);
        add_choice_button(left + half + 214, y + 350, 124, "Load local models", Action::discover_languages);

        auto* ocr_label = new Fl_Box(left, y + 384, 94, 27, "OCR resolution");
        ocr_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        dpi_ = new Fl_Choice(left + 96, y + 384, 86, 27);
        dpi_->add("150 DPI|200 DPI|300 DPI|400 DPI|600 DPI");
        dpi_->value(2);
        auto* confidence_label = new Fl_Box(left + 197, y + 384, 145, 27, "Minimum confidence (0–1)");
        confidence_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        confidence_ = new Fl_Input(left + 346, y + 384, 70, 27);
        confidence_->value("0");
        confidence_->maximum_size(16);
        auto* provider_notice = new Fl_Box(left + 430, y + 384, std::max(80, full - 430), 29,
            "Local worker binaries are required. Unsupported encryption, signatures, rotation, page boxes, fonts, and text boxes fail closed.");
        provider_notice->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        provider_notice->labelsize(10);

        start_ = add_button(left, y + 420, 168, "Create and verify PDF", Action::start, true);
        cancel_ = add_button(left + 178, y + 420, 100, "Cancel", Action::cancel);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 290, y + 420, std::max(100, full - 290), 32, "Choose source, font, tessdata, languages, and a new output path.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        progress_ = new Fl_Progress(left, y + 458, full, 22);
        progress_->minimum(0.0);
        progress_->maximum(100.0);
        progress_->value(0.0);
        progress_->selection_color(FL_GREEN);
        coverage_ = new Fl_Multiline_Output(left, y + 488, full, std::max(90, height - 503), "Coverage and output review");
        coverage_->align(FL_ALIGN_TOP_LEFT);
        coverage_->value("No output has been created. After verification, this area shows page coverage, searchable block counts, exact-byte readback, and provider limitations. It never displays OCR text.");

        page_->end();
        parent_->end();
        source_->callback(path_changed_callback, this);
        font_->callback(path_changed_callback, this);
        tessdata_->callback(path_changed_callback, this);
        output_->callback(path_changed_callback, this);
        dpi_->callback(workflow_option_changed_callback, this);
        confidence_->callback(workflow_option_changed_callback, this);
        set_controls(true);
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_status(std::string_view value) {
        const auto bounded = safe_text(value, 1'000U);
        const auto label = "Status: " + bounded;
        status_->copy_label(label.c_str());
        status_->redraw();
    }

    void clear_language_discovery() {
        available_languages_.clear();
        available_models_->clear();
        language_selections_.clear();
        selected_models_->clear();
    }

    void clear_report_only() {
        report_.reset();
        coverage_->value("No current output is attested. Complete the workflow to review page coverage and provider limitations.");
        progress_->value(0.0);
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(source_), static_cast<Fl_Widget*>(font_),
                             static_cast<Fl_Widget*>(tessdata_), static_cast<Fl_Widget*>(output_),
                             static_cast<Fl_Widget*>(available_models_), static_cast<Fl_Widget*>(selected_models_),
                             static_cast<Fl_Widget*>(tag_), static_cast<Fl_Widget*>(dpi_),
                             static_cast<Fl_Widget*>(confidence_), static_cast<Fl_Widget*>(start_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        for (auto* widget : choice_buttons_) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (active) cancel_->deactivate(); else cancel_->activate();
        if (active) {
            start_->activate();
        } else {
            start_->deactivate();
        }
    }

    Fl_Button* add_choice_button(int x, int y, int width, const char* label, Action action) {
        auto* button = add_button(x, y, width, label, action);
        choice_buttons_.push_back(button);
        return button;
    }

    void show_progress(const WorkflowProgress& value) {
        progress_->value(static_cast<double>(std::min<std::uint32_t>(value.stage_percent, 100U)));
        std::string status(stage_label(value.stage));
        status.append(": ").append(std::to_string(std::min<std::uint32_t>(value.stage_percent, 100U))).append("%");
        if (value.total_pages != 0U) {
            status.append(" — page ").append(std::to_string(value.completed_pages)).append(" of ")
                .append(std::to_string(value.total_pages));
        }
        set_status(status);
    }

    void update_progress(const WorkflowProgress& value) {
        std::lock_guard lock(mutex_);
        pending_progress_ = value;
    }

    void launch(std::function<Completion(std::stop_token)> work, std::string_view message) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            pending_progress_.reset();
        }
        operation_cancellation_ = std::stop_source{};
        busy_ = true;
        set_controls(false);
        progress_->value(0.0);
        set_status(message);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token worker_stop) mutable {
            std::stop_callback stop_bridge(worker_stop, [this] { operation_cancellation_.request_stop(); });
            Completion result;
            try {
                result = work(operation_cancellation_.get_token());
            } catch (const std::exception&) {
                result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The searchable-PDF workspace stopped after an internal processing error."};
                result.status = "Searchable-PDF creation could not complete due to an internal processing error.";
            } catch (...) {
                result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The searchable-PDF workspace stopped after an internal processing error."};
                result.status = "Searchable-PDF creation could not complete due to an internal processing error.";
            }
            std::lock_guard lock(mutex_);
            completion_ = std::move(result);
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    bool choose_file(Fl_Input& input, Fl_Native_File_Chooser::Type type,
                     std::string_view title, const char* filter) {
        Fl_Native_File_Chooser chooser;
        const auto chooser_title = std::string(title);
        chooser.title(chooser_title.c_str());
        chooser.type(type);
        chooser.options(0);
        if (filter != nullptr) chooser.filter(filter);
        if (chooser.show() != 0 || chooser.filename() == nullptr) return false;
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The selected path is empty or exceeds 16 KiB.");
            return false;
        }
        input.value(selected.c_str());
        input.do_callback();
        return true;
    }

    [[nodiscard]] std::optional<fs::path> read_path(const Fl_Input& input) {
        const char* value = input.value();
        if (value == nullptr) return std::nullopt;
        return normalized_path(value);
    }

    void discover_languages() {
        const auto directory = read_path(*tessdata_);
        if (!directory) {
            set_status("Choose or enter an explicit local tessdata directory first.");
            return;
        }
        available_languages_.clear();
        available_models_->clear();
        language_selections_.clear();
        selected_models_->clear();
        clear_report_only();
        launch([directory = *directory](std::stop_token token) {
            Completion completion;
            completion.language_discovery = true;
            nudglet::workers::TesseractOcrWorkerClient client({});
            auto result = client.list_installed_languages(directory, "desktop-searchable-pdf-languages", token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completion.error = *error;
                completion.status = "Local Tesseract model discovery did not complete.";
                return completion;
            }
            const auto& availability = std::get<nudglet::workers::TesseractOcrWorkerAvailability>(result);
            if (!availability.tessdata_directory_available) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                    "The selected local tessdata directory is unavailable or contains no usable models."};
                completion.status = "No usable local Tesseract models are available.";
                return completion;
            }
            completion.available_languages = availability.installed_languages;
            completion.status = "Local Tesseract language discovery completed.";
            return completion;
        }, "Checking only the selected local tessdata directory for installed language models…");
    }

    void add_language() {
        const int row = available_models_->value();
        const char* selected = row > 0 ? available_models_->text(row) : nullptr;
        const char* raw_tag = tag_->value();
        if (selected == nullptr || raw_tag == nullptr || !valid_bcp47_tag(raw_tag)) {
            set_status("Select one available model and enter its explicit BCP-47 tag.");
            return;
        }
        const std::string model(selected);
        const std::string tag(raw_tag);
        if (std::any_of(language_selections_.begin(), language_selections_.end(),
                        [&](const auto& item) { return item.tesseract_language_id == model; })) {
            set_status("That local model is already selected; each model can be added once.");
            return;
        }
        if (language_selections_.size() >= nudglet::workers::kTesseractOcrWorkerMaximumLanguages) {
            set_status("The workflow supports at most 16 explicitly selected local models.");
            return;
        }
        language_selections_.push_back({model, tag});
        const auto label = safe_text(model + " = " + tag, 100U);
        selected_models_->add(label.c_str());
        tag_->value("");
        clear_report_only();
    }

    void remove_language() {
        const int row = selected_models_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > language_selections_.size()) {
            set_status("Select one mapped language to remove.");
            return;
        }
        selected_models_->remove(row);
        language_selections_.erase(language_selections_.begin() + (row - 1));
        clear_report_only();
    }

    void clear_report_only() {
        report_.reset();
        progress_->value(0.0);
        coverage_->value("The selected languages changed. Create and verify the PDF again to review current coverage.");
    }

    [[nodiscard]] std::optional<double> minimum_confidence() const {
        const char* raw = confidence_->value();
        if (raw == nullptr || raw[0] == '\0') return std::nullopt;
        double value = 0.0;
        const auto end = raw + std::char_traits<char>::length(raw);
        const auto parsed = std::from_chars(raw, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(value) || value < 0.0 || value > 1.0) {
            return std::nullopt;
        }
        return value;
    }

    [[nodiscard]] std::uint32_t selected_dpi() const {
        switch (dpi_->value()) {
        case 0: return 150U;
        case 1: return 200U;
        case 2: return 300U;
        case 3: return 400U;
        case 4: return 600U;
        default: return 0U;
        }
    }

    void start() {
        const auto source = read_path(*source_);
        const auto font = read_path(*font_);
        const auto tessdata = read_path(*tessdata_);
        const auto output = read_path(*output_);
        const auto confidence = minimum_confidence();
        const auto dpi = selected_dpi();
        if (!source || !font || !tessdata || !output) {
            set_status("Choose absolute local source, font, tessdata, and new output paths.");
            return;
        }
        if (language_selections_.empty()) {
            set_status("Select at least one installed local model and assign its BCP-47 tag.");
            return;
        }
        if (!confidence || dpi == 0U) {
            set_status("Confidence must be a number from 0 to 1, and a supported OCR resolution must be selected.");
            return;
        }

        WorkflowRequest request;
        request.source_pdf_path = *source;
        request.font_file_path = *font;
        request.tessdata_directory = *tessdata;
        request.output_pdf_path = *output;
        request.languages = language_selections_;
        request.ocr_dpi = dpi;
        request.minimum_block_confidence = *confidence;
        launch([this, request = std::move(request)](std::stop_token token) mutable {
            Completion completion;
            auto data_root = nudglet::platform::ensure_user_application_directory(
                nudglet::platform::ApplicationDirectoryKind::data);
            if (const auto* error = std::get_if<nudglet::OperationError>(&data_root)) {
                completion.error = *error;
                completion.status = "The private per-user application data directory is unavailable.";
                return completion;
            }
            request.private_workspace_root = std::get<fs::path>(std::move(data_root));
            WorkflowOptions options;
            const auto progress_callback = [this](const WorkflowProgress& progress) {
                update_progress(progress);
            };
            auto result = nudglet::diagnostics::make_searchable_pdf_from_file(
                request, options, progress_callback, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completion.error = *error;
                completion.status = "Searchable-PDF creation did not complete.";
                return completion;
            }
            completion.report = std::get<WorkflowReport>(std::move(result));
            completion.status = "The new searchable PDF passed independent structure, text, geometry, visual, and persisted-byte verification.";
            return completion;
        }, "Starting bounded local PDF inspection, OCR, writing, and independent verification…");
    }

    void apply_report(WorkflowReport report) {
        report_ = std::move(report);
        const auto& value = *report_;
        const auto output_path_utf8 = nudglet::utility::to_utf8(value.output_pdf_path.generic_u8string());
        std::string summary;
        summary.append("Output: ").append(safe_text(output_path_utf8, 300U));
        summary.append("\nSource bytes: ").append(std::to_string(value.source_bytes))
            .append("; verified output bytes: ").append(std::to_string(value.output_bytes));
        summary.append("\nPages: ").append(std::to_string(value.page_count))
            .append("; searchable OCR blocks: ").append(std::to_string(value.text_block_count))
            .append("; no-text pages: ").append(std::to_string(value.no_text_page_count));
        summary.append("\nOCR block confidence: ");
        if (value.minimum_block_confidence.has_value() && value.mean_block_confidence.has_value()) {
            summary.append("minimum ").append(std::to_string(*value.minimum_block_confidence))
                .append("; mean ").append(std::to_string(*value.mean_block_confidence));
        } else {
            summary.append("no recognized text blocks");
        }
        summary.append("\nCoverage: PDF structure ").append(value.output_structure_verified ? "verified" : "not verified")
            .append("; searchable text ").append(value.searchable_text_verified ? "verified" : "not verified")
            .append("; geometry ").append(value.page_geometry_preserved ? "preserved" : "not confirmed")
            .append("; rendered visuals ").append(value.page_visuals_preserved ? "preserved" : "not confirmed")
            .append("; final persisted bytes ").append(value.final_persisted_bytes_match_attested_bytes ? "match" : "do not match");
        summary.append("\nSHA-256: source ").append(value.source_sha256_hex)
            .append("; output ").append(value.output_sha256_hex);
        summary.append("\nSelected local Tesseract models: ");
        for (std::size_t index = 0U; index < value.selected_tesseract_languages.size(); ++index) {
            if (index != 0U) summary.append(", ");
            summary.append(safe_text(value.selected_tesseract_languages[index], 80U));
        }
        summary.append("\nProvider limitations:");
        for (const auto& limitation : value.provider_limitations) {
            summary.append("\n• ").append(safe_text(limitation, 500U));
        }
        summary.append("\n\nOCR text is intentionally omitted from this coverage review.");
        coverage_->value(safe_text(summary, kMaximumStatusBytes).c_str());
        progress_->value(100.0);
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose_source:
            choose_file(*source_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose a local source PDF", "PDF documents\t*.pdf\nAll files\t*");
            break;
        case Action::choose_font:
            choose_file(*font_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose a local TrueType/OpenType font", "TrueType/OpenType fonts\t*.ttf\nOpenType fonts\t*.otf\nAll files\t*");
            break;
        case Action::choose_tessdata:
            if (choose_file(*tessdata_, Fl_Native_File_Chooser::BROWSE_DIRECTORY,
                            "Choose a local Tesseract tessdata folder", nullptr)) {
                discover_languages();
            }
            break;
        case Action::choose_output:
            choose_file(*output_, Fl_Native_File_Chooser::BROWSE_SAVE_FILE, "Choose a new output PDF path", "PDF documents\t*.pdf");
            break;
        case Action::discover_languages: discover_languages(); break;
        case Action::add_language: add_language(); break;
        case Action::remove_language: remove_language(); break;
        case Action::start: start(); break;
        case Action::cancel:
            if (busy_) {
                operation_cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                set_status("Cancellation requested. The current worker will stop and no incomplete output will be published.");
            }
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* source_{};
    Fl_Input* font_{};
    Fl_Input* tessdata_{};
    Fl_Input* output_{};
    Fl_Input* tag_{};
    Fl_Input* confidence_{};
    Fl_Choice* dpi_{};
    Fl_Browser* available_models_{};
    Fl_Browser* selected_models_{};
    Fl_Button* start_{};
    Fl_Button* cancel_{};
    Fl_Box* status_{};
    Fl_Progress* progress_{};
    Fl_Multiline_Output* coverage_{};
    std::vector<Fl_Button*> choice_buttons_;
    std::vector<ActionContext*> contexts_;
    std::vector<std::string> available_languages_;
    std::vector<LanguageSelection> language_selections_;
    std::optional<WorkflowReport> report_;
    std::jthread worker_;
    std::stop_source operation_cancellation_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::optional<WorkflowProgress> pending_progress_;
    bool busy_{};
};

SearchablePdfMakerWorkspace::SearchablePdfMakerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

SearchablePdfMakerWorkspace::~SearchablePdfMakerWorkspace() = default;

} // namespace nudglet::desktop
