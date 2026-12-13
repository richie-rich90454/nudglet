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

#include "animated_image_integrity_workspace.h"

#include "nudglet/diagnostics/animated_image_integrity.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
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
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace animation = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kRowsPerPage = 24U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class View { findings = 0, frames = 1 };
enum class Action { choose_file, inspect, cancel, clear, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<animation::AnimatedImageIntegrityReport> report;
    std::optional<nudglet::OperationError> error;
};

struct Row {
    std::string title;
    std::string detail;
};

[[nodiscard]] std::string dimensions(std::uint32_t width, std::uint32_t height) {
    return std::to_string(width) + " × " + std::to_string(height) + " px";
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected file is outside supported limits or is not a supported animated image.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to the selected image was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "The selected image could not be read completely.";
    case nudglet::OperationErrorCode::cancelled:
        return "Animated-image inspection was cancelled. No result was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected Windows location is not a supported local drive, or the image format/decoder feature is unsupported.";
    case nudglet::OperationErrorCode::internal_error:
        return "Animated-image inspection stopped after an internal processing error.";
    }
    return "Animated-image inspection did not complete.";
}

[[nodiscard]] bool is_windows_network_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT drive_type = GetDriveTypeW(root.c_str());
    return drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE &&
           drive_type != DRIVE_CDROM && drive_type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_ordinary_local_file(const std::filesystem::path& path, std::string& error) {
    if (is_windows_network_path(path)) {
        error = "UNC, network, and unclassified Windows locations are not accepted. Choose a local drive.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary file. Symbolic links, folders, and special files are not accepted.";
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local animated image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("GIF, APNG, or animated WebP\t*.{gif,png,apng,webp,GIF,PNG,APNG,WEBP}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The local image picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string text(selected);
    if (text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an image path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 31, text);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class AnimatedImageIntegrityWorkspace::Impl final {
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

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Animated Image Integrity Doctor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 46,
            "Inspect GIF, APNG, and animated WebP structure and bounded frame-decode coverage. This read-only review never repairs or rewrites the selected image.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 70, 176, "Choose animation...", true);
        inspect_button_ = make_button(left + 188, y + 70, 148, "Inspect locally");
        cancel_button_ = make_button(left + 348, y + 70, 94, "Cancel");
        clear_button_ = make_button(left + 454, y + 70, 94, "Clear");

        image_status_ = new Fl_Box(left, y + 107, full, 23,
                                   "No image selected. The path and filename stay hidden.");
        image_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        image_status_->labelsize(11);

        summary_ = new Fl_Multiline_Output(left, y + 137, full, 92, "Inspection summary");
        summary_->readonly(1);
        summary_->textsize(11);
        summary_->wrap(Fl_Multiline_Output::WRAP_AT_BOUNDS, 0);
        summary_->value("No image bytes have been read. Select a local GIF, APNG, or animated WebP file and start inspection.");

        make_caption(left, y + 238, 110, "Review");
        view_choice_ = new Fl_Choice(left + 118, y + 233, 180, 28, "View:");
        view_choice_->add("Findings");
        view_choice_->add("Frames");
        view_choice_->value(0);
        view_choice_->callback(view_callback, this);
        previous_button_ = make_button(left + 316, y + 232, 84, "Previous");
        page_status_ = new Fl_Box(left + 410, y + 237, 170, 22, "No report");
        page_status_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        page_status_->labelsize(11);
        next_button_ = make_button(left + 590, y + 232, 78, "Next");

        rows_ = new Fl_Browser(left, y + 270, full, 130, "Findings / frames");
        rows_->type(FL_HOLD_BROWSER);
        rows_->textsize(11);
        rows_->callback(row_callback, this);

        details_ = new Fl_Multiline_Output(left, y + 407, full, std::max(48, height - 424), "Selected row details");
        details_->readonly(1);
        details_->textsize(11);
        details_->wrap(Fl_Multiline_Output::WRAP_AT_BOUNDS, 0);
        details_->value("Choose a report row to see bounded details. No source path or image pixels are displayed.");

        status_ = new Fl_Box(left, y + height - 31, full, 22, "Ready. No files have been changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_->labelsize(11);

        bind(choose_button_, Action::choose_file, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(clear_button_, Action::clear, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        set_busy(false);
        page_->end();
        parent_tabs_->end();
    }

    static void view_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->page_index_ = 0U;
        self->build_rows();
    }

    static void row_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_row();
    }

    [[nodiscard]] View selected_view() const noexcept {
        return view_choice_->value() == 1 ? View::frames : View::findings;
    }

    void set_status(std::string_view text) {
        const std::string owned(text);
        status_->copy_label(owned.c_str());
        status_->redraw();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            inspect_button_->deactivate();
            clear_button_->deactivate();
            view_choice_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            inspect_button_->activate();
            clear_button_->activate();
            view_choice_->activate();
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    void handle_action(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_file: choose_file(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The selected file remains unchanged.");
            }
            break;
        case Action::clear:
            cancellation_.request_stop();
            image_path_.reset();
            report_.reset();
            rows_data_.clear();
            page_index_ = 0U;
            rows_->clear();
            summary_->value("No image bytes have been read. Select a local GIF, APNG, or animated WebP file and start inspection.");
            details_->value("Choose a report row to see bounded details. No source path or image pixels are displayed.");
            image_status_->copy_label("No image selected. The path and filename stay hidden.");
            set_status("Report and selected path cleared from this page. The source file was not changed.");
            update_page_controls();
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            build_rows();
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count()) ++page_index_;
            build_rows();
            break;
        }
    }

    void choose_file() {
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
        report_.reset();
        rows_data_.clear();
        page_index_ = 0U;
        rows_->clear();
        summary_->value("A local image is selected. Its filename and path remain hidden until you start inspection.");
        details_->value("No report is available yet. The selected image will be read locally under the core byte, frame, and pixel limits.");
        image_status_->copy_label("Local image selected; filename and path hidden.");
        update_page_controls();
        set_status("Image selected. Inspection starts only when you choose Inspect locally.");
    }

    void inspect() {
        if (!image_path_) {
            set_status("Choose an animated image before inspecting.");
            return;
        }
        std::string path_error;
        if (!is_ordinary_local_file(*image_path_, path_error)) {
            set_status(path_error);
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
        report_.reset();
        rows_data_.clear();
        page_index_ = 0U;
        rows_->clear();
        summary_->value("Reading and inspecting the explicitly selected local image. No output file will be created.");
        details_->value("Inspection is in progress. The image path and raw pixels are not shown.");
        set_status("Inspecting bounded animation structure and frame-decode coverage locally...");
        set_busy(true);
        schedule_poll();

        try {
            worker_ = std::jthread([this, path, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto inspected = animation::inspect_animated_image_file(path, {}, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                        completion.error = *error;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = nudglet::OperationError{
                            nudglet::OperationErrorCode::cancelled, "Animated-image inspection was cancelled."};
                    } else {
                        completion.report = std::get<animation::AnimatedImageIntegrityReport>(std::move(inspected));
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error, "Animated-image inspection failed."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error, "Animated-image inspection failed."};
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled, "Animated-image inspection was cancelled."};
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
            set_status("The local image-inspection worker could not be started.");
            summary_->value("No result was produced. No image bytes were displayed or modified.");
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
            const std::string message = safe_error(completion->error->code);
            report_.reset();
            rows_data_.clear();
            rows_->clear();
            summary_->value("No complete report was produced. The selected path is hidden and the image remains unchanged.");
            details_->value(message.c_str());
            set_status(message);
            update_page_controls();
            return;
        }
        if (!completion->report) {
            set_status("Animated-image inspection returned no report.");
            return;
        }
        report_ = std::move(completion->report);
        page_index_ = 0U;
        render_summary(*report_);
        build_rows();
        set_status("Animated-image inspection completed. No files were modified or written.");
    }

    void render_summary(const animation::AnimatedImageIntegrityReport& report) {
        std::string summary = "Container: ";
        summary.append(animation::to_string(report.format));
        summary.append(" | Canvas: ").append(dimensions(report.canvas_width, report.canvas_height));
        summary.append(" | Input: ").append(std::to_string(report.input_bytes)).append(" bytes\n");
        summary.append("Frames examined: ").append(std::to_string(report.frames_examined));
        summary.append(" | Decoded frames: ").append(std::to_string(report.decoded_frame_count));
        summary.append(" | Decode status: ").append(animation::to_string(report.decode_status));
        if (report.declared_frame_count) {
            summary.append(" | Declared frames: ").append(std::to_string(*report.declared_frame_count));
        }
        summary.append("\nMetadata scan: ").append(report.metadata_scan_complete ? "complete within parser limits" : "limited/incomplete");
        summary.append(" | Chunks inspected: ").append(std::to_string(report.chunks_examined));
        summary.append(" | Findings: ").append(std::to_string(report.findings.size()));
        summary.append(" | Transparency feature: ").append(report.transparency_present ? "present" : "not detected");
        summary.append("\nLoop metadata: ");
        if (!report.loop_metadata_present) {
            summary.append("unavailable or not present");
        } else if (report.loops_forever) {
            summary.append("infinite");
        } else if (report.loop_count) {
            summary.append("finite (").append(std::to_string(*report.loop_count)).append(")");
        } else {
            summary.append("present; count unavailable");
        }
        summary.append("\n\nDecoded frame coverage does not validate visual quality. This tool is read-only and does not repair animation data.");
        summary_->value(summary.c_str());
    }

    void build_rows() {
        rows_data_.clear();
        if (!report_) {
            rows_->clear();
            update_page_controls();
            return;
        }
        if (selected_view() == View::findings) {
            rows_data_.reserve(report_->findings.size());
            for (const auto& finding : report_->findings) {
                std::string title = "[";
                title.append(animation::to_string(finding.severity)).append("] ")
                     .append(animation::to_string(finding.code));
                if (finding.frame_index) title.append(" | frame ").append(std::to_string(*finding.frame_index));
                rows_data_.push_back({std::move(title), finding.message});
            }
        } else {
            rows_data_.reserve(report_->frames.size());
            for (const auto& frame : report_->frames) {
                std::string title = "Frame ";
                title.append(std::to_string(frame.index)).append(" | ")
                     .append(std::to_string(frame.width)).append(" × ").append(std::to_string(frame.height));
                if (frame.duration_ms) title.append(" | ").append(std::to_string(*frame.duration_ms)).append(" ms");
                rows_data_.push_back({std::move(title), {}});
                auto& detail = rows_data_.back().detail;
                detail.append("Frame index: ").append(std::to_string(frame.index));
                detail.append("\nRectangle: x=").append(std::to_string(frame.x)).append(", y=")
                    .append(std::to_string(frame.y)).append(", width=").append(std::to_string(frame.width))
                    .append(", height=").append(std::to_string(frame.height));
                detail.append("\nDuration: ").append(frame.duration_ms ? std::to_string(*frame.duration_ms) + " ms" : "unavailable");
                detail.append("\nDisposal: ").append(animation::to_string(frame.disposal));
                detail.append("\nBlend: ").append(animation::to_string(frame.blend));
                detail.append("\nPalette: ").append(frame.uses_local_palette ? "local" : "global or format default");
                detail.append(" (entries: ").append(std::to_string(frame.palette_entries)).append(")");
                detail.append("\nTransparency enabled: ").append(frame.transparency_enabled ? "yes" : "no");
                if (frame.transparent_palette_index) {
                    detail.append(" | transparent palette index: ").append(std::to_string(*frame.transparent_palette_index));
                }
                detail.append("\nCompressed payload: ").append(std::to_string(frame.compressed_payload_bytes)).append(" bytes");
            }
        }
        const std::size_t pages = page_count();
        if (pages == 0U) page_index_ = 0U;
        else if (page_index_ >= pages) page_index_ = pages - 1U;
        rows_->clear();
        const std::size_t first = page_index_ * kRowsPerPage;
        const std::size_t end = std::min(rows_data_.size(), first + kRowsPerPage);
        for (std::size_t index = first; index < end; ++index) rows_->add(rows_data_[index].title.c_str());
        if (end > first) rows_->value(1);
        render_selected_row();
        update_page_controls();
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        return rows_data_.empty() ? 0U : (rows_data_.size() + kRowsPerPage - 1U) / kRowsPerPage;
    }

    void render_selected_row() {
        const int selected = rows_->value();
        if (selected <= 0) {
            details_->value("Select a finding or frame to view its bounded details.");
            return;
        }
        const std::size_t index = page_index_ * kRowsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= rows_data_.size()) {
            details_->value("The selected row is no longer available.");
            return;
        }
        details_->value(rows_data_[index].detail.c_str());
    }

    void update_page_controls() {
        const std::size_t pages = page_count();
        if (pages == 0U) {
            page_status_->copy_label(report_ ? "No rows in this view" : "No report");
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
            std::to_string(pages) + " | " + std::to_string(rows_data_.size()) + " rows";
        page_status_->copy_label(label.c_str());
        if (busy_ || page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* image_status_{};
    Fl_Box* page_status_{};
    Fl_Box* status_{};
    Fl_Choice* view_choice_{};
    Fl_Browser* rows_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* details_{};
    std::array<ActionContext, 6U> contexts_{};
    std::optional<std::filesystem::path> image_path_;
    std::optional<animation::AnimatedImageIntegrityReport> report_;
    std::vector<Row> rows_data_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

AnimatedImageIntegrityWorkspace::AnimatedImageIntegrityWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AnimatedImageIntegrityWorkspace::~AnimatedImageIntegrityWorkspace() = default;

} // namespace nudglet::desktop
