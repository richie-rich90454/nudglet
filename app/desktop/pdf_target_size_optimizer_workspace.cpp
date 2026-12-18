// SPDX-License-Identifier: GPL-3.0-only
#include "pdf_target_size_optimizer_workspace.h"

#include "nudglet/diagnostics/pdf_target_size_optimizer.h"
#include "nudglet/diagnostics/pdf_target_size_optimizer_qpdf_backend.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Browser.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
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

namespace pdf = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumRenderedBytes = 512U << 10U;
constexpr std::size_t kMaximumQualityCandidatesPerImage = pdf::kPdfTargetOptimizerMaximumOptionsPerAsset - 1U;

enum class Action {
    plan,
    cancel,
    add_page,
    remove_page,
    save_page,
    page_selected,
    add_asset,
    remove_asset,
    save_asset,
    asset_selected,
    page_choice_changed,
    add_candidate,
    remove_candidate,
    candidate_selected,
    page_result_selected,
    image_result_selected,
    choose_local_pdf,
    inspect_local_pdf,
    create_local_pdf_copy,
    choose_pdfium_worker,
    apply_local_image_quality,
    optimize_local_pdf,
    preview_selected_page,
    local_preview_page_selected,
    facts_changed
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct PlanningResult {
    pdf::PdfTargetOptimizationInput input;
    pdf::PdfTargetOptimizationReport plan;
    pdf::PdfTargetSizeVerification verification;
    double quality_loss_ceiling{};
    std::size_t minimum_pixels{};
    std::size_t candidates_above_ceiling{};
};

struct Completion {
    std::optional<PlanningResult> result;
    std::optional<nudglet::OperationError> error;
};

struct PagePreviewComparison {
    std::size_t page_number{};
    std::uint32_t width_pixels{};
    std::uint32_t height_pixels{};
    std::vector<std::uint8_t> before_rgb24;
    std::vector<std::uint8_t> after_rgb24;
    double mean_absolute_channel_difference{};
    double changed_pixel_percent{};
};

struct LocalCompletion {
    std::optional<pdf::PdfTargetQpdfInspection> inspection;
    std::optional<pdf::PdfTargetQpdfCopyResult> copy;
    std::optional<pdf::PdfTargetQpdfOptimizationResult> optimization;
    std::optional<PagePreviewComparison> preview;
    std::optional<nudglet::OperationError> error;
    bool is_copy_operation{};
    bool is_optimization_operation{};
    bool is_preview_operation{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t minimum,
                              std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_quality_loss(const Fl_Input& input, double& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    double parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(),
                                              parsed, std::chars_format::general);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(parsed) ||
        parsed < 0.0 || parsed > 1.0) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool valid_identifier(std::string_view value) noexcept {
    if (value.empty() || value.size() > pdf::kPdfTargetOptimizerMaximumIdentifierBytes) return false;
    for (const char character : value) {
        const bool allowed = (character >= 'A' && character <= 'Z') ||
                             (character >= 'a' && character <= 'z') ||
                             (character >= '0' && character <= '9') || character == '_' ||
                             character == '-' || character == '.';
        if (!allowed) return false;
    }
    return true;
}

void append_bounded(std::string& output, std::string_view value) {
    if (output.size() >= kMaximumRenderedBytes) return;
    auto count = std::min(value.size(), kMaximumRenderedBytes - output.size());
    if (count < value.size()) {
        while (count > 0U && count < value.size() &&
               (static_cast<unsigned char>(value[count]) & 0xc0U) == 0x80U) --count;
    }
    output.append(value.substr(0U, count));
}

[[nodiscard]] std::string bytes_label(std::size_t bytes) {
    return std::to_string(bytes) + " bytes";
}

[[nodiscard]] Completion plan_and_report(pdf::PdfTargetOptimizationInput input,
                                         double quality_loss_ceiling,
                                         std::size_t minimum_pixels,
                                         std::size_t candidates_above_ceiling,
                                         std::stop_token cancellation) {
    Completion completion;
    auto planned = pdf::plan_pdf_target_size(input, {}, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&planned)) {
        completion.error = *error;
        return completion;
    }
    auto report = std::get<pdf::PdfTargetOptimizationReport>(std::move(planned));

    // The workspace has no PDF writer. Run the verifier with empty evidence so the displayed
    // verification state explicitly remains incomplete and cannot claim an output was produced.
    const pdf::PdfOptimizationWriterEvidence no_writer_evidence{};
    auto verified = pdf::verify_pdf_target_size_output(input, report, no_writer_evidence, {}, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&verified)) {
        completion.error = *error;
        return completion;
    }
    PlanningResult result;
    result.input = std::move(input);
    result.plan = std::move(report);
    result.verification = std::get<pdf::PdfTargetSizeVerification>(std::move(verified));
    result.quality_loss_ceiling = quality_loss_ceiling;
    result.minimum_pixels = minimum_pixels;
    result.candidates_above_ceiling = candidates_above_ceiling;
    completion.result = std::move(result);
    return completion;
}

[[nodiscard]] std::unique_ptr<Fl_RGB_Image> make_preview_image(
    const std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t height) {
    if (width == 0U || height == 0U ||
        pixels.size() != static_cast<std::size_t>(width) * height * 3U) return {};
    const double scale = std::min({1.0, 540.0 / static_cast<double>(width),
                                  610.0 / static_cast<double>(height)});
    const int scaled_width = std::max(1, static_cast<int>(std::lround(width * scale)));
    const int scaled_height = std::max(1, static_cast<int>(std::lround(height * scale)));
    Fl_RGB_Image source(pixels.data(), static_cast<int>(width), static_cast<int>(height), 3);
    auto* copy = dynamic_cast<Fl_RGB_Image*>(source.copy(scaled_width, scaled_height));
    return std::unique_ptr<Fl_RGB_Image>(copy);
}

class PageComparisonWindow final : public Fl_Window {
public:
    explicit PageComparisonWindow(PagePreviewComparison comparison)
        : Fl_Window(1160, 720, "Keep This Page Sharp — before and after"),
          before_pixels_(std::move(comparison.before_rgb24)),
          after_pixels_(std::move(comparison.after_rgb24)) {
        const auto page = std::to_string(comparison.page_number);
        copy_label(("Page " + page + " — rendered source and optimized PDF").c_str());
        auto* before_label = new Fl_Box(10, 8, 550, 24, "Before — original PDF");
        before_label->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        before_image_ = make_preview_image(before_pixels_, comparison.width_pixels, comparison.height_pixels);
        before_box_ = new Fl_Box(10, 34, 550, 650, "Source render unavailable");
        before_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        if (before_image_) { before_box_->label(""); before_box_->image(before_image_.get()); }

        auto* after_label = new Fl_Box(580, 8, 550, 24, "After — verified output PDF");
        after_label->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        after_image_ = make_preview_image(after_pixels_, comparison.width_pixels, comparison.height_pixels);
        after_box_ = new Fl_Box(580, 34, 550, 650, "Output render unavailable");
        after_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        if (after_image_) { after_box_->label(""); after_box_->image(after_image_.get()); }

        std::ostringstream caption;
        caption << "Rendered at 96 DPI  |  " << comparison.width_pixels << " × " << comparison.height_pixels
                << " pixels  |  mean absolute channel difference " << std::fixed << std::setprecision(3)
                << comparison.mean_absolute_channel_difference << " / 255  |  pixels changed by more than 8/255: "
                << std::setprecision(2) << comparison.changed_pixel_percent << "%";
        auto* metrics = new Fl_Box(10, 690, 1120, 22, caption.str().c_str());
        metrics->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        end();
        resizable(this);
        size_range(640, 420);
    }

    ~PageComparisonWindow() override {
        if (before_box_ != nullptr) before_box_->image(nullptr);
        if (after_box_ != nullptr) after_box_->image(nullptr);
    }

private:
    // The pixel buffers outlive the non-owning FLTK image views.
    std::vector<std::uint8_t> before_pixels_;
    std::vector<std::uint8_t> after_pixels_;
    std::unique_ptr<Fl_RGB_Image> before_image_;
    std::unique_ptr<Fl_RGB_Image> after_image_;
    Fl_Box* before_box_{};
    Fl_Box* after_box_{};
};

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_render_artifact(
    const std::filesystem::path& path, std::size_t expected_bytes) {
    std::error_code filesystem_error;
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size != expected_bytes || size > (12U << 20U)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "A bounded PDF preview artifact did not match its render metadata."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                               "A bounded PDF preview artifact could not be opened."};
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!input || static_cast<std::size_t>(input.gcount()) != bytes.size()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "A bounded PDF preview artifact could not be read completely."};
    }
    return bytes;
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> tightly_packed_rgb24(
    const workers::PdfiumRenderedPage& page) {
    const auto width = static_cast<std::size_t>(page.width_pixels);
    const auto height = static_cast<std::size_t>(page.height_pixels);
    if (width == 0U || height == 0U || width > std::numeric_limits<std::size_t>::max() / 3U) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "PDFium returned RGB preview dimensions outside the supported bounds."};
    }
    const auto minimum_stride = width * 3U;
    if (page.row_stride_bytes < minimum_stride || page.row_stride_bytes > (12U << 20U) ||
        height > std::numeric_limits<std::size_t>::max() / page.row_stride_bytes ||
        page.byte_count != page.row_stride_bytes * page.height_pixels ||
        page.byte_count > (12U << 20U) ||
        height > std::numeric_limits<std::size_t>::max() / minimum_stride) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "PDFium returned inconsistent RGB preview dimensions or stride."};
    }
    const auto bytes = read_render_artifact(page.artifact_path, page.byte_count);
    if (const auto* error = std::get_if<nudglet::OperationError>(&bytes)) return *error;
    const auto& source = std::get<std::vector<std::uint8_t>>(bytes);
    const auto output_stride = minimum_stride;
    std::vector<std::uint8_t> output(output_stride * page.height_pixels);
    for (std::size_t row = 0U; row < height; ++row) {
        std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(row * page.row_stride_bytes),
                    output_stride,
                    output.begin() + static_cast<std::ptrdiff_t>(row * output_stride));
    }
    return output;
}

} // namespace

class PdfTargetSizeOptimizerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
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
    static void widget_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    Fl_Input* add_input(int x, int y, int width, const char* label, int max_chars = 20) {
        auto* input = new Fl_Input(x, y, width, 25, label);
        input->maximum_size(max_chars);
        input->textsize(11);
        bind(input, Action::facts_changed);
        return input;
    }

    Fl_Multiline_Output* add_output(int x, int y, int width, int height) {
        auto* output = new Fl_Multiline_Output(x, y, width, height);
        output->textsize(11);
        output->wrap(1);
        return output;
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = std::max(parent_tabs_->w(), 440);
        const int height = std::max(parent_tabs_->h(), 560);
        const int left = x + 14;
        const int full = width - 28;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Keep This Page Sharp");
        page_->begin();
        auto* title = new Fl_Box(left, y + 5, full, 26, "Keep This Page Sharp");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);
        auto* disclosure = new Fl_Box(
            left, y + 33, full, 35,
            "Inspect local PDF resources, create a lossless compact copy, or recompress eligible JPEG images toward a measured byte limit. Selected pages/images can be protected; PDFium can compare affected pages before and after.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(11);

        auto* source_label = new Fl_Box(left, y + 71, 72, 24, "Source bytes");
        source_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_bytes_ = add_input(left + 76, y + 71, 104, "", 16);
        auto* target_label = new Fl_Box(left + 190, y + 71, 80, 24, "Maximum target");
        target_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        target_bytes_ = add_input(left + 272, y + 71, 104, "", 16);
        auto* fixed_label = new Fl_Box(left + 386, y + 71, 92, 24, "Shared fixed bytes");
        fixed_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        shared_fixed_bytes_ = add_input(left + 480, y + 71, 108, "", 16);
        auto* loss_label = new Fl_Box(left + 600, y + 71, 114, 24, "Maximum image loss");
        loss_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        maximum_quality_loss_ = add_input(left + 718, y + 71, 52, "", 6);
        maximum_quality_loss_->value("0.25");
        auto* pixels_label = new Fl_Box(left + 782, y + 71, 112, 24, "Minimum image pixels");
        pixels_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        minimum_pixels_ = add_input(left + 898, y + 71, 94, "", 12);
        minimum_pixels_->value("0");

        coverage_check_ = new Fl_Check_Button(left, y + 100, full, 23,
            "I independently measured every page and image; this workspace does not inspect the source PDF.");
        coverage_check_->labelsize(11);
        bind(coverage_check_, Action::facts_changed);
        unsupported_check_ = new Fl_Check_Button(left, y + 122, full, 23,
            "Shared or unsupported image data is accounted as fixed/protected content, not as mutable candidates.");
        unsupported_check_->labelsize(11);
        bind(unsupported_check_, Action::facts_changed);

        plan_button_ = add_button(left, y + 148, 142, "Plan target size", Action::plan, true);
        cancel_button_ = add_button(left + 150, y + 148, 80, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 240, y + 148, std::max(100, full - 240), 30,
                             "Enter complete measured document, page, and image facts.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int tabs_y = y + 183;
        const int tabs_height = std::max(250, height - 195);
        tabs_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        tabs_->begin();
        build_local_pdf_tab(left, tabs_y, full, tabs_height);
        build_pages_tab(left, tabs_y, full, tabs_height);
        build_assets_tab(left, tabs_y, full, tabs_height);
        build_review_tab(left, tabs_y, full, tabs_height);
        tabs_->end();
        page_->end();
        parent_tabs_->end();
        refresh_pages();
        show_no_page();
        set_controls(false);
    }

    void build_pages_tab(int left, int tabs_y, int full, int tabs_height) {
        pages_tab_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Page facts");
        pages_tab_->begin();
        const int y = tabs_y + 30;
        const int body_height = tabs_height - 38;
        const int list_width = std::max(185, full * 28 / 100);
        page_list_ = new Fl_Browser(left, y, list_width, body_height);
        page_list_->textsize(10);
        page_list_->when(FL_WHEN_CHANGED);
        bind(page_list_, Action::page_selected);
        add_page_button_ = add_button(left, y + body_height - 70, 82, "Add page", Action::add_page);
        remove_page_button_ = add_button(left + 88, y + body_height - 70, 90, "Remove page", Action::remove_page);

        const int form_x = left + list_width + 12;
        const int form_width = std::max(160, full - list_width - 12);
        auto* note = new Fl_Box(form_x, y, form_width, 42,
            "Enter one-based pages in order. Page bytes must equal fixed non-image bytes plus every image stream; vector and font bytes are subsets of fixed bytes.");
        note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        note->labelsize(11);
        auto* original_label = new Fl_Box(form_x, y + 49, 150, 23, "Original page bytes");
        original_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_original_bytes_ = add_input(form_x + 154, y + 49, 150, "", 16);
        auto* fixed_label = new Fl_Box(form_x, y + 79, 150, 23, "Fixed non-image bytes");
        fixed_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_fixed_bytes_ = add_input(form_x + 154, y + 79, 150, "", 16);
        auto* vector_label = new Fl_Box(form_x, y + 109, 150, 23, "Vector content bytes");
        vector_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_vector_bytes_ = add_input(form_x + 154, y + 109, 150, "", 16);
        auto* font_label = new Fl_Box(form_x, y + 139, 150, 23, "Font bytes");
        font_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_font_bytes_ = add_input(form_x + 154, y + 139, 150, "", 16);
        page_protected_ = new Fl_Check_Button(form_x, y + 171, form_width, 24,
                                               "Protect this entire page");
        page_protected_->labelsize(11);
        bind(page_protected_, Action::facts_changed);
        save_page_button_ = add_button(form_x, y + 202, 132, "Save page facts", Action::save_page, true);
        auto* asset_note = new Fl_Box(form_x, y + 239, form_width, 52,
            "Image stream facts and measured recompression candidates are entered on the Image assets tab. Protected pages are always planned byte-for-byte unchanged.");
        asset_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        asset_note->labelsize(11);
        pages_tab_->end();
    }

    void build_local_pdf_tab(int left, int tabs_y, int full, int tabs_height) {
        local_pdf_tab_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Local PDF");
        local_pdf_tab_->begin();
        const int y = tabs_y + 30;
        const int body_height = tabs_height - 38;
        auto* note = new Fl_Box(left, y, full, 42,
            "qpdf inspects PDF structure and image resources. Optimize only supported JPEG images toward a maximum byte target while keeping selected pages/images protected and preserving vectors/fonts. Unsupported image types stay unchanged; whole-document rasterization is never used.");
        note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        note->labelsize(11);
        local_source_path_ = new Fl_Input(left + 4, y + 47, std::max(180, full - 360), 26, "Source PDF");
        local_source_path_->readonly(1);
        local_source_path_->textsize(10);
        choose_local_pdf_button_ = add_button(left + full - 346, y + 45, 110, "Choose PDF", Action::choose_local_pdf);
        inspect_local_pdf_button_ = add_button(left + full - 230, y + 45, 105, "Inspect", Action::inspect_local_pdf, true);
        create_local_copy_button_ = add_button(left + full - 119, y + 45, 115, "Save compact copy", Action::create_local_pdf_copy);
        create_local_copy_button_->deactivate();

        auto* target_label = new Fl_Box(left + 4, y + 80, 88, 24, "Maximum bytes");
        target_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_target_bytes_ = add_input(left + 94, y + 80, 112, "", 16);
        auto* loss_label = new Fl_Box(left + 216, y + 80, 110, 24, "Max setting proxy");
        loss_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_maximum_quality_loss_ = add_input(left + 330, y + 80, 58, "", 6);
        local_maximum_quality_loss_->value("0.40");
        local_maximum_quality_loss_->tooltip("Normalized FFmpeg qscale setting-loss proxy from 0 to 1; this does not measure perceived image quality.");
        auto* minimum_label = new Fl_Box(left + 398, y + 80, 100, 24, "Minimum pixels");
        minimum_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_minimum_pixels_ = add_input(left + 502, y + 80, 90, "", 12);
        local_minimum_pixels_->value("0");
        choose_pdfium_worker_button_ = add_button(left + full - 316, y + 77, 154,
            "Choose PDFium worker", Action::choose_pdfium_worker);
        optimize_local_pdf_button_ = add_button(left + full - 154, y + 77, 150,
            "Optimize to target…", Action::optimize_local_pdf);
        optimize_local_pdf_button_->deactivate();

        pdfium_worker_path_ = new Fl_Input(left + 4, y + 108, std::max(180, full - 8), 24, "PDFium worker");
        pdfium_worker_path_->readonly(1);
        pdfium_worker_path_->textsize(10);
        local_preview_page_ = new Fl_Choice(left + full - 250, y + 138, 104, 24, "Page");
        bind(local_preview_page_, Action::local_preview_page_selected);
        preview_selected_page_button_ = add_button(left + full - 140, y + 137, 136,
            "Compare page", Action::preview_selected_page);
        preview_selected_page_button_->deactivate();

        local_review_output_ = add_output(left, y + 138, std::max(180, full - 262), 98);
        local_review_output_->value("Choose a local PDF to inspect. No source content is changed by inspection.");
        const bool compact_quality_controls = full < 700;
        auto* quality_label = new Fl_Box(left + 4, y + 241,
            compact_quality_controls ? 118 : 198, 24,
            compact_quality_controls ? "JPEG quality" : "Quality for selected image");
        quality_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_image_quality_ = new Fl_Choice(left + (compact_quality_controls ? 124 : 202), y + 241,
            compact_quality_controls ? 132 : 152, 24);
        local_image_quality_->add("Automatic target search");
        for (int quality = 95; quality >= 20; quality -= 5) {
            local_image_quality_->add(("JPEG quality " + std::to_string(quality)).c_str());
        }
        local_image_quality_->value(0);
        local_image_quality_->tooltip("A selected JPEG setting is applied exactly to this inspected image or the operation fails. The setting proxy is not perceptual scoring.");
        const int quality_button_x = compact_quality_controls ? 264 : 362;
        const int quality_button_width = compact_quality_controls ? full - 268 : 136;
        set_local_image_quality_button_ = add_button(left + quality_button_x, y + 238, quality_button_width,
            "Apply to selected image", Action::apply_local_image_quality);
        set_local_image_quality_button_->deactivate();
        if (!compact_quality_controls) {
            auto* quality_note = new Fl_Box(left + 506, y + 239, std::max(80, full - 506), 34,
                "Proxy tracks FFmpeg qscale, not perceived quality. Explicit settings apply exactly or fail; others stay automatic.");
            quality_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
            quality_note->labelsize(10);
        }
        const int list_y = y + (compact_quality_controls ? 290 : 300);
        const int list_height = std::max(64, body_height - (compact_quality_controls ? 298 : 308));
        const int list_width = std::max(190, full * 43 / 100);
        auto* pages_label = new Fl_Box(left, list_y - 19, list_width, 18, "Pages — check those to protect");
        pages_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        pages_label->labelfont(FL_HELVETICA_BOLD);
        local_pages_ = new Fl_Check_Browser(left, list_y, list_width, list_height);
        local_pages_->textsize(10);
        local_pages_->when(FL_WHEN_CHANGED);
        bind(local_pages_, Action::facts_changed);
        const int images_x = left + list_width + 12;
        const int images_width = std::max(160, full - list_width - 12);
        auto* images_label = new Fl_Box(images_x, list_y - 19, images_width, 18, "Image resources — check to protect");
        images_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        images_label->labelfont(FL_HELVETICA_BOLD);
        local_images_ = new Fl_Check_Browser(images_x, list_y, images_width, list_height);
        local_images_->textsize(10);
        local_pdf_tab_->end();
    }

    void build_assets_tab(int left, int tabs_y, int full, int tabs_height) {
        assets_tab_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Image assets");
        assets_tab_->begin();
        const int y = tabs_y + 30;
        const int body_height = tabs_height - 38;
        auto* page_label = new Fl_Box(left, y, 44, 24, "Page");
        page_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_choice_ = new Fl_Choice(left + 46, y, 150, 24);
        bind(page_choice_, Action::page_choice_changed);
        auto* privacy_note = new Fl_Box(left + 208, y, full - 208, 28,
            "Measurements and candidate quality losses are supplied by you; no image or PDF is decoded here.");
        privacy_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy_note->labelsize(11);

        const int list_width = std::max(185, full * 28 / 100);
        asset_list_ = new Fl_Browser(left, y + 32, list_width, std::max(130, body_height - 42));
        asset_list_->textsize(10);
        asset_list_->when(FL_WHEN_CHANGED);
        bind(asset_list_, Action::asset_selected);
        add_asset_button_ = add_button(left, y + body_height - 70, 86, "Add image", Action::add_asset);
        remove_asset_button_ = add_button(left + 92, y + body_height - 70, 96, "Remove image", Action::remove_asset);

        const int form_x = left + list_width + 12;
        const int form_width = std::max(160, full - list_width - 12);
        auto* id_label = new Fl_Box(form_x, y + 33, 78, 23, "Asset ID");
        id_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        asset_id_ = add_input(form_x + 82, y + 33, 180, "", 80);
        auto* asset_bytes_label = new Fl_Box(form_x, y + 62, 110, 23, "Original image bytes");
        asset_bytes_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        asset_bytes_ = add_input(form_x + 114, y + 62, 145, "", 16);
        auto* pixels_label = new Fl_Box(form_x + 275, y + 62, 78, 23, "Pixel count");
        pixels_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        asset_pixels_ = add_input(form_x + 357, y + 62, 120, "", 12);
        asset_protected_ = new Fl_Check_Button(form_x, y + 91, form_width, 23,
                                               "Protect this image from recompression");
        asset_protected_->labelsize(11);
        bind(asset_protected_, Action::facts_changed);
        save_asset_button_ = add_button(form_x, y + 119, 128, "Save image facts", Action::save_asset, true);

        auto* candidate_caption = new Fl_Box(form_x, y + 153, form_width, 20,
            "Measured changed-image candidates (source option is supplied automatically)");
        candidate_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_caption->labelfont(FL_HELVETICA_BOLD);
        candidate_list_ = new Fl_Browser(form_x, y + 175, form_width, 90);
        candidate_list_->textsize(10);
        candidate_list_->when(FL_WHEN_CHANGED);
        bind(candidate_list_, Action::candidate_selected);
        auto* option_id_label = new Fl_Box(form_x, y + 270, 64, 23, "Option ID");
        option_id_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_id_ = add_input(form_x + 68, y + 270, 112, "", 80);
        auto* output_label = new Fl_Box(form_x + 188, y + 270, 86, 23, "Output bytes");
        output_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_bytes_ = add_input(form_x + 278, y + 270, 112, "", 16);
        auto* quality_label = new Fl_Box(form_x + 398, y + 270, 108, 23, "Measured loss 0–1");
        quality_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_loss_ = add_input(form_x + 510, y + 270, 68, "", 8);
        const int ceiling_x = form_x + 590;
        if (ceiling_x + 140 <= left + full) {
            auto* ceiling_label = new Fl_Box(ceiling_x, y + 270, 140, 23, "Maximum quality loss");
            ceiling_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            ceiling_label->labelsize(10);
            ceiling_label->tooltip("The plan's loss ceiling still applies to every candidate you measure here.");
        }
        add_candidate_button_ = add_button(form_x, y + 300, 120, "Add candidate", Action::add_candidate);
        remove_candidate_button_ = add_button(form_x + 128, y + 300, 128, "Remove candidate", Action::remove_candidate);
        add_candidate_button_->deactivate();
        remove_candidate_button_->deactivate();
        candidate_note_ = new Fl_Box(form_x + 264, y + 300, std::max(80, form_width - 264), 40,
            "Candidates above the document's loss ceiling are omitted; protected content is not changed.");
        candidate_note_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        candidate_note_->labelsize(10);
        assets_tab_->end();
    }

    void build_review_tab(int left, int tabs_y, int full, int tabs_height) {
        review_tab_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Plan review");
        review_tab_->begin();
        const int y = tabs_y + 30;
        const int body_height = tabs_height - 38;
        review_summary_ = add_output(left, y, full, std::max(86, body_height / 4));
        review_summary_->value("No plan. The planner will report estimated choices from supplied measurements; it cannot produce an exact output size.");
        review_tabs_ = new Fl_Tabs(left, y + std::max(92, body_height / 4) + 6,
                                   full, std::max(110, body_height - std::max(92, body_height / 4) - 6));
        review_tabs_->begin();
        const int inner_y = y + std::max(92, body_height / 4) + 32;
        const int inner_height = std::max(78, body_height - std::max(92, body_height / 4) - 32);
        const int list_width = std::max(185, full * 36 / 100);

        page_results_tab_ = new Fl_Group(left, inner_y, full, inner_height, "Page results");
        page_results_tab_->begin();
        page_results_ = new Fl_Browser(left, inner_y, list_width, inner_height);
        page_results_->textsize(10);
        page_results_->when(FL_WHEN_CHANGED);
        bind(page_results_, Action::page_result_selected);
        page_result_detail_ = add_output(left + list_width + 10, inner_y,
                                         std::max(150, full - list_width - 10), inner_height);
        page_result_detail_->value("Page estimates include fixed/vector/font bytes plus selected image streams. No page is rendered.");
        page_results_tab_->end();

        image_results_tab_ = new Fl_Group(left, inner_y, full, inner_height, "Image decisions");
        image_results_tab_->begin();
        image_results_ = new Fl_Browser(left, inner_y, list_width, inner_height);
        image_results_->textsize(10);
        image_results_->when(FL_WHEN_CHANGED);
        bind(image_results_, Action::image_result_selected);
        image_result_detail_ = add_output(left + list_width + 10, inner_y,
                                          std::max(150, full - list_width - 10), inner_height);
        image_result_detail_->value("Selected image option IDs are planner recommendations only; no PDF or image output is created.");
        image_results_tab_->end();
        review_tabs_->end();
        review_tab_->end();
    }

    void set_status(std::string_view text) {
        status_->copy_label(std::string(text).c_str());
        status_->redraw();
    }

    void choose_local_pdf() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local PDF to inspect");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        local_source_path_->value(chooser.filename());
        local_inspection_.reset();
        local_copy_.reset();
        local_optimization_.reset();
        local_image_quality_selections_.clear();
        page_comparison_window_.reset();
        local_preview_page_->clear();
        local_review_output_->value("Source selected. Choose Inspect to read this bounded local PDF with qpdf.");
        local_pages_->clear();
        local_images_->clear();
        set_local_controls(false);
        set_status("Local PDF selected. Inspection is read-only; protected pages are chosen after review.");
    }

    void start_local_inspection() {
        if (busy_ || local_source_path_ == nullptr || local_source_path_->value()[0] == '\0') {
            set_status("Choose a local PDF before starting inspection.");
            return;
        }
        std::error_code path_error;
        const auto source_path = std::filesystem::absolute(
            std::filesystem::u8path(local_source_path_->value()), path_error).lexically_normal();
        if (path_error) {
            set_status("The selected PDF path could not be resolved.");
            return;
        }
        local_inspection_.reset();
        local_copy_.reset();
        local_optimization_.reset();
        local_image_quality_selections_.clear();
        page_comparison_window_.reset();
        local_preview_page_->clear();
        local_pages_->clear();
        local_images_->clear();
        local_review_output_->value("Inspecting bounded page and image-resource structure with qpdf…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
            local_completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Inspecting local PDF. Cancellation is available; an active qpdf parse finishes at its next boundary.");
        try {
            worker_ = std::jthread([this, source_path, token](std::stop_token thread_stop) {
                LocalCompletion completion;
                try {
                    auto inspected = pdf::inspect_pdf_target_size_file(source_path, {}, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&inspected)) {
                        completion.error = *failure;
                    } else {
                        completion.inspection = std::get<pdf::PdfTargetQpdfInspection>(std::move(inspected));
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Local PDF inspection stopped after a processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Local PDF inspection stopped after a processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.inspection.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Local PDF inspection was cancelled; no partial review is shown.");
                }
                std::lock_guard lock(completion_mutex_);
                local_completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            local_review_output_->value("The local qpdf inspection worker could not be started.");
            set_status("The local inspection worker could not be started.");
        }
    }

    void start_local_copy() {
        if (busy_ || !local_inspection_.has_value() || !local_inspection_->copy_writer_supported) {
            set_status("Inspect a supported PDF before creating a compacted copy.");
            return;
        }
        std::vector<std::size_t> protected_pages;
        for (std::size_t page = 0U; page < local_inspection_->pages.size(); ++page) {
            const auto row = static_cast<int>(page + 1U);
            if (local_pages_->checked(row) != 0) protected_pages.push_back(page + 1U);
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Save a new compacted PDF copy");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        const std::filesystem::path source_path(local_inspection_->source_path);
        const auto output_path = std::filesystem::u8path(chooser.filename());
        local_review_output_->value("Building a bounded qpdf candidate. All reachable image, page-content, font, and other streams must pass byte-preservation checks before a new file can be saved…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
            local_completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Creating and independently reopening a lossless compacted candidate. Existing output paths are protected.");
        try {
            worker_ = std::jthread([this, source_path, output_path,
                                    protected_pages = std::move(protected_pages), token](std::stop_token thread_stop) {
                LocalCompletion completion;
                completion.is_copy_operation = true;
                try {
                    auto copied = pdf::create_pdf_target_size_compact_copy(
                        source_path, output_path, protected_pages, {}, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&copied)) {
                        completion.error = *failure;
                    } else {
                        completion.copy = std::get<pdf::PdfTargetQpdfCopyResult>(std::move(copied));
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The compact-copy operation stopped after a processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The compact-copy operation stopped after a processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.copy.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "The compact-copy operation was cancelled; no partial candidate is reported.");
                }
                std::lock_guard lock(completion_mutex_);
                local_completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            local_review_output_->value("The compact-copy worker could not be started.");
            set_status("The compact-copy worker could not be started.");
        }
    }

    void choose_pdfium_worker() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose the separately installed PDFium worker");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
#ifdef _WIN32
        chooser.filter("PDFium worker executable\t*.exe\nAll files\t*");
#else
        chooser.filter("Executable files\t*\nAll files\t*");
#endif
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        pdfium_worker_path_->value(chooser.filename());
        set_local_controls(false);
        set_status("PDFium worker selected. Page previews run through the separate local worker.");
    }

    [[nodiscard]] std::string local_image_row_label(std::size_t index) const {
        if (!local_inspection_.has_value() || index >= local_inspection_->images.size()) return {};
        const auto& image = local_inspection_->images[index];
        std::ostringstream label;
        label << "Object " << image.object_id << "  " << image.width << "×" << image.height
              << "  " << image.encoded_bytes << " B  " << image.color_space << "  " << image.filter
              << (image.recompression_supported ? "  [JPEG eligible]" : "  [unchanged by optimizer]")
              << "  page(s) ";
        for (std::size_t page_index = 0U; page_index < image.page_numbers.size(); ++page_index) {
            if (page_index != 0U) label << ",";
            label << image.page_numbers[page_index];
        }
        if (image.shared_across_pages) label << "  [shared]";
        const auto selection = std::find_if(local_image_quality_selections_.begin(),
            local_image_quality_selections_.end(), [&](const auto& candidate) {
                return candidate.image_object_id == image.object_id;
            });
        if (selection != local_image_quality_selections_.end())
            label << "  [user-selected JPEG quality " << selection->jpeg_quality << "]";
        return label.str();
    }

    void refresh_local_image_labels() {
        if (!local_inspection_.has_value()) return;
        std::vector<int> checked(local_inspection_->images.size(), 0);
        for (std::size_t index = 0U; index < checked.size(); ++index)
            checked[index] = local_images_->checked(static_cast<int>(index + 1U));
        local_images_->clear();
        for (std::size_t index = 0U; index < local_inspection_->images.size(); ++index)
            local_images_->add(local_image_row_label(index).c_str(), checked[index]);
    }

    void update_local_quality_choice() {
        if (local_image_quality_ == nullptr) return;
        local_image_quality_->value(0);
        if (!local_inspection_.has_value() || local_images_ == nullptr || local_images_->value() <= 0) return;
        const auto image_index = static_cast<std::size_t>(local_images_->value() - 1);
        if (image_index >= local_inspection_->images.size()) return;
        const auto& object_id = local_inspection_->images[image_index].object_id;
        const auto selection = std::find_if(local_image_quality_selections_.begin(),
            local_image_quality_selections_.end(), [&](const auto& candidate) {
                return candidate.image_object_id == object_id;
            });
        if (selection == local_image_quality_selections_.end() || selection->jpeg_quality < 20U ||
            selection->jpeg_quality > 95U || (95U - selection->jpeg_quality) % 5U != 0U) return;
        local_image_quality_->value(static_cast<int>((95U - selection->jpeg_quality) / 5U + 1U));
    }

    void apply_local_image_quality() {
        if (busy_ || !local_inspection_.has_value() || local_images_ == nullptr ||
            local_images_->value() <= 0 || local_image_quality_ == nullptr) {
            set_status("Inspect a PDF and select an image row before choosing a JPEG setting.");
            return;
        }
        const auto row = local_images_->value();
        const auto image_index = static_cast<std::size_t>(row - 1);
        if (image_index >= local_inspection_->images.size()) {
            set_status("The selected image is not part of the current inspection.");
            return;
        }
        const auto& image = local_inspection_->images[image_index];
        if (!image.recompression_supported) {
            set_status("This image is outside the supported JPEG candidate scope.");
            return;
        }
        if (local_images_->checked(row) != 0 || std::any_of(
                image.page_numbers.begin(), image.page_numbers.end(), [&](std::size_t page_number) {
                    return page_number > 0U && local_pages_->checked(static_cast<int>(page_number)) != 0;
                })) {
            set_status("A protected image or an image on a protected page cannot receive a quality choice.");
            return;
        }
        std::size_t minimum_pixels{};
        if (!parse_size(*local_minimum_pixels_, 0U,
                        pdf::kPdfTargetOptimizerQpdfMaximumDecodedPixels, minimum_pixels)) {
            set_status("Minimum pixels must be from 0 through 64000000 before setting an image quality.");
            return;
        }
        if (minimum_pixels != 0U && image.pixel_count < minimum_pixels) {
            set_status("This image is protected by the current minimum-pixel setting.");
            return;
        }
        if (local_image_quality_->value() == 0) {
            local_image_quality_selections_.erase(std::remove_if(
                local_image_quality_selections_.begin(), local_image_quality_selections_.end(),
                [&](const auto& selection) { return selection.image_object_id == image.object_id; }),
                local_image_quality_selections_.end());
            refresh_local_image_labels();
            set_status("This image is back under the automatic target search.");
            return;
        }
        const unsigned quality = 95U - static_cast<unsigned>(local_image_quality_->value() - 1) * 5U;
        double maximum_loss{};
        if (!parse_quality_loss(*local_maximum_quality_loss_, maximum_loss)) {
            set_status("Maximum codec-setting proxy must be a number from 0 through 1.");
            return;
        }
        const double loss_proxy = pdf::pdf_target_jpeg_quality_setting_loss_proxy(quality);
        if (loss_proxy > maximum_loss) {
            set_status("This JPEG setting exceeds the current codec-setting proxy ceiling. Raise the ceiling or choose a higher quality.");
            return;
        }
        const auto found = std::find_if(local_image_quality_selections_.begin(),
            local_image_quality_selections_.end(), [&](const auto& selection) {
                return selection.image_object_id == image.object_id;
            });
        const pdf::PdfTargetQpdfImageQualitySelection selection{image.object_id, quality};
        if (found == local_image_quality_selections_.end()) local_image_quality_selections_.push_back(selection);
        else *found = selection;
        refresh_local_image_labels();
        std::ostringstream message;
        message << "JPEG quality " << quality << " selected for object " << image.object_id
                << "; setting-loss proxy " << std::fixed << std::setprecision(3) << loss_proxy
                << ". The optimizer will apply this setting exactly or stop without substituting another one.";
        set_status(message.str());
    }

    [[nodiscard]] bool remove_invalid_local_quality_selections() {
        if (!local_inspection_.has_value()) return false;
        std::size_t minimum_pixels{};
        const bool have_minimum = parse_size(*local_minimum_pixels_, 0U,
            pdf::kPdfTargetOptimizerQpdfMaximumDecodedPixels, minimum_pixels);
        double maximum_loss{};
        const bool have_maximum_loss = parse_quality_loss(*local_maximum_quality_loss_, maximum_loss);
        const auto old_size = local_image_quality_selections_.size();
        local_image_quality_selections_.erase(std::remove_if(
            local_image_quality_selections_.begin(), local_image_quality_selections_.end(),
            [&](const auto& selection) {
                const auto image = std::find_if(local_inspection_->images.begin(), local_inspection_->images.end(),
                    [&](const auto& item) { return item.object_id == selection.image_object_id; });
                if (image == local_inspection_->images.end()) return true;
                const auto image_index = static_cast<std::size_t>(std::distance(local_inspection_->images.begin(), image));
                if (local_images_->checked(static_cast<int>(image_index + 1U)) != 0 ||
                    (have_minimum && minimum_pixels != 0U && image->pixel_count < minimum_pixels) ||
                    (have_maximum_loss && pdf::pdf_target_jpeg_quality_setting_loss_proxy(selection.jpeg_quality) >
                                              maximum_loss)) return true;
                return std::any_of(image->page_numbers.begin(), image->page_numbers.end(), [&](std::size_t page_number) {
                    return page_number > 0U && local_pages_->checked(static_cast<int>(page_number)) != 0;
                });
            }), local_image_quality_selections_.end());
        if (local_image_quality_selections_.size() == old_size) return false;
        refresh_local_image_labels();
        return true;
    }

    void start_local_optimization() {
        if (busy_ || !local_inspection_.has_value() || !local_inspection_->copy_writer_supported) {
            set_status("Inspect an eligible local PDF before optimizing it.");
            return;
        }
        pdf::PdfTargetQpdfOptimizationOptions options;
        if (!parse_size(*local_target_bytes_, 1U, pdf::kPdfTargetOptimizerQpdfMaximumOutputBytes,
                        options.target_bytes)) {
            set_status("Maximum output bytes must be from 1 through 134217728.");
            return;
        }
        if (!parse_quality_loss(*local_maximum_quality_loss_, options.maximum_normalized_quality_loss)) {
            set_status("Maximum setting-loss proxy must be a number from 0 through 1.");
            return;
        }
        if (!parse_size(*local_minimum_pixels_, 0U,
                        pdf::kPdfTargetOptimizerQpdfMaximumDecodedPixels, options.minimum_image_pixels)) {
            set_status("Minimum image pixels must be from 0 through 64000000.");
            return;
        }
        options.expected_source_sha256 = local_inspection_->source_sha256;
        for (std::size_t index = 0U; index < local_inspection_->pages.size(); ++index) {
            if (local_pages_->checked(static_cast<int>(index + 1U)) != 0)
                options.protected_page_numbers.push_back(index + 1U);
        }
        for (std::size_t index = 0U; index < local_inspection_->images.size(); ++index) {
            if (local_images_->checked(static_cast<int>(index + 1U)) != 0)
                options.protected_image_object_ids.push_back(local_inspection_->images[index].object_id);
        }
        options.image_quality_selections = local_image_quality_selections_;

        Fl_Native_File_Chooser chooser;
        chooser.title("Save a new verified optimized PDF copy");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;

        const auto source_path = local_inspection_->source_path;
        const auto output_path = std::filesystem::u8path(chooser.filename());
        local_optimization_.reset();
        page_comparison_window_.reset();
        local_preview_page_->clear();
        local_review_output_->value("Encoding bounded JPEG candidates and measuring complete qpdf outputs. A new PDF is saved only after independent reopen, preservation checks, and exact output-byte read-back…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
            local_completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Searching a bounded set of measured JPEG candidates. The target is a maximum file size.");
        try {
            worker_ = std::jthread([this, source_path, output_path, options = std::move(options), token]
                                   (std::stop_token thread_stop) mutable {
                LocalCompletion completion;
                completion.is_optimization_operation = true;
                try {
                    auto optimized = pdf::optimize_pdf_target_size_file(
                        source_path, output_path, options, {}, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&optimized)) {
                        completion.error = *failure;
                    } else {
                        completion.optimization = std::get<pdf::PdfTargetQpdfOptimizationResult>(
                            std::move(optimized));
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The target-size optimization stopped after a processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The target-size optimization stopped after a processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.optimization.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Target-size optimization was cancelled; no partial result is reported.");
                }
                std::lock_guard lock(completion_mutex_);
                local_completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            local_review_output_->value("The target-size optimization worker could not be started.");
            set_status("The optimization worker could not be started.");
        }
    }

    void start_page_preview() {
        if (busy_ || !local_optimization_.has_value() ||
            !local_optimization_->target_met || !local_optimization_->output_created ||
            local_preview_page_ == nullptr || local_preview_page_->value() < 0) {
            set_status("Create a verified output and choose one of its affected pages before previewing.");
            return;
        }
        const auto& affected = local_optimization_->affected_page_numbers;
        const auto affected_index = static_cast<std::size_t>(local_preview_page_->value());
        if (affected_index >= affected.size()) {
            set_status("Choose a valid affected page before previewing.");
            return;
        }
        const auto selected_page = affected[affected_index];
        if (pdfium_worker_path_ == nullptr || pdfium_worker_path_->value()[0] == '\0') {
            set_status("Choose the separately installed PDFium worker before rendering a page preview.");
            return;
        }
        const auto source_path = local_optimization_->source_path;
        const auto output_path = local_optimization_->output_path;
        std::error_code worker_path_error;
        const auto worker_path = std::filesystem::absolute(
            std::filesystem::u8path(pdfium_worker_path_->value()), worker_path_error).lexically_normal();
        if (worker_path_error) {
            set_status("The selected PDFium worker path could not be resolved.");
            return;
        }
        const auto source_bytes = local_optimization_->source_pdf_bytes;
        const auto output_bytes = local_optimization_->exact_output_pdf_bytes.value_or(0U);
        const auto expected_source_sha256 = local_optimization_->source_sha256;
        const auto expected_output_sha256 = local_optimization_->output_sha256;
        const auto page_number = selected_page;
        page_comparison_window_.reset();
        local_review_output_->value("Rendering the selected affected page from both PDFs with the separate PDFium worker…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
            local_completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Rendering a bounded before-and-after page comparison.");
        try {
            worker_ = std::jthread([this, source_path, output_path, worker_path, source_bytes,
                                    output_bytes, expected_source_sha256, expected_output_sha256,
                                    page_number, token](std::stop_token thread_stop) {
                LocalCompletion completion;
                completion.is_preview_operation = true;
                try {
                    const auto cache = platform::ensure_user_application_directory(
                        platform::ApplicationDirectoryKind::cache);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&cache)) {
                        completion.error = *failure;
                    } else {
                        auto created = platform::PrivateTemporaryWorkspace::create(
                            std::get<std::filesystem::path>(cache));
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&created)) {
                            completion.error = *failure;
                        } else {
                            auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(created));
                            auto before_artifact = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                            auto after_artifact = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                            if (const auto* failure = std::get_if<nudglet::OperationError>(&before_artifact)) {
                                completion.error = *failure;
                            } else if (const auto* failure = std::get_if<nudglet::OperationError>(&after_artifact)) {
                                completion.error = *failure;
                            } else {
                                workers::PdfiumWorkerClientOptions worker_options;
                                worker_options.executable = worker_path;
                                worker_options.maximum_render_pixels = 4U * 1024U * 1024U;
                                workers::PdfiumWorkerClient pdfium(std::move(worker_options));
                                const auto source_check = pdf::inspect_pdf_target_size_file(source_path, {}, token);
                                if (const auto* failure = std::get_if<nudglet::OperationError>(&source_check)) {
                                    completion.error = *failure;
                                } else {
                                    const auto& source_report = std::get<pdf::PdfTargetQpdfInspection>(source_check);
                                    if (source_report.source_sha256 != expected_source_sha256 ||
                                        source_report.source_pdf_bytes != source_bytes) {
                                        completion.error = make_error(nudglet::OperationErrorCode::io_error,
                                            "The source PDF changed after optimization; preview was not rendered.");
                                    }
                                }
                                if (!completion.error) {
                                    const auto output_check = pdf::inspect_pdf_target_size_file(output_path, {}, token);
                                    if (const auto* failure = std::get_if<nudglet::OperationError>(&output_check)) {
                                        completion.error = *failure;
                                    } else {
                                        const auto& output_report = std::get<pdf::PdfTargetQpdfInspection>(output_check);
                                        if (output_report.source_sha256 != expected_output_sha256 ||
                                            output_report.source_pdf_bytes != output_bytes) {
                                            completion.error = make_error(nudglet::OperationErrorCode::io_error,
                                                "The optimized PDF changed after verification; preview was not rendered.");
                                        }
                                    }
                                }
                                if (!completion.error) {
                                const auto page_index = static_cast<std::uint32_t>(page_number - 1U);
                                const auto before = pdfium.render_page_rgb24(
                                    source_path, page_index, 96U,
                                    std::get<std::filesystem::path>(before_artifact),
                                    "keep-sharp-before-" + std::to_string(page_number), token);
                                if (const auto* failure = std::get_if<nudglet::OperationError>(&before)) {
                                    completion.error = *failure;
                                } else {
                                    const auto after = pdfium.render_page_rgb24(
                                        output_path, page_index, 96U,
                                        std::get<std::filesystem::path>(after_artifact),
                                        "keep-sharp-after-" + std::to_string(page_number), token);
                                    if (const auto* failure = std::get_if<nudglet::OperationError>(&after)) {
                                        completion.error = *failure;
                                    } else {
                                        const auto& before_page = std::get<workers::PdfiumRenderedPage>(before);
                                        const auto& after_page = std::get<workers::PdfiumRenderedPage>(after);
                                        if (before_page.page_index != page_index || after_page.page_index != page_index ||
                                            before_page.page_count != after_page.page_count ||
                                            page_number > before_page.page_count ||
                                            before_page.width_pixels != after_page.width_pixels ||
                                            before_page.height_pixels != after_page.height_pixels) {
                                            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                                "PDFium page metadata did not match the verified PDFs for comparison.");
                                        } else {
                                            auto before_pixels = tightly_packed_rgb24(before_page);
                                            auto after_pixels = tightly_packed_rgb24(after_page);
                                            if (const auto* failure = std::get_if<nudglet::OperationError>(&before_pixels)) {
                                                completion.error = *failure;
                                            } else if (const auto* failure = std::get_if<nudglet::OperationError>(&after_pixels)) {
                                                completion.error = *failure;
                                            } else {
                                                auto before_rgb = std::get<std::vector<std::uint8_t>>(std::move(before_pixels));
                                                auto after_rgb = std::get<std::vector<std::uint8_t>>(std::move(after_pixels));
                                                std::size_t changed_pixels = 0U;
                                                std::uint64_t absolute_difference = 0U;
                                                const auto pixel_count = static_cast<std::size_t>(before_page.width_pixels) *
                                                                         before_page.height_pixels;
                                                for (std::size_t pixel = 0U; pixel < pixel_count; ++pixel) {
                                                    bool changed = false;
                                                    for (std::size_t channel = 0U; channel < 3U; ++channel) {
                                                        const auto offset = pixel * 3U + channel;
                                                        const int difference = std::abs(static_cast<int>(before_rgb[offset]) -
                                                                                        static_cast<int>(after_rgb[offset]));
                                                        absolute_difference += static_cast<std::uint64_t>(difference);
                                                        changed = changed || difference > 8;
                                                    }
                                                    if (changed) ++changed_pixels;
                                                }
                                                PagePreviewComparison comparison;
                                                comparison.page_number = page_number;
                                                comparison.width_pixels = before_page.width_pixels;
                                                comparison.height_pixels = before_page.height_pixels;
                                                comparison.mean_absolute_channel_difference =
                                                    static_cast<double>(absolute_difference) /
                                                    static_cast<double>(before_rgb.size());
                                                comparison.changed_pixel_percent = pixel_count == 0U ? 0.0 :
                                                    100.0 * static_cast<double>(changed_pixels) /
                                                    static_cast<double>(pixel_count);
                                                comparison.before_rgb24 = std::move(before_rgb);
                                                comparison.after_rgb24 = std::move(after_rgb);
                                                completion.preview = std::move(comparison);
                                            }
                                        }
                                    }
                                }
                                }
                            }
                            const auto cleanup = workspace.cleanup();
                            if (const auto* failure = std::get_if<nudglet::OperationError>(&cleanup)) {
                                completion.preview.reset();
                                completion.error = *failure;
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.preview.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The page comparison stopped after a processing error.");
                } catch (...) {
                    completion.preview.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The page comparison stopped after a processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.preview.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Page comparison was cancelled; no partial preview is shown.");
                }
                std::lock_guard lock(completion_mutex_);
                local_completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            local_review_output_->value("The page comparison worker could not be started.");
            set_status("The page comparison worker could not be started.");
        }
    }

    void set_local_controls(bool busy) {
        if (choose_local_pdf_button_ != nullptr) set_active(choose_local_pdf_button_, (busy ? 0 : 1) != 0);
        if (inspect_local_pdf_button_ != nullptr) {
            const bool has_source = local_source_path_ != nullptr && local_source_path_->value()[0] != '\0';
            set_active(inspect_local_pdf_button_, (!busy && has_source ? 1 : 0) != 0);
        }
        if (create_local_copy_button_ != nullptr) {
            const bool supported = local_inspection_.has_value() && local_inspection_->copy_writer_supported;
            set_active(create_local_copy_button_, (!busy && supported ? 1 : 0) != 0);
        }
        if (choose_pdfium_worker_button_ != nullptr) set_active(choose_pdfium_worker_button_, (busy ? 0 : 1) != 0);
        if (local_target_bytes_ != nullptr) set_active(local_target_bytes_, (busy ? 0 : 1) != 0);
        if (local_maximum_quality_loss_ != nullptr) set_active(local_maximum_quality_loss_, (busy ? 0 : 1) != 0);
        if (local_minimum_pixels_ != nullptr) set_active(local_minimum_pixels_, (busy ? 0 : 1) != 0);
        if (optimize_local_pdf_button_ != nullptr) {
            const bool supported = local_inspection_.has_value() && local_inspection_->copy_writer_supported;
            set_active(optimize_local_pdf_button_, (!busy && supported ? 1 : 0) != 0);
        }
        if (preview_selected_page_button_ != nullptr) {
            const bool has_worker = pdfium_worker_path_ != nullptr && pdfium_worker_path_->value()[0] != '\0';
            const bool has_output = local_optimization_.has_value() && local_optimization_->target_met &&
                                    local_optimization_->output_created;
            bool selected_affected = false;
            if (has_output && local_preview_page_ != nullptr && local_preview_page_->value() >= 0)
                selected_affected = static_cast<std::size_t>(local_preview_page_->value()) <
                                    local_optimization_->affected_page_numbers.size();
            set_active(preview_selected_page_button_, (!busy && has_worker && selected_affected ? 1 : 0) != 0);
        }
        if (local_preview_page_ != nullptr) set_active(local_preview_page_, (busy ? 0 : 1) != 0);
        if (local_pages_ != nullptr) set_active(local_pages_, (busy ? 0 : 1) != 0);
        if (local_images_ != nullptr) set_active(local_images_, (busy ? 0 : 1) != 0);
        if (local_image_quality_ != nullptr) set_active(local_image_quality_, (busy ? 0 : 1) != 0);
        if (set_local_image_quality_button_ != nullptr) {
            const bool has_selection = local_inspection_.has_value() && local_images_ != nullptr &&
                                       local_images_->value() > 0;
            set_active(set_local_image_quality_button_, (!busy && has_selection ? 1 : 0) != 0);
        }
        update_local_quality_choice();
    }

    void display_local_inspection(const pdf::PdfTargetQpdfInspection& inspection) {
        local_pages_->clear();
        local_images_->clear();
        for (const auto& page : inspection.pages) {
            std::ostringstream label;
            label << "Page " << page.page_number << "  "
                  << page.media_box[2] - page.media_box[0] << " × "
                  << page.media_box[3] - page.media_box[1] << " pt"
                  << "  rotation " << page.rotation_degrees << "°"
                  << "  " << page.image_object_ids.size() << " image resource(s)";
            if (page.contains_form_xobjects) label << "  [form resources]";
            local_pages_->add(label.str().c_str());
        }
        for (std::size_t index = 0U; index < inspection.images.size(); ++index)
            local_images_->add(local_image_row_label(index).c_str());
        std::ostringstream summary;
        summary << "qpdf local PDF inspection\n"
                << "Source size: " << inspection.source_pdf_bytes << " bytes\n"
                << "Pages: " << inspection.pages.size() << "  |  Image resources: " << inspection.images.size()
                << "  |  Reachable streams: " << inspection.reachable_stream_count
                << "  |  Objects: " << inspection.object_count
                << "\nqpdf warnings: " << (inspection.qpdf_warnings_free ? "none" : "reported")
                << "\nSafe compact-copy operation: " << (inspection.copy_writer_supported ? "available" : "unavailable")
                << "\n\nCheck page rows or image rows to protect them from recompression. Select an image row and apply an exact JPEG quality setting when you want to choose its candidate manually; that choice is used exactly or the operation fails. Unselected eligible images remain under the target search. Only eligible simple JPEG streams are candidates. All vector, font, page-content, and other noncandidate streams must remain byte-identical. The destination is created only when a complete candidate fits the target and passes independent verification.\n\nLimits:";
        for (const auto& limitation : inspection.limitations) summary << "\n• " << limitation;
        local_review_output_->value(summary.str().c_str());
        set_local_controls(false);
        local_pdf_tab_->redraw();
    }

    void display_local_copy(const pdf::PdfTargetQpdfCopyResult& result) {
        std::ostringstream summary;
        summary << "Verified new compacted PDF copy\n"
                << "Saved to: " << result.output_path.string()
                << "\nSource: " << result.source_pdf_bytes << " bytes"
                << "  |  Copy: " << result.exact_output_pdf_bytes << " bytes"
                << "  |  Saved: " << result.bytes_saved << " bytes"
                << "\nSource preserved: " << (result.source_unchanged ? "yes" : "no")
                << "  |  Output read-back: " << (result.output_readback_matches ? "exact" : "mismatch")
                << "  |  qpdf reopen: " << (result.qpdf_reopen_verified ? "passed" : "failed")
                << "\nPage geometry: " << (result.page_geometry_preserved ? "preserved" : "not confirmed")
                << "  |  Image resources: " << (result.image_resources_preserved ? "preserved" : "not confirmed")
                << "  |  Reachable stream bytes: " << (result.all_reachable_streams_preserved ? "identical" : "not confirmed")
                << "\nProtected pages: " << result.protected_page_count
                << "  |  qpdf objects packed: " << result.packed_object_count
                << "\nOutput SHA-256: " << result.output_sha256
                << "\n\nThis operation packs PDF dictionaries and reuses streams. It does not recompress image samples, render pages, or claim a visual before-and-after comparison.";
        for (const auto& limitation : result.limitations) summary << "\n• " << limitation;
        local_review_output_->value(summary.str().c_str());
        set_status("A smaller new PDF copy was saved and matched to the independently reopened candidate; the source digest is unchanged.");
        set_local_controls(false);
    }

    void display_local_optimization(const pdf::PdfTargetQpdfOptimizationResult& result) {
        local_preview_page_->clear();
        if (result.target_met && result.output_created) {
            for (const auto page_number : result.affected_page_numbers)
                local_preview_page_->add(("Page " + std::to_string(page_number)).c_str());
            if (!result.affected_page_numbers.empty()) local_preview_page_->value(0);
        }
        std::ostringstream summary;
        summary << (result.target_met && result.output_created
                        ? "Verified image-optimized PDF copy"
                        : "Target could not be met within the bounded candidate search")
                << "\nSource: " << result.source_pdf_bytes << " bytes"
                << "  |  Maximum target: " << result.target_bytes << " bytes";
        if (result.exact_output_pdf_bytes.has_value())
            summary << "  |  Exact output: " << *result.exact_output_pdf_bytes << " bytes";
        if (result.bytes_saved.has_value()) summary << "  |  Saved: " << *result.bytes_saved << " bytes";
        summary << "\nOutput created: " << (result.output_created ? "yes" : "no")
                << "  |  Target met: " << (result.target_met ? "yes (at or below the requested maximum)" : "no")
                << "  |  Exact byte read-back: " << (result.exact_target_size_verified ? "verified" : "not verified")
                << "\nSource preserved: " << (result.source_unchanged ? "yes" : "no")
                << "  |  Independent qpdf reopen: " << (result.qpdf_reopen_verified ? "passed" : "not confirmed")
                << "  |  Output read-back: " << (result.output_readback_matches ? "exact" : "not confirmed")
                << "\nPage geometry: " << (result.page_geometry_preserved ? "preserved" : "not confirmed")
                << "  |  Protected pages/images: "
                << (result.protected_pages_preserved && result.protected_images_preserved ? "preserved" : "not confirmed")
                << "  |  Vector/font streams: "
                << (result.vector_content_preserved && result.font_content_preserved ? "preserved" : "not confirmed")
                << "  |  Other noncandidate streams: "
                << (result.all_non_candidate_streams_preserved ? "byte-identical" : "not confirmed")
                << "\nProtected pages: " << result.protected_page_count
                << "  |  Protected images: " << result.protected_image_count
                << "  |  Recompressed images: " << result.image_changes.size()
                << "  |  Affected pages: ";
        if (result.affected_page_numbers.empty()) summary << "none";
        for (std::size_t index = 0U; index < result.affected_page_numbers.size(); ++index) {
            if (index != 0U) summary << ", ";
            summary << result.affected_page_numbers[index];
        }
        if (result.output_created) summary << "\nSaved to: " << result.output_path.string();
        else summary << "\nNo output file was created; the existing destination was left untouched.";
        summary << "\n\nSupported candidate encoding is limited to bounded 8-bit DeviceRGB JPEG image resources. The setting-loss proxy is (integer FFmpeg qscale − 2) / 29: requested JPEG quality 20 maps to 1 and 95 maps to 0, with intermediate values quantized to integer qscale. This describes the encoder setting only; it is not perceptual scoring or a visual acceptability guarantee. A user-selected image quality is applied exactly. Selected page previews render source and output with PDFium only after a verified output exists.";
        if (!local_image_quality_selections_.empty()) {
            summary << "\nManual image settings:";
            for (const auto& selection : local_image_quality_selections_) {
                summary << "\n  " << selection.image_object_id << " → JPEG quality " << selection.jpeg_quality
                        << " (setting-loss proxy " << std::fixed << std::setprecision(3)
                        << pdf::pdf_target_jpeg_quality_setting_loss_proxy(selection.jpeg_quality) << ")";
            }
        }
        for (const auto& change : result.image_changes) {
            summary << "\n\nImage " << change.object_id << ": " << change.original_encoded_bytes << " → "
                    << change.output_encoded_bytes << " bytes at JPEG quality " << change.jpeg_quality
                    << " (setting-loss proxy " << std::fixed << std::setprecision(3) << change.normalized_quality_loss
                    << (change.user_selected_quality ? ", user selected), on page(s) " : ", automatic), on page(s) ");
            for (std::size_t index = 0U; index < change.page_numbers.size(); ++index) {
                if (index != 0U) summary << ", ";
                summary << change.page_numbers[index];
            }
            if (change.shared_across_pages) summary << " [shared resource]";
        }
        for (const auto& limitation : result.limitations) summary << "\n• " << limitation;
        local_review_output_->value(summary.str().c_str());
        set_status(result.target_met && result.output_created
            ? "A new PDF met the maximum byte target and passed independent reopen, preservation, and exact-size checks."
            : "No output met the requested size under the configured protection and quality bounds.");
        set_local_controls(false);
    }

    void clear_plan(std::string_view message) {
        result_.reset();
        page_results_->clear();
        image_results_->clear();
        review_summary_->value("No current plan. Save all facts and run the planner again.");
        page_result_detail_->value("No current page estimates.");
        image_result_detail_->value("No current candidate decisions.");
        set_status(message);
    }

    [[nodiscard]] bool read_document_fields(pdf::PdfTargetOptimizationInput& input) {
        if (!parse_size(*source_bytes_, 1U, pdf::kPdfTargetOptimizerMaximumBytes, input.source_pdf_bytes)) {
            set_status("Source PDF byte count must be from 1 through the planner's 1 TiB limit.");
            return false;
        }
        if (!parse_size(*target_bytes_, 1U, pdf::kPdfTargetOptimizerMaximumBytes, input.target_bytes)) {
            set_status("Maximum target must be from 1 through the planner's 1 TiB limit.");
            return false;
        }
        if (!parse_size(*shared_fixed_bytes_, 0U, pdf::kPdfTargetOptimizerMaximumBytes,
                        input.shared_fixed_bytes)) {
            set_status("Shared fixed bytes must be a non-negative whole number within the planner limit.");
            return false;
        }
        return true;
    }

    [[nodiscard]] bool read_page_fields(pdf::PdfOptimizationPageFacts& facts) {
        if (!parse_size(*page_original_bytes_, 1U, pdf::kPdfTargetOptimizerMaximumBytes, facts.original_bytes)) {
            set_status("Page original bytes must be a positive whole number.");
            return false;
        }
        if (!parse_size(*page_fixed_bytes_, 0U, pdf::kPdfTargetOptimizerMaximumBytes, facts.fixed_non_image_bytes)) {
            set_status("Fixed non-image bytes must be a non-negative whole number.");
            return false;
        }
        if (!parse_size(*page_vector_bytes_, 0U, pdf::kPdfTargetOptimizerMaximumBytes, facts.vector_content_bytes)) {
            set_status("Vector content bytes must be a non-negative whole number.");
            return false;
        }
        if (!parse_size(*page_font_bytes_, 0U, pdf::kPdfTargetOptimizerMaximumBytes, facts.font_bytes)) {
            set_status("Font bytes must be a non-negative whole number.");
            return false;
        }
        if (facts.fixed_non_image_bytes > facts.original_bytes ||
            facts.vector_content_bytes > facts.fixed_non_image_bytes ||
            facts.font_bytes > facts.fixed_non_image_bytes - facts.vector_content_bytes) {
            set_status("Fixed, vector, and font byte facts are inconsistent with the page's original bytes.");
            return false;
        }
        facts.protected_page = page_protected_->value() != 0;
        return true;
    }

    [[nodiscard]] bool save_current_page() {
        if (!current_page_.has_value()) return true;
        if (*current_page_ >= pages_.size()) return false;
        auto updated = pages_[*current_page_];
        if (!read_page_fields(updated)) return false;
        updated.page_number = *current_page_ + 1U;
        pages_[*current_page_] = std::move(updated);
        refresh_pages();
        refresh_page_choice();
        refresh_assets();
        return true;
    }

    [[nodiscard]] bool read_asset_fields(pdf::PdfImageOptimizationAsset& asset) {
        const char* raw_id = asset_id_->value();
        const std::string_view id = raw_id == nullptr ? std::string_view{} : std::string_view(raw_id);
        if (!valid_identifier(id) || id == "source") {
            set_status("Asset ID must use up to 80 letters, digits, dots, underscores, or hyphens; 'source' is reserved.");
            return false;
        }
        if (!parse_size(*asset_bytes_, 1U, pdf::kPdfTargetOptimizerMaximumBytes, asset.original_bytes)) {
            set_status("Original image bytes must be a positive whole number.");
            return false;
        }
        if (!parse_size(*asset_pixels_, 1U, pdf::kPdfTargetOptimizerMaximumPixelsPerAsset, asset.pixel_count)) {
            set_status("Image pixel count must be from 1 through 100 million.");
            return false;
        }
        asset.asset_id = std::string(id);
        asset.protected_image = asset_protected_->value() != 0;
        if (current_page_.has_value() && *current_page_ < pages_.size()) {
            for (std::size_t page_index = 0U; page_index < pages_.size(); ++page_index) {
                for (std::size_t asset_index = 0U; asset_index < pages_[page_index].images.size(); ++asset_index) {
                    if (page_index == *current_page_ && current_asset_.has_value() && asset_index == *current_asset_) continue;
                    if (pages_[page_index].images[asset_index].asset_id == asset.asset_id) {
                        set_status("Image asset IDs must be unique across all pages.");
                        return false;
                    }
                }
            }
        }
        return true;
    }

    [[nodiscard]] bool save_current_asset() {
        if (!editing_asset_.has_value()) return true;
        if (!current_page_.has_value() || *current_page_ >= pages_.size()) {
            set_status("Add and save a page before entering image assets.");
            return false;
        }
        auto updated = *editing_asset_;
        if (!read_asset_fields(updated)) return false;
        if (is_new_asset_) {
            pages_[*current_page_].images.push_back(std::move(updated));
            current_asset_ = pages_[*current_page_].images.size() - 1U;
            is_new_asset_ = false;
        } else if (current_asset_.has_value() && *current_asset_ < pages_[*current_page_].images.size()) {
            pages_[*current_page_].images[*current_asset_] = std::move(updated);
        } else {
            set_status("Select or add an image before saving its facts.");
            return false;
        }
        editing_asset_ = pages_[*current_page_].images[*current_asset_];
        refresh_assets();
        refresh_page_choice();
        update_candidate_controls();
        return true;
    }

    void refresh_pages() {
        page_list_->clear();
        for (std::size_t index = 0U; index < pages_.size(); ++index) {
            const auto& facts = pages_[index];
            std::ostringstream label;
            label << "Page " << index + 1U << "  "
                  << (facts.original_bytes == 0U ? "facts needed" : bytes_label(facts.original_bytes))
                  << "  " << facts.images.size() << " image(s)";
            if (facts.protected_page) label << "  [protected]";
            page_list_->add(label.str().c_str());
        }
        if (current_page_.has_value() && *current_page_ < pages_.size()) {
            page_list_->select(static_cast<int>(*current_page_ + 1U));
        }
    }

    void refresh_page_choice() {
        page_choice_->clear();
        for (std::size_t index = 0U; index < pages_.size(); ++index) {
            page_choice_->add(("Page " + std::to_string(index + 1U) +
                               (pages_[index].protected_page ? " (protected)" : "")).c_str());
        }
        page_choice_->value(current_page_.has_value() && *current_page_ < pages_.size()
                                ? static_cast<int>(*current_page_) : -1);
    }

    void refresh_assets() {
        asset_list_->clear();
        candidate_list_->clear();
        if (!current_page_.has_value() || *current_page_ >= pages_.size()) {
            update_candidate_controls();
            return;
        }
        const auto& page = pages_[*current_page_];
        for (std::size_t index = 0U; index < page.images.size(); ++index) {
            const auto& asset = page.images[index];
            std::ostringstream label;
            label << asset.asset_id << "  " << bytes_label(asset.original_bytes)
                  << "  " << asset.pixel_count << " px";
            if (asset.protected_image || page.protected_page) label << "  [protected]";
            asset_list_->add(label.str().c_str());
        }
        if (current_asset_.has_value() && *current_asset_ < page.images.size()) {
            asset_list_->select(static_cast<int>(*current_asset_ + 1U));
        }
        if (editing_asset_.has_value()) {
            for (const auto& candidate : editing_asset_->options) {
                std::ostringstream label;
                label << candidate.option_id << "  " << bytes_label(candidate.output_bytes)
                      << "  measured loss " << candidate.quality_loss;
                if (candidate.quality_loss > current_loss_ceiling_) label << "  [above current ceiling]";
                candidate_list_->add(label.str().c_str());
            }
        }
        update_candidate_controls();
    }

    void load_page(std::size_t index) {
        if (index >= pages_.size()) {
            show_no_page();
            return;
        }
        current_page_ = index;
        current_asset_.reset();
        editing_asset_.reset();
        is_new_asset_ = false;
        const auto& facts = pages_[index];
        page_original_bytes_->value(facts.original_bytes == 0U ? "" : std::to_string(facts.original_bytes).c_str());
        page_fixed_bytes_->value(facts.original_bytes == 0U ? "" : std::to_string(facts.fixed_non_image_bytes).c_str());
        page_vector_bytes_->value(facts.original_bytes == 0U ? "" : std::to_string(facts.vector_content_bytes).c_str());
        page_font_bytes_->value(facts.original_bytes == 0U ? "" : std::to_string(facts.font_bytes).c_str());
        page_protected_->value(facts.protected_page ? 1 : 0);
        refresh_pages();
        refresh_page_choice();
        refresh_assets();
        clear_plan("Page selected. Save page and image facts before planning.");
    }

    void show_no_page() {
        current_page_.reset();
        current_asset_.reset();
        editing_asset_.reset();
        is_new_asset_ = false;
        page_original_bytes_->value("");
        page_fixed_bytes_->value("");
        page_vector_bytes_->value("");
        page_font_bytes_->value("");
        page_protected_->value(0);
        asset_id_->value("");
        asset_bytes_->value("");
        asset_pixels_->value("");
        asset_protected_->value(0);
        candidate_id_->value("");
        candidate_bytes_->value("");
        candidate_loss_->value("");
        refresh_pages();
        refresh_page_choice();
        refresh_assets();
    }

    void switch_page(std::size_t target) {
        const auto old_page = current_page_;
        if (old_page.has_value() && !save_current_page()) {
            page_list_->select(static_cast<int>(*old_page + 1U));
            refresh_page_choice();
            return;
        }
        if (old_page.has_value() && !save_current_asset()) {
            page_list_->select(static_cast<int>(*old_page + 1U));
            refresh_page_choice();
            return;
        }
        load_page(target);
    }

    void add_page() {
        if (busy_) return;
        if (pages_.size() >= pdf::kPdfTargetOptimizerMaximumPages) {
            set_status("The planner supports at most 512 pages.");
            return;
        }
        if (current_page_.has_value() && (!save_current_page() || !save_current_asset())) return;
        pdf::PdfOptimizationPageFacts facts;
        facts.page_number = pages_.size() + 1U;
        pages_.push_back(std::move(facts));
        refresh_pages();
        switch_page(pages_.size() - 1U);
        tabs_->value(pages_tab_);
        clear_plan("New page added. Enter and save its measured facts.");
    }

    void remove_page() {
        if (busy_ || page_list_->value() <= 0) return;
        const auto remove_index = static_cast<std::size_t>(page_list_->value() - 1);
        if (remove_index >= pages_.size()) return;
        if (current_page_.has_value() && *current_page_ != remove_index &&
            (!save_current_page() || !save_current_asset())) return;
        pages_.erase(pages_.begin() + static_cast<std::ptrdiff_t>(remove_index));
        current_page_.reset();
        current_asset_.reset();
        editing_asset_.reset();
        if (!pages_.empty()) load_page(std::min(remove_index, pages_.size() - 1U));
        else show_no_page();
        clear_plan("Page removed. Remaining pages are renumbered in order.");
    }

    void select_asset(std::size_t index) {
        if (!current_page_.has_value() || *current_page_ >= pages_.size() ||
            index >= pages_[*current_page_].images.size()) return;
        const auto prior = current_asset_;
        if (!save_current_asset()) {
            if (prior.has_value()) asset_list_->select(static_cast<int>(*prior + 1U));
            else asset_list_->value(0);
            return;
        }
        current_asset_ = index;
        editing_asset_ = pages_[*current_page_].images[index];
        is_new_asset_ = false;
        asset_id_->value(editing_asset_->asset_id.c_str());
        asset_bytes_->value(std::to_string(editing_asset_->original_bytes).c_str());
        asset_pixels_->value(std::to_string(editing_asset_->pixel_count).c_str());
        asset_protected_->value(editing_asset_->protected_image ? 1 : 0);
        refresh_assets();
        set_status("Image selected. Candidate sizes and quality losses are user-supplied measurements.");
    }

    void add_asset() {
        if (busy_) return;
        if (!current_page_.has_value() || !save_current_page() || !save_current_asset()) {
            set_status("Select a page and save its measured facts before adding an image.");
            return;
        }
        std::size_t total_assets = 0U;
        for (const auto& page : pages_) total_assets += page.images.size();
        if (total_assets >= pdf::kPdfTargetOptimizerMaximumAssets) {
            set_status("The planner supports at most 2,048 image assets.");
            return;
        }
        current_asset_.reset();
        editing_asset_ = pdf::PdfImageOptimizationAsset{};
        editing_asset_->asset_id = "image-" + std::to_string(total_assets + 1U);
        is_new_asset_ = true;
        asset_id_->value(editing_asset_->asset_id.c_str());
        asset_bytes_->value("");
        asset_pixels_->value("");
        asset_protected_->value(0);
        refresh_assets();
        set_status("Enter the measured stream bytes and pixel count, then save the image facts.");
    }

    void remove_asset() {
        if (busy_ || !current_page_.has_value()) return;
        if (is_new_asset_) {
            current_asset_.reset();
            editing_asset_.reset();
            is_new_asset_ = false;
            asset_id_->value("");
            asset_bytes_->value("");
            asset_pixels_->value("");
            refresh_assets();
            set_status("Unsaved image entry discarded.");
            return;
        }
        if (asset_list_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(asset_list_->value() - 1);
        if (current_asset_ != index && !save_current_asset()) return;
        auto& images = pages_[*current_page_].images;
        if (index >= images.size()) return;
        images.erase(images.begin() + static_cast<std::ptrdiff_t>(index));
        current_asset_.reset();
        editing_asset_.reset();
        asset_id_->value("");
        asset_bytes_->value("");
        asset_pixels_->value("");
        asset_protected_->value(0);
        refresh_assets();
        set_status("Image asset removed from the planner facts.");
    }

    void add_candidate() {
        if (busy_ || !editing_asset_.has_value() || !save_current_page() || !save_current_asset()) return;
        if (!current_page_.has_value() || *current_page_ >= pages_.size()) return;
        auto& asset = *editing_asset_;
        if (asset.protected_image || pages_[*current_page_].protected_page) {
            set_status("Protected pages and images cannot receive recompression candidates.");
            return;
        }
        if (asset.options.size() >= kMaximumQualityCandidatesPerImage) {
            set_status("An image can have at most 15 changed candidates plus its automatic source option.");
            return;
        }
        const char* raw_id = candidate_id_->value();
        const std::string_view id = raw_id == nullptr ? std::string_view{} : std::string_view(raw_id);
        if (!valid_identifier(id) || id == "source") {
            set_status("Candidate ID must use up to 80 letters, digits, dots, underscores, or hyphens; 'source' is reserved.");
            return;
        }
        std::size_t bytes{};
        if (!parse_size(*candidate_bytes_, 1U, asset.original_bytes, bytes) || bytes >= asset.original_bytes) {
            set_status("A changed candidate must have a positive output size smaller than its original image.");
            return;
        }
        double loss{};
        if (!parse_quality_loss(*candidate_loss_, loss)) {
            set_status("Measured quality loss must be a finite number from 0 through 1.");
            return;
        }
        if (std::any_of(asset.options.begin(), asset.options.end(), [&](const auto& item) { return item.option_id == id; })) {
            set_status("Candidate IDs must be unique within the image.");
            return;
        }
        asset.options.push_back({std::string(id), bytes, loss, true});
        candidate_id_->value("");
        candidate_bytes_->value("");
        candidate_loss_->value("");
        if (!save_current_asset()) return;
        clear_plan("Measured candidate added. Replan to review the updated recommendation.");
    }

    void remove_candidate() {
        if (busy_ || !editing_asset_.has_value() || candidate_list_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(candidate_list_->value() - 1);
        if (index >= editing_asset_->options.size()) return;
        editing_asset_->options.erase(editing_asset_->options.begin() + static_cast<std::ptrdiff_t>(index));
        if (!is_new_asset_ && current_page_.has_value() && current_asset_.has_value() &&
            *current_page_ < pages_.size() && *current_asset_ < pages_[*current_page_].images.size()) {
            pages_[*current_page_].images[*current_asset_].options = editing_asset_->options;
        }
        refresh_assets();
        clear_plan("Measured candidate removed. Replan to review the updated recommendation.");
    }

    [[nodiscard]] std::optional<pdf::PdfTargetOptimizationInput> make_input() {
        pdf::PdfTargetOptimizationInput input;
        if (!read_document_fields(input)) return std::nullopt;
        std::size_t maximum_pixels{};
        if (!parse_size(*minimum_pixels_, 0U, pdf::kPdfTargetOptimizerMaximumPixelsPerAsset, maximum_pixels)) {
            set_status("Minimum image pixels must be between 0 and 100 million.");
            return std::nullopt;
        }
        double quality_ceiling{};
        if (!parse_quality_loss(*maximum_quality_loss_, quality_ceiling)) {
            set_status("Maximum image loss must be a finite number from 0 through 1.");
            return std::nullopt;
        }
        current_loss_ceiling_ = quality_ceiling;
        current_minimum_pixels_ = maximum_pixels;
        candidates_above_ceiling_ = 0U;
        if (!coverage_check_->value() || !unsupported_check_->value()) {
            set_status("Confirm complete independent measurements and fixed/protected treatment of shared or unsupported data.");
            return std::nullopt;
        }
        if (pages_.empty()) {
            set_status("Add measured facts for every page before planning.");
            return std::nullopt;
        }
        input.pages = pages_;
        std::size_t options_count = 0U;
        for (std::size_t page_index = 0U; page_index < input.pages.size(); ++page_index) {
            auto& page = input.pages[page_index];
            page.page_number = page_index + 1U;
            for (auto& asset : page.images) {
                const bool resolution_protected = maximum_pixels > 0U && asset.pixel_count < maximum_pixels;
                asset.protected_image = asset.protected_image || resolution_protected;
                std::vector<pdf::PdfImageCompressionOption> measured_options = asset.options;
                asset.options.clear();
                if (page.protected_page || asset.protected_image) continue;
                asset.options.push_back({"source", asset.original_bytes, 0.0, false});
                for (auto& option : measured_options) {
                    if (option.quality_loss <= quality_ceiling) asset.options.push_back(std::move(option));
                    else ++candidates_above_ceiling_;
                }
                options_count += asset.options.size();
                if (asset.options.size() > pdf::kPdfTargetOptimizerMaximumOptionsPerAsset ||
                    options_count > pdf::kPdfTargetOptimizerMaximumOptions) {
                    set_status("Candidate options exceed the bounded planner option limits.");
                    return std::nullopt;
                }
            }
        }
        if (input.pages.size() > pdf::kPdfTargetOptimizerMaximumPages) {
            set_status("The planner supports at most 512 pages.");
            return std::nullopt;
        }
        return input;
    }

    void start_plan() {
        if (busy_) return;
        if (!save_current_page() || !save_current_asset()) return;
        auto input = make_input();
        if (!input.has_value()) return;
        clear_plan("Planning bounded image-candidate choices…");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
            local_completion_.reset();
        }
        busy_ = true;
        set_controls(true);
        set_status("Planning from manually supplied facts. Cancel is available.");
        try {
            const double quality_ceiling = current_loss_ceiling_;
            const std::size_t minimum_pixels = current_minimum_pixels_;
            const std::size_t candidates_above_ceiling = candidates_above_ceiling_;
            worker_ = std::jthread([this, input = std::move(*input), quality_ceiling,
                                    minimum_pixels, candidates_above_ceiling, token](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    completion = plan_and_report(std::move(input), quality_ceiling,
                                                 minimum_pixels, candidates_above_ceiling, token);
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "PDF size planning stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "PDF size planning stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.result.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "PDF size planning was cancelled. No partial plan is shown.");
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            set_controls(false);
            set_status("The local planning worker could not be started.");
        }
    }

    void set_controls(bool busy) {
        set_active(plan_button_, (busy ? 0 : 1) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
        set_active(source_bytes_, (busy ? 0 : 1) != 0);
        set_active(target_bytes_, (busy ? 0 : 1) != 0);
        set_active(shared_fixed_bytes_, (busy ? 0 : 1) != 0);
        set_active(maximum_quality_loss_, (busy ? 0 : 1) != 0);
        set_active(minimum_pixels_, (busy ? 0 : 1) != 0);
        set_active(coverage_check_, (busy ? 0 : 1) != 0);
        set_active(unsupported_check_, (busy ? 0 : 1) != 0);
        set_active(page_list_, (busy ? 0 : 1) != 0);
        set_active(asset_list_, (busy ? 0 : 1) != 0);
        set_active(page_choice_, (busy ? 0 : 1) != 0);
        if (busy) tabs_->deactivate();
        else tabs_->activate();
        set_local_controls(busy);
        update_candidate_controls();
    }

    void update_candidate_controls() {
        if (busy_) return;
        if (!editing_asset_.has_value() || !current_page_.has_value() || *current_page_ >= pages_.size()) {
            add_candidate_button_->deactivate();
            remove_candidate_button_->deactivate();
            candidate_note_->copy_label("Save an image fact entry before adding candidates.");
            return;
        }
        const bool protected_content = editing_asset_->protected_image || page_protected_->value() != 0;
        const bool can_add = !protected_content && editing_asset_->options.size() < kMaximumQualityCandidatesPerImage;
        // Candidate controls are owned through the current page widget group and remain disabled for
        // protected content; the stored candidate measurements are retained for later review.
        set_active(add_candidate_button_, (can_add ? 1 : 0) != 0);
        set_active(remove_candidate_button_, (candidate_list_->value() > 0 ? 1 : 0) != 0);
        candidate_note_->copy_label(protected_content
            ? "Protected page/image: candidates are excluded and retained measurements remain unused."
            : "Candidates above the document loss ceiling are omitted; the planner uses measured options only.");
    }

    void perform(Action action) {
        switch (action) {
        case Action::plan: start_plan(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The active bounded PDF or planning stage is stopping.");
            }
            break;
        case Action::add_page: add_page(); break;
        case Action::remove_page: remove_page(); break;
        case Action::save_page:
            if (save_current_page()) { clear_plan("Page facts saved. Page byte accounting is validated during planning."); }
            break;
        case Action::page_selected:
            if (page_list_->value() > 0) switch_page(static_cast<std::size_t>(page_list_->value() - 1));
            break;
        case Action::add_asset: add_asset(); break;
        case Action::remove_asset: remove_asset(); break;
        case Action::save_asset:
            if (save_current_asset()) clear_plan("Image facts saved. Candidate evidence remains user supplied.");
            break;
        case Action::asset_selected:
            if (asset_list_->value() > 0) select_asset(static_cast<std::size_t>(asset_list_->value() - 1));
            break;
        case Action::page_choice_changed:
            if (page_choice_->value() >= 0) switch_page(static_cast<std::size_t>(page_choice_->value()));
            break;
        case Action::add_candidate: add_candidate(); break;
        case Action::remove_candidate: remove_candidate(); break;
        case Action::candidate_selected: update_candidate_controls(); break;
        case Action::page_result_selected: display_page_result(); break;
        case Action::image_result_selected: display_image_result(); break;
        case Action::choose_local_pdf: choose_local_pdf(); break;
        case Action::inspect_local_pdf: start_local_inspection(); break;
        case Action::create_local_pdf_copy: start_local_copy(); break;
        case Action::choose_pdfium_worker: choose_pdfium_worker(); break;
        case Action::apply_local_image_quality: apply_local_image_quality(); break;
        case Action::optimize_local_pdf: start_local_optimization(); break;
        case Action::preview_selected_page: start_page_preview(); break;
        case Action::local_preview_page_selected: set_local_controls(false); break;
        case Action::facts_changed:
            if (!busy_ && result_.has_value()) clear_plan("Facts or policy changed. Replan to refresh the review.");
            if (remove_invalid_local_quality_selections())
                set_status("A manual JPEG setting was cleared because a protection or codec-setting limit now applies.");
            update_candidate_controls();
            set_local_controls(false);
            break;
        }
    }

    void display_plan() {
        if (!result_) return;
        const auto& report = result_->plan;
        std::ostringstream summary;
        summary << "Plan outcome: " << pdf::to_string(report.outcome)
                << "\nSource estimate: " << report.source_pdf_bytes << " bytes"
                << "  |  Maximum target: " << report.target_bytes << " bytes"
                << "\nPlanner estimate: " << report.estimated_output_bytes << " bytes"
                << "  |  Minimum achievable estimate: " << report.minimum_achievable_bytes << " bytes"
                << "  |  Estimated savings: " << report.estimated_bytes_saved << " bytes"
                << "\nChanged image candidates: " << report.changed_image_count
                << "  |  Total measured quality cost: " << std::fixed << std::setprecision(3)
                << report.total_quality_cost
                << "\nApplied quality-loss ceiling: " << result_->quality_loss_ceiling
                << "  |  Minimum-pixel protection: " << result_->minimum_pixels
                << "  |  Candidates omitted above ceiling: " << result_->candidates_above_ceiling
                << "  |  Selection: deterministic greedy, not globally optimal"
                << "\nPlan keeps vector content: " << (report.vector_content_preserved_by_plan ? "yes" : "no")
                << "  |  Font content: " << (report.font_content_preserved_by_plan ? "yes" : "no")
                << "  |  Whole-document rasterization suggested: "
                << (report.whole_document_rasterization_suggested ? "yes" : "no")
                << "\n\nCoverage: input facts were manually supplied and arithmetic-checked. Source pages, image-resource relationships, masks, filters, color spaces, and rendered quality were not inspected here."
                << "\nWriter verification: " << pdf::to_string(result_->verification.status)
                << ". No writer evidence was supplied; exact final size, target attainment, PDF changes, compression, and preservation are unconfirmed."
                << "\nThis is a plan only. No PDF file was created, rewritten, or previewed.";
        review_summary_->value(summary.str().c_str());

        page_results_->clear();
        for (const auto& page : report.pages) {
            std::ostringstream label;
            label << "Page " << page.page_number << "  " << page.original_bytes << " → " << page.planned_bytes
                  << " bytes  " << page.changed_image_count << '/' << page.image_count << " changed image(s)";
            if (page.protected_page) label << "  [protected]";
            page_results_->add(label.str().c_str());
        }
        image_results_->clear();
        for (const auto& selection : report.image_selections) {
            std::ostringstream label;
            label << "Page " << selection.page_number << "  " << selection.asset_id << "  ";
            if (selection.protected_image) label << "protected / unchanged";
            else if (!selection.changes_content) label << "source / unchanged";
            else label << selection.option_id << "  loss " << std::fixed << std::setprecision(3)
                       << selection.quality_loss;
            label << "  " << selection.original_bytes << " → " << selection.planned_bytes << " bytes";
            image_results_->add(label.str().c_str());
        }
        if (report.pages.empty()) page_result_detail_->value("No page facts were returned.");
        else {
            page_results_->select(1);
            display_page_result();
        }
        if (report.image_selections.empty()) image_result_detail_->value("No image assets were supplied.");
        else {
            image_results_->select(1);
            display_image_result();
        }
        tabs_->value(review_tab_);
        page_->redraw();
    }

    void display_page_result() {
        if (!result_ || page_results_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(page_results_->value() - 1);
        if (index >= result_->plan.pages.size() || index >= result_->input.pages.size()) return;
        const auto& result = result_->plan.pages[index];
        const auto& facts = result_->input.pages[index];
        std::ostringstream detail;
        detail << "Page " << result.page_number << "\nOriginal: " << result.original_bytes
               << " bytes\nPlanned: " << result.planned_bytes << " bytes\nFixed non-image content: "
               << result.fixed_non_image_bytes << " bytes\nImages: " << result.image_count
               << "\nChanged images: " << result.changed_image_count
               << "\nProtected page: " << (result.protected_page ? "yes; all supplied page content remains unchanged" : "no")
               << "\nVector content entered: " << facts.vector_content_bytes << " bytes (preserved by plan)"
               << "\nFont content entered: " << facts.font_bytes << " bytes (preserved by plan)"
               << "\nPage bytes are manually entered facts; no page-level image or visual comparison is available.";
        page_result_detail_->value(detail.str().c_str());
    }

    void display_image_result() {
        if (!result_ || image_results_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(image_results_->value() - 1);
        if (index >= result_->plan.image_selections.size()) return;
        const auto& selection = result_->plan.image_selections[index];
        std::ostringstream detail;
        detail << "Page " << selection.page_number << " — asset " << selection.asset_id
               << "\nOriginal image bytes: " << selection.original_bytes
               << "\nPlanned candidate bytes: " << selection.planned_bytes
               << "\nPlanner option ID: " << (selection.option_id.empty() ? "none (protected)" : selection.option_id)
               << "\nMeasured quality loss: " << std::fixed << std::setprecision(4) << selection.quality_loss
               << "\nProtected: " << (selection.protected_image ? "yes" : "no")
               << "\nCandidate changes content: " << (selection.changes_content ? "yes" : "no")
               << "\n\nThis is a planner selection based on supplied byte and loss measurements. No image candidate is encoded and no PDF output exists.";
        if (selection.protected_image) {
            detail << "\nProtection can come from the page, the image's explicit protection flag, or the minimum-pixel policy.";
        }
        image_result_detail_->value(detail.str().c_str());
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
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

    void poll_completion() {
        std::optional<Completion> completed;
        std::optional<LocalCompletion> local_completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
            if (local_completion_) {
                local_completed = std::move(local_completion_);
                local_completion_.reset();
            }
        }
        if (!completed && !local_completed) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        set_controls(false);
        if (local_completed) {
            if (local_completed->error) {
                const auto& failure = *local_completed->error;
                local_review_output_->value(("Local PDF operation incomplete: " +
                    nudglet::to_string(failure.code) + " — " + failure.message).c_str());
                set_status(local_completed->is_copy_operation
                    ? "No verified compact copy was reported. Review the local PDF result."
                    : local_completed->is_optimization_operation
                        ? "No verified optimized output was reported. Review the local PDF result."
                        : local_completed->is_preview_operation
                            ? "The page preview could not be completed. The verified PDF output remains available."
                            : "PDF inspection incomplete. Review the local PDF result.");
                if (local_completed->is_optimization_operation) local_optimization_.reset();
                if (!local_completed->is_copy_operation && !local_completed->is_optimization_operation &&
                    !local_completed->is_preview_operation) {
                    local_inspection_.reset();
                    set_local_controls(false);
                }
                return;
            }
            if (local_completed->inspection) {
                local_inspection_ = std::move(local_completed->inspection);
                local_copy_.reset();
                local_optimization_.reset();
                page_comparison_window_.reset();
                display_local_inspection(*local_inspection_);
                set_status(local_inspection_->copy_writer_supported
                    ? "PDF inspection complete. Review images, then choose protected pages and save a new copy."
                    : "PDF inspection complete; the conservative writer is unavailable for this document.");
                return;
            }
            if (local_completed->copy) {
                local_copy_ = std::move(local_completed->copy);
                display_local_copy(*local_copy_);
                return;
            }
            if (local_completed->optimization) {
                local_optimization_ = std::move(local_completed->optimization);
                local_copy_.reset();
                display_local_optimization(*local_optimization_);
                return;
            }
            if (local_completed->preview) {
                page_comparison_window_ = std::make_unique<PageComparisonWindow>(
                    std::move(*local_completed->preview));
                page_comparison_window_->show();
                local_review_output_->value("Before and after renders are shown in a separate preview window. Pixel differences are measurements of the two rendered outputs at 96 DPI.");
                set_status("Page comparison rendered from the original PDF and verified output.");
                set_local_controls(false);
                return;
            }
            local_review_output_->value("No complete local PDF result was returned.");
            return;
        }
        if (!completed) return;
        if (completed->error) {
            review_summary_->value(("Planning incomplete: " + nudglet::to_string(completed->error->code) +
                                    " — " + completed->error->message +
                                    "\nNo PDF was opened or changed.").c_str());
            set_status("Planning incomplete. Review the message in Plan review.");
            tabs_->value(review_tab_);
            return;
        }
        if (!completed->result) {
            set_status("No complete plan was produced.");
            return;
        }
        result_ = std::move(completed->result);
        display_plan();
        set_status("Planning complete. This is an estimate only; no PDF output was written or verified.");
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* tabs_{};
    Fl_Group* pages_tab_{};
    Fl_Group* assets_tab_{};
    Fl_Group* review_tab_{};
    Fl_Tabs* review_tabs_{};
    Fl_Group* page_results_tab_{};
    Fl_Group* image_results_tab_{};
    Fl_Group* local_pdf_tab_{};
    Fl_Input* local_source_path_{};
    Fl_Input* local_target_bytes_{};
    Fl_Input* local_maximum_quality_loss_{};
    Fl_Input* local_minimum_pixels_{};
    Fl_Input* pdfium_worker_path_{};
    Fl_Choice* local_preview_page_{};
    Fl_Choice* local_image_quality_{};
    Fl_Button* choose_local_pdf_button_{};
    Fl_Button* inspect_local_pdf_button_{};
    Fl_Button* create_local_copy_button_{};
    Fl_Button* choose_pdfium_worker_button_{};
    Fl_Button* optimize_local_pdf_button_{};
    Fl_Button* preview_selected_page_button_{};
    Fl_Button* set_local_image_quality_button_{};
    Fl_Multiline_Output* local_review_output_{};
    Fl_Check_Browser* local_pages_{};
    Fl_Check_Browser* local_images_{};
    Fl_Input* source_bytes_{};
    Fl_Input* target_bytes_{};
    Fl_Input* shared_fixed_bytes_{};
    Fl_Input* maximum_quality_loss_{};
    Fl_Input* minimum_pixels_{};
    Fl_Check_Button* coverage_check_{};
    Fl_Check_Button* unsupported_check_{};
    Fl_Button* plan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* add_page_button_{};
    Fl_Button* remove_page_button_{};
    Fl_Button* save_page_button_{};
    Fl_Button* add_asset_button_{};
    Fl_Button* remove_asset_button_{};
    Fl_Button* save_asset_button_{};
    Fl_Box* status_{};
    Fl_Input* page_original_bytes_{};
    Fl_Input* page_fixed_bytes_{};
    Fl_Input* page_vector_bytes_{};
    Fl_Input* page_font_bytes_{};
    Fl_Check_Button* page_protected_{};
    Fl_Browser* page_list_{};
    Fl_Choice* page_choice_{};
    Fl_Browser* asset_list_{};
    Fl_Input* asset_id_{};
    Fl_Input* asset_bytes_{};
    Fl_Input* asset_pixels_{};
    Fl_Check_Button* asset_protected_{};
    Fl_Browser* candidate_list_{};
    Fl_Input* candidate_id_{};
    Fl_Input* candidate_bytes_{};
    Fl_Input* candidate_loss_{};
    Fl_Button* add_candidate_button_{};
    Fl_Button* remove_candidate_button_{};
    Fl_Box* candidate_note_{};
    Fl_Multiline_Output* review_summary_{};
    Fl_Browser* page_results_{};
    Fl_Multiline_Output* page_result_detail_{};
    Fl_Browser* image_results_{};
    Fl_Multiline_Output* image_result_detail_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::vector<pdf::PdfOptimizationPageFacts> pages_;
    std::optional<std::size_t> current_page_;
    std::optional<std::size_t> current_asset_;
    std::optional<pdf::PdfImageOptimizationAsset> editing_asset_;
    std::optional<PlanningResult> result_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<LocalCompletion> local_completion_;
    std::optional<pdf::PdfTargetQpdfInspection> local_inspection_;
    std::optional<pdf::PdfTargetQpdfCopyResult> local_copy_;
    std::optional<pdf::PdfTargetQpdfOptimizationResult> local_optimization_;
    std::vector<pdf::PdfTargetQpdfImageQualitySelection> local_image_quality_selections_;
    std::unique_ptr<PageComparisonWindow> page_comparison_window_;
    std::stop_source cancellation_;
    std::jthread worker_;
    double current_loss_ceiling_{1.0};
    std::size_t current_minimum_pixels_{};
    std::size_t candidates_above_ceiling_{};
    bool is_new_asset_{};
    bool busy_{};
    bool poll_scheduled_{};
};

PdfTargetSizeOptimizerWorkspace::PdfTargetSizeOptimizerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfTargetSizeOptimizerWorkspace::~PdfTargetSizeOptimizerWorkspace() = default;

} // namespace nudglet::desktop
