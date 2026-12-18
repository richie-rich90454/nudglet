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

#include "image_print_size_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/image_print_preflight.h"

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
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <locale>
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

namespace nudglet::desktop {
namespace {

namespace print = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class Action { choose_image, inspect, cancel };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Finding {
    std::string title;
    std::string detail;
};

struct Completion {
    std::optional<print::ImagePrintPreflightReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local still image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Still images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local image picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool is_windows_network_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_ordinary_local_file(const std::filesystem::path& path,
                                          std::string& error) {
    if (is_windows_network_path(path)) {
        error = "This workspace does not open Windows network locations. Choose an image on a local drive.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary image file. Links and special files are not accepted.";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_optional_positive(const Fl_Input& input,
                                            std::optional<double>& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') {
        value.reset();
        return true;
    }
    const std::string_view text(raw);
    double parsed{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                        std::chars_format::general);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        !std::isfinite(parsed) || parsed <= 0.0 ||
        parsed > print::kImagePrintPreflightMaximumDpi) return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::string number(double value) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::setprecision(7) << value;
    return output.str();
}

[[nodiscard]] std::string dimensions(std::uint64_t width, std::uint64_t height) {
    return std::to_string(width) + " × " + std::to_string(height) + " px";
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected image or measurements are outside the supported limits, or the image format is unsupported.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "The selected image could not be read because access was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "The selected image could not be read or decoded.";
    case nudglet::OperationErrorCode::cancelled:
        return "Image preflight was cancelled. No result was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected file uses an unsupported still-image format or decoder feature.";
    case nudglet::OperationErrorCode::internal_error:
        return "Image preflight stopped after an internal processing error.";
    }
    return "Image preflight did not complete.";
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 19, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class ImagePrintSizeWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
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
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_finding();
    }

    static void input_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->invalidate_report();
            self->set_status("Measurements changed. Run preflight to refresh the results.");
        }
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(120, width - 44);
        const int gap = 12;
        const int field_width = std::max(90, (full - 4 * gap) / 5);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Image Print-Size Preflight");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 20, full, 47,
            "Estimate print size and effective PPI from decoded pixels. DPI metadata is entered separately because the image decoder does not expose it. This is a read-only local check; it cannot predict resampling quality.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 77, 184, "Choose still image...", true);
        image_status_ = new Fl_Box(left + 196, y + 82, std::max(120, full - 196), 23,
                                   "No image selected. The file name and path stay hidden.");
        image_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        image_status_->labelsize(11);

        make_caption(left, y + 111, full, "Print measurements (all fields optional; enter both target dimensions together)");
        const std::array<const char*, 5U> labels{{"Metadata DPI X", "Metadata DPI Y", "Target width in", "Target height in", "Minimum PPI"}};
        std::array<Fl_Input**, 5U> fields{{&metadata_x_, &metadata_y_, &target_width_, &target_height_, &minimum_ppi_}};
        for (std::size_t index = 0U; index < labels.size(); ++index) {
            const int field_x = left + static_cast<int>(index) * (field_width + gap);
            make_caption(field_x, y + 136, field_width, labels[index]);
            *fields[index] = new Fl_Input(field_x, y + 157, field_width, 29);
            (*fields[index])->maximum_size(32);
            (*fields[index])->textsize(12);
            (*fields[index])->when(FL_WHEN_CHANGED);
            (*fields[index])->callback(input_callback, this);
        }
        metadata_x_->tooltip("Optional caller-entered horizontal DPI metadata. It is not extracted from the selected image.");
        metadata_y_->tooltip("Optional caller-entered vertical DPI metadata. It is not extracted from the selected image.");
        target_width_->tooltip("Optional intended physical print width in inches. Supply target height too.");
        target_height_->tooltip("Optional intended physical print height in inches. Supply target width too.");
        minimum_ppi_->tooltip("Optional minimum desired effective pixels per inch.");

        inspect_button_ = make_button(left, y + 198, 188, "Run preflight", true);
        cancel_button_ = make_button(left + 200, y + 198, 94, "Cancel");
        cancel_button_->deactivate();
        auto* privacy = new Fl_Box(left + 306, y + 198, std::max(100, full - 306), 34,
            "No uploads or output files. Path hidden. Animated images use frame one; POSIX network mounts cannot be detected portably.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(10);

        status_ = new Fl_Box(left, y + 236, full, 25, "Choose a still image to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);
        summary_ = new Fl_Multiline_Output(left, y + 265, full, 88,
            "The bounded decoder accepts PNG, JPEG, BMP, TIFF, and WebP still images. Pixel dimensions come from the decoded image; DPI metadata remains caller supplied.");
        summary_->readonly(true);
        summary_->textsize(11);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        make_caption(left, y + 365, full, "Preflight findings");
        const int findings_y = y + 387;
        const int footer_y = y + height - 51;
        const int findings_height = std::max(90, footer_y - findings_y - 6);
        const int browser_width = std::max(180, full / 3);
        findings_ = new Fl_Browser(left, findings_y, browser_width, findings_height);
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(11);
        findings_->callback(finding_callback, this);
        detail_ = new Fl_Multiline_Output(left + browser_width + 12, findings_y,
            std::max(100, full - browser_width - 12), findings_height,
            "Select a finding to read what it means. No image file name or path is included in results.");
        detail_->readonly(true);
        detail_->textsize(11);
        detail_->color(fl_rgb_color(248U, 249U, 250U));

        bind(choose_button_, Action::choose_image, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(cancel_button_, Action::cancel, 2U);

        page_->end();
        parent_tabs_->end();
        page_->resizable(findings_);
        page_->init_sizes();
    }

    void set_status(std::string_view text) {
        const std::string safe(text);
        status_->copy_label(safe.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            inspect_button_->deactivate();
            metadata_x_->deactivate();
            metadata_y_->deactivate();
            target_width_->deactivate();
            target_height_->deactivate();
            minimum_ppi_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            inspect_button_->activate();
            metadata_x_->activate();
            metadata_y_->activate();
            target_width_->activate();
            target_height_->activate();
            minimum_ppi_->activate();
            cancel_button_->deactivate();
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_image: choose_selected_image(); break;
        case Action::inspect: start_analysis(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The selected file remains unchanged.");
            }
            break;
        }
    }

    void choose_selected_image() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_image(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (!is_ordinary_local_file(*selected, error)) {
            set_status(error);
            return;
        }
        image_path_ = *selected;
        invalidate_report();
        image_status_->copy_label("Image selected (file name and path hidden).");
        set_status("The selected image will be read locally when preflight starts.");
    }

    void invalidate_report() {
        findings_data_.clear();
        findings_->clear();
        detail_->value("No current findings. Run preflight after choosing an image and entering any desired measurements.");
        summary_->value("The selected path is hidden. No file is modified, and no output is written.");
    }

    void start_analysis() {
        if (busy_) return;
        if (!image_path_) {
            set_status("Choose a still image first.");
            return;
        }
        std::string file_error;
        if (!is_ordinary_local_file(*image_path_, file_error)) {
            set_status(file_error);
            return;
        }

        print::ImagePrintPreflightRequest request;
        if (!parse_optional_positive(*metadata_x_, request.metadata_dpi_x) ||
            !parse_optional_positive(*metadata_y_, request.metadata_dpi_y) ||
            !parse_optional_positive(*target_width_, request.target_print_width_inches) ||
            !parse_optional_positive(*target_height_, request.target_print_height_inches) ||
            !parse_optional_positive(*minimum_ppi_, request.minimum_required_ppi)) {
            set_status("Enter blank or a finite positive number no greater than 100,000 in each measurement field.");
            return;
        }
        if (request.target_print_width_inches.has_value() != request.target_print_height_inches.has_value()) {
            set_status("Enter both target print width and height, or leave both blank.");
            return;
        }

        const auto path = *image_path_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        findings_data_.clear();
        findings_->clear();
        set_busy(true);
        summary_->value("Decoding the explicitly selected bounded local image and calculating print-size measurements. The path and pixels will not be displayed or written.");
        detail_->value("Analysis is in progress. No output file will be created.");
        set_status("Decoding the selected image locally...");
        schedule_poll();

        try {
            worker_ = std::jthread([this, path, request, token](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    auto decoded = print::decode_raster_image_file(path, {}, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) {
                        completion.error = *error;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "Image preflight was cancelled.");
                    } else {
                        const auto& raster = std::get<print::DecodedRasterImage>(decoded);
                        request.pixel_width = raster.width;
                        request.pixel_height = raster.height;
                        auto inspected = print::inspect_image_print_size(request, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected))
                            completion.error = *error;
                        else
                            completion.report = std::get<print::ImagePrintPreflightReport>(std::move(inspected));
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image preflight stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image preflight stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Image preflight was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            if (poll_scheduled_) {
                Fl::remove_timeout(poll_callback, this);
                poll_scheduled_ = false;
            }
            set_status("The local image-analysis worker could not be started.");
            summary_->value("No result was produced. The selected path is hidden and no output was written.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error) {
            const auto message = safe_error(completion->error->code);
            set_status(message);
            summary_->value("No complete report was produced. The selected path is hidden, no image bytes are shown, and no file was modified.");
            findings_data_.push_back({"Preflight did not complete", message});
            render_findings();
            return;
        }
        if (!completion->report) {
            set_status("Image preflight returned no report.");
            return;
        }
        build_findings(*completion->report);
        set_status("Image print-size preflight completed. No files were modified or written.");
        render_findings();
    }

    void build_findings(const print::ImagePrintPreflightReport& report) {
        findings_data_.clear();
        findings_data_.push_back({"Decoded pixel dimensions",
            "The selected still image decoded to " + dimensions(report.pixel_width, report.pixel_height) +
            ". Dimensions are from the decoded raster. Animated image inputs are represented by their first decoded frame."});

        if (report.metadata_dpi_x || report.metadata_dpi_y) {
            std::string detail = "These DPI values were entered by the user; the image decoder does not extract or verify metadata DPI.";
            if (report.metadata_dpi_x) {
                detail.append("\nHorizontal metadata DPI: ").append(number(*report.metadata_dpi_x));
                if (report.metadata_print_width_inches)
                    detail.append("; metadata-derived width: ").append(number(*report.metadata_print_width_inches)).append(" in");
            } else detail.append("\nHorizontal metadata DPI was not supplied.");
            if (report.metadata_dpi_y) {
                detail.append("\nVertical metadata DPI: ").append(number(*report.metadata_dpi_y));
                if (report.metadata_print_height_inches)
                    detail.append("; metadata-derived height: ").append(number(*report.metadata_print_height_inches)).append(" in");
            } else detail.append("\nVertical metadata DPI was not supplied.");
            findings_data_.push_back({"Caller-entered metadata DPI", std::move(detail)});
        } else {
            findings_data_.push_back({"Metadata DPI not supplied",
                "The decoder does not expose image DPI metadata. No metadata-derived physical size is claimed."});
        }

        if (report.effective_ppi_evaluated) {
            findings_data_.push_back({"Effective PPI at target print size",
                "Target print size: " + number(*report.target_print_width_inches) + " × " +
                number(*report.target_print_height_inches) + " in. Effective resolution is " +
                number(*report.effective_ppi_x) + " PPI horizontally and " +
                number(*report.effective_ppi_y) + " PPI vertically, calculated from pixels divided by target inches."});
        } else {
            findings_data_.push_back({"Target print size not supplied",
                "Effective PPI cannot be calculated until both target width and height are entered."});
        }

        if (report.minimum_ppi_evaluated) {
            std::string detail = "Minimum desired resolution: " + number(*report.minimum_required_ppi) + " PPI.";
            if (report.maximum_print_width_inches && report.maximum_print_height_inches) {
                detail.append("\nAt this threshold, maximum dimensions without upscaling are ")
                    .append(number(*report.maximum_print_width_inches)).append(" × ")
                    .append(number(*report.maximum_print_height_inches)).append(" in.");
            }
            if (report.required_pixel_width && report.required_pixel_height) {
                detail.append("\nRequired pixels at the requested size: ")
                    .append(dimensions(*report.required_pixel_width, *report.required_pixel_height)).append(".");
                detail.append(report.upscaling_required
                    ? "\nThe requested threshold exceeds the available pixels; upscaling would be required."
                    : "\nThe decoded pixel dimensions meet the requested threshold without upscaling.");
            } else if (!report.effective_ppi_evaluated) {
                detail.append("\nEnter a target print size to calculate required pixel dimensions and whether upscaling would be needed.");
            }
            findings_data_.push_back({"Minimum PPI and pixel sufficiency", std::move(detail)});
        } else {
            findings_data_.push_back({"Minimum PPI not supplied",
                "No quality threshold was assumed. Supply a minimum PPI to estimate required pixels and maximum physical dimensions."});
        }

        if (report.metadata_dpi_differs_from_effective_ppi) {
            findings_data_.push_back({"Metadata DPI differs from effective PPI",
                "At least one caller-entered metadata DPI value differs from the effective PPI at the requested target size. Metadata DPI and pixel-based effective PPI describe different inputs to this calculation."});
        } else if (report.effective_ppi_evaluated && (report.metadata_dpi_x || report.metadata_dpi_y)) {
            findings_data_.push_back({"Metadata and effective resolution comparison",
                "The supplied metadata DPI values do not differ materially from their corresponding effective PPI values, or a comparison axis was not supplied."});
        }

        findings_data_.push_back({"Resampling quality limitation",
            "This preflight estimates geometry and whether a requested PPI threshold would require more pixels. It does not resample pixels, assess sharpness, recover detail, or predict print quality."});

        std::string summary = "Decoded image: " + dimensions(report.pixel_width, report.pixel_height) + ".\n";
        if (report.effective_ppi_evaluated) {
            summary.append("Target: ").append(number(*report.target_print_width_inches)).append(" × ")
                .append(number(*report.target_print_height_inches)).append(" in; effective PPI: ")
                .append(number(*report.effective_ppi_x)).append(" × ").append(number(*report.effective_ppi_y)).append(".\n");
        }
        if (report.minimum_ppi_evaluated) {
            summary.append("Minimum PPI: ").append(number(*report.minimum_required_ppi)).append("; ")
                .append(report.upscaling_required ? "upscaling would be required." :
                    report.effective_ppi_evaluated ? "decoded pixels meet the requested threshold." :
                    "target dimensions are needed to assess pixel sufficiency.").append("\n");
        }
        summary.append("DPI metadata was not read from the image. Resampling quality cannot be assessed. No files were written.");
        summary_->value(summary.c_str());
    }

    void render_findings() {
        findings_->clear();
        for (const auto& finding : findings_data_) findings_->add(finding.title.c_str());
        if (findings_data_.empty()) {
            detail_->value("No findings are available. Choose a still image and run preflight.");
            return;
        }
        findings_->value(1);
        render_selected_finding();
    }

    void render_selected_finding() {
        const int selected = findings_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > findings_data_.size()) {
            detail_->value("Select a finding to view its explanation.");
            return;
        }
        const auto& text = findings_data_[static_cast<std::size_t>(selected - 1)].detail;
        detail_->value(text.c_str());
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Box* image_status_{};
    Fl_Box* status_{};
    Fl_Input* metadata_x_{};
    Fl_Input* metadata_y_{};
    Fl_Input* target_width_{};
    Fl_Input* target_height_{};
    Fl_Input* minimum_ppi_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Output* detail_{};
    std::array<ActionContext, 3U> contexts_{};
    std::optional<std::filesystem::path> image_path_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::vector<Finding> findings_data_;
    bool busy_{};
    bool poll_scheduled_{};
};

ImagePrintSizeWorkspace::ImagePrintSizeWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ImagePrintSizeWorkspace::~ImagePrintSizeWorkspace() = default;

} // namespace nudglet::desktop
