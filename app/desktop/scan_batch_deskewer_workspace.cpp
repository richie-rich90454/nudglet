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

#include "scan_batch_deskewer_workspace.h"
#include "scan_batch_deskewer_output.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/scan_batch_deskewer.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Float_Input.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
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

namespace scan = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumPrefixBytes = 40U;
constexpr std::size_t kMaximumStatusBytes = 1U << 16U;
constexpr std::size_t kWriteChunkBytes = 64U << 10U;

enum class Action {
    choose_pages, remove_page, move_up, move_down, clear_workspace,
    set_order_hint, rotation_changed, preview_batch, choose_output,
    export_batch, cancel, mark_review, accept_order, apply_suggestion,
    result_selected
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::shared_ptr<scan::ScanBatchDeskewReport> report;
    std::vector<std::string> exported_files;
    std::optional<nudglet::OperationError> error;
    std::string message;
    bool cancelled{};
    bool is_export{};
    std::size_t succeeded{};
};

using ExportPageResult = ScanBatchPagePublishResult;

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t limit = 240U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 31U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA1", "\\u2061"},
        {"\xE2\x81\xA2", "\\u2062"}, {"\xE2\x81\xA3", "\\u2063"},
        {"\xE2\x81\xA4", "\\u2064"}, {"\xE2\x81\xA5", "\\u2065"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xE2\x81\xAA", "\\u206A"}, {"\xE2\x81\xAB", "\\u206B"},
        {"\xE2\x81\xAC", "\\u206C"}, {"\xE2\x81\xAD", "\\u206D"},
        {"\xE2\x81\xAE", "\\u206E"}, {"\xE2\x81\xAF", "\\u206F"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(value.size(), limit));
    for (std::size_t offset = 0U; offset < value.size() && output.size() < limit;) {
        bool replaced = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (sequence.size() <= value.size() - offset &&
                value.substr(offset, sequence.size()) == sequence) {
                if (escaped.size() <= limit - output.size()) output.append(escaped);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7FU || value[offset] == '@') {
            if (limit - output.size() < 4U) break;
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0FU]);
            ++offset;
            continue;
        }
        if (byte >= 0x80U) {
            std::size_t length{};
            if (byte >= 0xC2U && byte <= 0xDFU) length = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) length = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) length = 4U;
            bool valid = length != 0U && value.size() - offset >= length;
            for (std::size_t index = 1U; valid && index < length; ++index)
                valid = (static_cast<unsigned char>(value[offset + index]) & 0xC0U) == 0x80U;
            if (valid && length == 3U) {
                const auto second = static_cast<unsigned char>(value[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) &&
                        !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && length == 4U) {
                const auto second = static_cast<unsigned char>(value[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) &&
                        !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && length <= limit - output.size()) {
                output.append(value.substr(offset, length));
                offset += length;
            } else {
                if (limit - output.size() < 4U) break;
                output.append("\\x");
                output.push_back(hex[byte >> 4U]);
                output.push_back(hex[byte & 0x0FU]);
                ++offset;
            }
            continue;
        }
        output.push_back(value[offset++]);
    }
    if (output.size() == limit && value.size() > output.size() && limit >= 3U) {
        output.resize(limit - 3U);
        output.append("...");
    }
    return output;
}

[[nodiscard]] bool windows_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE &&
           type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_local_regular_file(const std::filesystem::path& path,
                                         std::size_t& bytes, std::string& error) {
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        error = "A selected image path is empty or exceeds the supported path limit.";
        return false;
    }
    if (windows_remote_or_unclassified(path)) {
        error = "Windows network, unknown, and non-local drive locations are not accepted.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        error = "Every source must be an ordinary local image file; links and special files are not accepted.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size > scan::kRasterImageDecoderMaximumInputBytes) {
        error = "Every source must be non-empty and at most 64 MiB.";
        return false;
    }
    bytes = static_cast<std::size_t>(size);
    return true;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_output_directory(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose an existing local folder for new PPM page previews");
    chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    chooser.options(0);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local output-folder picker could not be opened.";
        return std::nullopt;
    }
    const char* raw = chooser.filename();
    if (raw == nullptr || raw[0] == '\0') return std::nullopt;
    try {
        const auto path = path_from_utf8(raw);
        if (path.empty() || path.native().size() * sizeof(std::filesystem::path::value_type) >
                                kMaximumPathBytes ||
            windows_remote_or_unclassified(path)) {
            error = "Choose a supported local output folder.";
            return std::nullopt;
        }
        std::error_code filesystem_error;
        const auto status = std::filesystem::symlink_status(path, filesystem_error);
        if (filesystem_error || std::filesystem::is_symlink(status) ||
            !std::filesystem::is_directory(status)) {
            error = "Choose an existing folder that is not itself a symbolic link.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The output folder path could not be represented.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string safe_operation_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected images or deskew settings exceed supported bounds.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "A selected image could not be opened because access was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A selected image could not be read or decoded.";
    case nudglet::OperationErrorCode::cancelled:
        return "The scan preview was cancelled. Source images were not changed.";
    case nudglet::OperationErrorCode::unsupported:
        return "A selected image format or decoder feature is unsupported.";
    case nudglet::OperationErrorCode::internal_error:
        return "The scan preview stopped after an internal processing error.";
    }
    return "The scan preview did not complete.";
}

[[nodiscard]] std::string format_number(double value, int precision = 3) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(precision) << value;
    return output.str();
}

[[nodiscard]] bool parse_double(const Fl_Float_Input& input, double minimum,
                                double maximum, double& output) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    double parsed{};
    const auto conversion = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                            std::chars_format::general);
    if (conversion.ec != std::errc{} || conversion.ptr != text.data() + text.size() ||
        !std::isfinite(parsed) || parsed < minimum || parsed > maximum) return false;
    output = parsed;
    return true;
}

[[nodiscard]] bool parse_byte(const Fl_Int_Input& input, std::uint8_t& output) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    unsigned int parsed{};
    const auto conversion = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (conversion.ec != std::errc{} || conversion.ptr != text.data() + text.size() ||
        parsed > 255U) return false;
    output = static_cast<std::uint8_t>(parsed);
    return true;
}

[[nodiscard]] bool valid_prefix(std::string_view prefix) {
    if (prefix.empty() || prefix.size() > kMaximumPrefixBytes ||
        !((prefix[0] >= 'A' && prefix[0] <= 'Z') ||
          (prefix[0] >= 'a' && prefix[0] <= 'z') ||
          (prefix[0] >= '0' && prefix[0] <= '9'))) return false;
    for (const char value : prefix) {
        if (!((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
              (value >= '0' && value <= '9') || value == '.' || value == '_' || value == '-'))
            return false;
    }
    return prefix.back() != '.' && prefix.back() != ' ';
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 18, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(10);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 29, label);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void set_status_label(Fl_Box* status, std::string_view text) {
    if (status == nullptr) return;
    const auto safe = safe_display(text, 1'000U);
    status->copy_label(safe.c_str());
    status->redraw();
}

[[nodiscard]] ExportPageResult write_page_ppm(const std::filesystem::path& destination,
                                               const scan::ScanPageDeskewResult& page,
                                               std::stop_token cancellation) {
    return write_scan_batch_page_ppm(destination, page, cancellation);
}

} // namespace

class ScanBatchDeskewerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        preview_box_->image(nullptr);
        preview_image_.reset();
        parent_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_worker();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void settings_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_report();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 18;
        const int full = std::max(260, width - 36);
        const int gap = 7;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Scan Batch Deskewer");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 12, full, 38,
            "Review up to 64 local scanned pages. The bounded core estimates orientation, deskew, boundaries, blank pages, margins and optional isolated-pixel cleanup. PNG, JPEG, BMP, TIFF and WebP are decoded; animated files use frame one. Order hints are numeric guidance, not OCR. Export is new PPM previews only, not PDF.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        const int button_y = y + 53;
        const std::array<int, 5U> source_widths{{145, 104, 82, 82, 92}};
        int cursor = left;
        choose_button_ = make_button(cursor, button_y, source_widths[0], "Choose pages...", true);
        bind(choose_button_, Action::choose_pages, 0U);
        cursor += source_widths[0] + gap;
        remove_button_ = make_button(cursor, button_y, source_widths[1], "Remove selected");
        bind(remove_button_, Action::remove_page, 1U);
        cursor += source_widths[1] + gap;
        move_up_button_ = make_button(cursor, button_y, source_widths[2], "Move up");
        bind(move_up_button_, Action::move_up, 2U);
        cursor += source_widths[2] + gap;
        move_down_button_ = make_button(cursor, button_y, source_widths[3], "Move down");
        bind(move_down_button_, Action::move_down, 3U);
        cursor += source_widths[3] + gap;
        clear_button_ = make_button(cursor, button_y, source_widths[4], "Clear all");
        bind(clear_button_, Action::clear_workspace, 4U);

        source_browser_ = new Fl_Browser(left, y + 87, full, 99);
        source_browser_->type(FL_HOLD_BROWSER);
        source_browser_->textsize(11);
        source_browser_->callback([](Fl_Widget*, void* data) {
            auto* self = static_cast<Impl*>(data);
            if (self != nullptr) self->render_source_selection();
        }, this);
        make_caption(left, y + 188, 116, "Selected page settings");
        make_caption(left + 123, y + 188, 135, "Order hint (optional)");
        order_hint_ = new Fl_Int_Input(left + 123, y + 206, 83, 25);
        order_hint_->tooltip("Unique non-negative page-order integer. Set a hint for every page to use explicit ordering suggestions.");
        order_hint_button_ = make_button(left + 211, y + 204, 90, "Set hint");
        bind(order_hint_button_, Action::set_order_hint, 5U);
        make_caption(left + 309, y + 188, 108, "Quarter-turn");
        rotation_choice_ = new Fl_Choice(left + 309, y + 206, 112, 25);
        rotation_choice_->add("Auto");
        rotation_choice_->add("0°");
        rotation_choice_->add("90° CW");
        rotation_choice_->add("180°");
        rotation_choice_->add("270° CW");
        rotation_choice_->value(0);
        rotation_choice_->tooltip("An explicit clockwise quarter-turn overrides the global aspect-ratio orientation choice.");
        bind(rotation_choice_, Action::rotation_changed, 6U);

        const int options_x = left;
        const int options_y = y + 232;
        make_caption(options_x, options_y, 120, "Automatic orientation");
        orientation_choice_ = new Fl_Choice(options_x, options_y + 18, 130, 25);
        orientation_choice_->add("Preserve");
        orientation_choice_->add("Portrait");
        orientation_choice_->add("Landscape");
        orientation_choice_->value(0);
        orientation_choice_->callback(settings_changed, this);
        const int check_start = options_x + 140;
        deskew_check_ = new Fl_Check_Button(check_start, options_y + 18, 107, 25, "Deskew");
        boundary_check_ = new Fl_Check_Button(check_start + 111, options_y + 18, 127, 25, "Find boundaries");
        crop_check_ = new Fl_Check_Button(check_start + 242, options_y + 18, 89, 25, "Crop bounds");
        speckle_check_ = new Fl_Check_Button(check_start + 335, options_y + 18, 112, 25, "Remove speckles");
        speckle_check_->tooltip("Removes isolated single-pixel speckles from the scan background; review the resulting page preview.");
        margin_check_ = new Fl_Check_Button(check_start + 451, options_y + 18, 119, 25, "Normalize margins");
        deskew_check_->value(1);
        boundary_check_->value(1);
        for (auto* check : {deskew_check_, boundary_check_, crop_check_, speckle_check_, margin_check_})
            check->callback(settings_changed, this);

        const int numeric_y = y + 278;
        int field_x = left;
        const std::array<int, 5U> field_widths{{105, 105, 105, 110, 105}};
        make_caption(field_x, numeric_y, field_widths[0], "Max skew (0–7°)");
        maximum_skew_ = new Fl_Float_Input(field_x, numeric_y + 18, field_widths[0], 24);
        maximum_skew_->value("7");
        field_x += field_widths[0] + gap;
        make_caption(field_x, numeric_y, field_widths[1], "Min confidence");
        minimum_confidence_ = new Fl_Float_Input(field_x, numeric_y + 18, field_widths[1], 24);
        minimum_confidence_->value("0.20");
        field_x += field_widths[1] + gap;
        make_caption(field_x, numeric_y, field_widths[2], "Foreground (0–255)");
        foreground_threshold_ = new Fl_Int_Input(field_x, numeric_y + 18, field_widths[2], 24);
        foreground_threshold_->value("210");
        field_x += field_widths[2] + gap;
        make_caption(field_x, numeric_y, field_widths[3], "Blank ratio");
        blank_ratio_ = new Fl_Float_Input(field_x, numeric_y + 18, field_widths[3], 24);
        blank_ratio_->value("0.00002");
        field_x += field_widths[3] + gap;
        make_caption(field_x, numeric_y, field_widths[4], "Target margin");
        margin_ratio_ = new Fl_Float_Input(field_x, numeric_y + 18, field_widths[4], 24);
        margin_ratio_->value("0.05");
        const std::array<Fl_Widget*, 5U> option_inputs{{
            maximum_skew_, minimum_confidence_, foreground_threshold_, blank_ratio_, margin_ratio_}};
        for (auto* input : option_inputs)
            input->callback(settings_changed, this);

        const int work_y = y + 309;
        const int preview_width = 135;
        preview_button_ = make_button(left, work_y, preview_width, "Analyze & preview", true);
        bind(preview_button_, Action::preview_batch, 7U);
        output_button_ = make_button(left + preview_width + gap, work_y, 130, "Output folder...");
        bind(output_button_, Action::choose_output, 8U);
        make_caption(left + preview_width + gap + 136, work_y - 1, 51, "Prefix");
        prefix_input_ = new Fl_Input(left + preview_width + gap + 136, work_y + 2, 100, 25);
        prefix_input_->value("scan");
        prefix_input_->tooltip("Output file prefix; only letters, digits, dot, underscore and hyphen are accepted.");
        prefix_input_->callback([](Fl_Widget*, void* data) {
            auto* self = static_cast<Impl*>(data);
            if (self != nullptr && !self->busy_) self->update_controls();
        }, this);
        export_button_ = make_button(left + preview_width + gap + 242, work_y, 166,
                                     "Export reviewed batch");
        bind(export_button_, Action::export_batch, 9U);
        cancel_button_ = make_button(left + preview_width + gap + 414, work_y, 76, "Cancel");
        bind(cancel_button_, Action::cancel, 10U);
        cancel_button_->deactivate();
        output_status_ = new Fl_Box(left + preview_width + gap + 497, work_y + 4,
                                    std::max(70, full - (preview_width + gap + 497 - left)), 20,
                                    "No output folder selected");
        output_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        output_status_->labelsize(10);

        progress_ = new Fl_Progress(left, y + 342, full, 14);
        progress_->minimum(0.0);
        progress_->maximum(100.0);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 358, full, 20, "Choose local raster images to begin. Source paths stay hidden.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_->labelsize(10);

        const int result_y = y + 382;
        const int available_h = std::max(130, height - 398);
        const int preview_column = std::max(190, (full - gap) * 43 / 100);
        const int result_x = left + preview_column + gap;
        const int result_width = std::max(120, full - preview_column - gap);
        make_caption(left, result_y, preview_column, "Candidate page preview — inspect before export");
        preview_box_ = new Fl_Box(left, result_y + 20, preview_column,
                                  std::max(70, available_h - 20), "Analyze the selected batch to preview pages");
        preview_box_->box(FL_DOWN_BOX);
        preview_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        preview_box_->labelsize(11);
        make_caption(result_x, result_y, result_width, "Batch summary");
        summary_ = new Fl_Multiline_Output(result_x, result_y + 18, result_width, 67);
        summary_->value("No pages analyzed. Automatic findings are suggestions; review each candidate page and the order before exporting.");
        summary_->textsize(10);
        results_browser_ = new Fl_Browser(result_x, result_y + 91, result_width,
                                          std::max(52, available_h * 35 / 100));
        results_browser_->textsize(10);
        bind(results_browser_, Action::result_selected, 14U);
        detail_ = new Fl_Multiline_Output(result_x, result_y + 96 + std::max(52, available_h * 35 / 100),
            result_width, std::max(45, available_h - 140 - std::max(52, available_h * 35 / 100)));
        detail_->textsize(10);
        detail_->value("Select a page after analysis to inspect its deskew confidence, boundary, foreground, blank-page and margin findings.");
        const int review_y = y + height - 38;
        const int review_button_w = std::max(94, (result_width - 3 * gap) / 3);
        mark_review_button_ = make_button(result_x, review_y, review_button_w, "Mark reviewed");
        bind(mark_review_button_, Action::mark_review, 11U);
        accept_order_button_ = make_button(result_x + review_button_w + gap, review_y,
                                           review_button_w, "Accept current order");
        bind(accept_order_button_, Action::accept_order, 12U);
        apply_order_button_ = make_button(result_x + 2 * (review_button_w + gap), review_y,
                                          review_button_w, "Apply suggestion");
        bind(apply_order_button_, Action::apply_suggestion, 13U);

        page_->end();
        parent_->end();

        editable_widgets_ = {choose_button_, remove_button_, move_up_button_, move_down_button_,
            clear_button_, order_hint_, order_hint_button_, rotation_choice_, orientation_choice_,
            deskew_check_, boundary_check_, crop_check_, speckle_check_, margin_check_,
            maximum_skew_, minimum_confidence_, foreground_threshold_, blank_ratio_, margin_ratio_,
            preview_button_, output_button_, prefix_input_, export_button_, results_browser_,
            mark_review_button_, accept_order_button_, apply_order_button_};
        update_controls();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_pages: choose_pages(); break;
        case Action::remove_page: remove_selected_page(); break;
        case Action::move_up: move_selected_page(-1); break;
        case Action::move_down: move_selected_page(1); break;
        case Action::clear_workspace: clear_workspace(); break;
        case Action::set_order_hint: set_order_hint(); break;
        case Action::rotation_changed: set_rotation(); break;
        case Action::preview_batch: start_preview(); break;
        case Action::choose_output: choose_output(); break;
        case Action::export_batch: start_export(); break;
        case Action::cancel: cancellation_.request_stop(); set_status("Cancellation requested..."); break;
        case Action::mark_review: toggle_page_review(); break;
        case Action::accept_order: accept_current_order(); break;
        case Action::apply_suggestion: apply_suggested_order(); break;
        case Action::result_selected: render_selected_result(); break;
        }
    }

    void set_status(std::string_view message) {
        set_status_label(status_, message);
    }

    [[nodiscard]] std::optional<std::size_t> selected_source_index() const {
        const int selected = source_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > source_paths_.size()) return std::nullopt;
        return static_cast<std::size_t>(selected - 1);
    }

    [[nodiscard]] std::optional<std::size_t> selected_result_index() const {
        const int selected = results_browser_->value();
        if (!report_ || selected <= 0 ||
            static_cast<std::size_t>(selected) > report_->pages.size()) return std::nullopt;
        return static_cast<std::size_t>(selected - 1);
    }

    void choose_pages() {
        if (busy_) return;
        if (source_paths_.size() >= scan::kScanBatchDeskewerMaximumPages) {
            set_status("The batch already contains 64 pages, the supported maximum.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Select local scanned raster pages");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("Supported raster images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local image picker could not be opened.");
            return;
        }
        const int count = chooser.count();
        if (count <= 0) return;
        const auto remaining = scan::kScanBatchDeskewerMaximumPages - source_paths_.size();
        if (static_cast<std::size_t>(count) > remaining) {
            set_status("This selection would exceed the 64-page batch limit.");
            return;
        }
        std::vector<std::filesystem::path> additions;
        additions.reserve(static_cast<std::size_t>(count));
        try {
            for (int index = 0; index < count; ++index) {
                const char* raw = chooser.filename(index);
                if (raw == nullptr || raw[0] == '\0') continue;
                const auto selected = path_from_utf8(raw);
                if (selected.empty() || selected.filename().empty() ||
                    selected.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
                    set_status("A selected path is empty or exceeds the supported path limit.");
                    return;
                }
                if (path_to_utf8(selected.filename()).size() > scan::kScanBatchDeskewerMaximumLabelBytes) {
                    set_status("A selected filename exceeds the core order-assistance label limit.");
                    return;
                }
                const bool already_added = std::find(source_paths_.begin(), source_paths_.end(), selected) !=
                    source_paths_.end() || std::find(additions.begin(), additions.end(), selected) != additions.end();
                if (!already_added) additions.push_back(selected);
            }
        } catch (const std::exception&) {
            set_status("A selected path could not be represented.");
            return;
        }
        const auto added = additions.size();
        if (added > 0U) {
            source_paths_.reserve(source_paths_.size() + added);
            order_hints_.reserve(order_hints_.size() + added);
            quarter_turns_.reserve(quarter_turns_.size() + added);
            for (auto& path : additions) {
                source_paths_.push_back(std::move(path));
                order_hints_.push_back(std::nullopt);
                quarter_turns_.push_back(std::nullopt);
            }
            invalidate_report();
            refresh_sources(source_paths_.size() - 1U);
        }
        set_status("Added " + std::to_string(added) + " page(s). The list order is the current batch order; use the order guidance before export.");
        update_controls();
    }

    void refresh_sources(std::optional<std::size_t> select = std::nullopt) {
        source_browser_->clear();
        for (std::size_t index = 0U; index < source_paths_.size(); ++index) {
            std::string label = std::to_string(index + 1U) + ". " +
                safe_display(path_to_utf8(source_paths_[index].filename()), 150U);
            if (order_hints_[index])
                label.append(" — hint ").append(std::to_string(*order_hints_[index]));
            if (quarter_turns_[index])
                label.append(" — ").append(std::to_string(*quarter_turns_[index] * 90U)).append("° CW");
            source_browser_->add(label.c_str());
        }
        if (select && *select < source_paths_.size())
            source_browser_->value(static_cast<int>(*select + 1U));
        else if (!source_paths_.empty())
            source_browser_->value(1);
        source_browser_->redraw();
        render_source_selection();
    }

    void render_source_selection() {
        const auto index = selected_source_index();
        if (!index) {
            order_hint_->value("");
            rotation_choice_->value(0);
            return;
        }
        if (order_hints_[*index])
            order_hint_->value(std::to_string(*order_hints_[*index]).c_str());
        else
            order_hint_->value("");
        rotation_choice_->value(quarter_turns_[*index]
            ? static_cast<int>(*quarter_turns_[*index]) + 1 : 0);
        update_controls();
    }

    void remove_selected_page() {
        const auto index = selected_source_index();
        if (!index) return;
        source_paths_.erase(source_paths_.begin() + static_cast<std::ptrdiff_t>(*index));
        order_hints_.erase(order_hints_.begin() + static_cast<std::ptrdiff_t>(*index));
        quarter_turns_.erase(quarter_turns_.begin() + static_cast<std::ptrdiff_t>(*index));
        invalidate_report();
        refresh_sources(source_paths_.empty() ? std::nullopt
                                              : std::optional<std::size_t>(std::min(*index, source_paths_.size() - 1U)));
        set_status("The selected page was removed from this in-memory batch.");
        update_controls();
    }

    void move_selected_page(int direction) {
        const auto index = selected_source_index();
        if (!index) return;
        const auto target_signed = static_cast<std::ptrdiff_t>(*index) + direction;
        if (target_signed < 0 || target_signed >= static_cast<std::ptrdiff_t>(source_paths_.size())) return;
        const auto target = static_cast<std::size_t>(target_signed);
        std::swap(source_paths_[*index], source_paths_[target]);
        std::swap(order_hints_[*index], order_hints_[target]);
        std::swap(quarter_turns_[*index], quarter_turns_[target]);
        invalidate_report();
        refresh_sources(target);
        set_status("Batch input order changed. Analyze again before reviewing or exporting.");
    }

    void set_order_hint() {
        const auto index = selected_source_index();
        if (!index) { set_status("Select a source page before setting an order hint."); return; }
        const char* raw = order_hint_->value();
        if (raw == nullptr || raw[0] == '\0') {
            order_hints_[*index].reset();
        } else {
            const std::string_view text(raw);
            std::uint64_t value{};
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) {
                set_status("Order hints must be non-negative integers.");
                return;
            }
            for (std::size_t other = 0U; other < order_hints_.size(); ++other) {
                if (other != *index && order_hints_[other] == value) {
                    set_status("Order hints must be unique to produce an explicit suggestion.");
                    return;
                }
            }
            order_hints_[*index] = value;
        }
        invalidate_report();
        refresh_sources(*index);
        set_status("Order hint updated. Set a unique hint on every page to guide the suggestion.");
    }

    void set_rotation() {
        const auto index = selected_source_index();
        if (!index) return;
        const int choice = rotation_choice_->value();
        if (choice <= 0 || choice > 4) quarter_turns_[*index].reset();
        else quarter_turns_[*index] = static_cast<std::uint8_t>(choice - 1);
        invalidate_report();
        refresh_sources(*index);
        set_status("Page rotation updated. Analyze again to build a new candidate preview.");
    }

    void clear_workspace() {
        if (busy_) return;
        source_paths_.clear();
        order_hints_.clear();
        quarter_turns_.clear();
        output_directory_.reset();
        invalidate_report();
        refresh_sources();
        set_status_label(output_status_, "No output folder selected");
        set_status("The batch, output folder selection and in-memory previews were cleared.");
        update_controls();
    }

    [[nodiscard]] bool collect_options(scan::ScanDeskewerOptions& options, std::string& error) const {
        options.maximum_pages = scan::kScanBatchDeskewerMaximumPages;
        switch (orientation_choice_->value()) {
        case 1: options.target_orientation = scan::ScanTargetOrientation::portrait; break;
        case 2: options.target_orientation = scan::ScanTargetOrientation::landscape; break;
        default: options.target_orientation = scan::ScanTargetOrientation::preserve; break;
        }
        options.estimate_and_apply_deskew = deskew_check_->value() != 0;
        options.detect_page_boundaries = boundary_check_->value() != 0;
        options.crop_to_detected_page_boundary = crop_check_->value() != 0;
        options.remove_isolated_speckles = speckle_check_->value() != 0;
        options.normalize_margins = margin_check_->value() != 0;
        if (!parse_double(*maximum_skew_, 0.0, 7.0, options.maximum_skew_degrees) ||
            !parse_double(*minimum_confidence_, 0.0, 1.0, options.minimum_deskew_confidence) ||
            !parse_byte(*foreground_threshold_, options.foreground_threshold) ||
            !parse_double(*blank_ratio_, 0.0, 0.05, options.blank_foreground_ratio_threshold) ||
            !parse_double(*margin_ratio_, 0.0, 0.25, options.target_margin_ratio)) {
            error = "Enter a max skew from 0 to 7°, confidence and ratios within the shown bounds, and a threshold from 0 to 255.";
            return false;
        }
        return true;
    }

    void start_preview() {
        if (busy_) return;
        if (source_paths_.empty() || source_paths_.size() > scan::kScanBatchDeskewerMaximumPages) {
            set_status("Choose between 1 and 64 source pages first.");
            return;
        }
        scan::ScanDeskewerOptions options;
        std::string error;
        if (!collect_options(options, error)) { set_status(error); return; }
        std::size_t compressed_bytes = 0U;
        for (const auto& path : source_paths_) {
            std::size_t size{};
            if (!is_local_regular_file(path, size, error)) { set_status(error); return; }
            if (size > scan::kScanBatchDeskewerMaximumInputBytes - compressed_bytes) {
                set_status("Combined compressed sources exceed the 256 MiB batch input limit.");
                return;
            }
            compressed_bytes += size;
        }
        const auto paths = source_paths_;
        const auto hints = order_hints_;
        const auto rotations = quarter_turns_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_message_ = "Preparing bounded local image decoders...";
        }
        invalidate_report();
        set_busy(true);
        progress_->value(0.0F);
        set_status("Decoding the selected local raster batch. No source file will be changed.");
        summary_->value("Candidate previews are being prepared in memory. Results and order suggestions must be reviewed before export.");
        try {
            worker_ = std::jthread([this, paths, hints, rotations, options, token]
                                   (std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    std::vector<scan::DecodedRasterImage> decoded;
                    std::vector<std::string> labels;
                    std::size_t aggregate_pixels = 0U;
                    decoded.reserve(paths.size());
                    labels.reserve(paths.size());
                    for (std::size_t index = 0U; index < paths.size(); ++index) {
                        if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.cancelled = true;
                            completion.error = nudglet::OperationError{
                                nudglet::OperationErrorCode::cancelled, "Cancelled"};
                            break;
                        }
                        publish_progress(static_cast<double>(index) / static_cast<double>(paths.size()),
                            "Decoding page " + std::to_string(index + 1U) + " of " +
                            std::to_string(paths.size()) + "...");
                        scan::RasterImageDecodeOptions decode_options;
                        decode_options.maximum_input_bytes = scan::kRasterImageDecoderMaximumInputBytes;
                        decode_options.maximum_pixels = scan::kScanBatchDeskewerMaximumPagePixels;
                        decode_options.maximum_dimension = scan::kScanBatchDeskewerMaximumDimension;
                        decode_options.maximum_output_bytes = scan::kRasterImageDecoderMaximumOutputBytes;
                        auto decoded_result = scan::decode_raster_image_file(paths[index], decode_options, token);
                        if (const auto* decode_error = std::get_if<nudglet::OperationError>(&decoded_result)) {
                            completion.error = *decode_error;
                            completion.cancelled = decode_error->code == nudglet::OperationErrorCode::cancelled;
                            break;
                        }
                        if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.cancelled = true;
                            completion.error = nudglet::OperationError{
                                nudglet::OperationErrorCode::cancelled, "Cancelled"};
                            break;
                        }
                        auto image = std::get<scan::DecodedRasterImage>(std::move(decoded_result));
                        const auto page_pixels = static_cast<std::size_t>(image.width) * image.height;
                        if (page_pixels > scan::kScanBatchDeskewerMaximumBatchPixels - aggregate_pixels) {
                            completion.error = nudglet::OperationError{
                                nudglet::OperationErrorCode::invalid_input, "Combined pixels exceed the batch limit"};
                            break;
                        }
                        aggregate_pixels += page_pixels;
                        labels.push_back(path_to_utf8(paths[index].filename()));
                        decoded.push_back(std::move(image));
                    }
                    if (!completion.error && decoded.size() == paths.size() &&
                        !thread_stop.stop_requested() && !token.stop_requested()) {
                        std::vector<scan::ScanBatchPageView> pages;
                        pages.reserve(decoded.size());
                        for (std::size_t index = 0U; index < decoded.size(); ++index) {
                            const auto& image = decoded[index];
                            pages.push_back({
                                scan::ScanRasterView{std::span<const std::uint8_t>(image.rgb24),
                                    image.width, image.height, image.row_stride,
                                    scan::ScanRasterPixelFormat::rgb24},
                                labels[index], hints[index], rotations[index]});
                        }
                        publish_progress(0.75, "Analyzing boundaries, page content, margins and order...");
                        auto report_result = scan::deskew_scan_batch(pages, options, token);
                        if (const auto* report_error = std::get_if<nudglet::OperationError>(&report_result)) {
                            completion.error = *report_error;
                            completion.cancelled = report_error->code == nudglet::OperationErrorCode::cancelled;
                        } else if (!thread_stop.stop_requested() && !token.stop_requested()) {
                            completion.report = std::make_shared<scan::ScanBatchDeskewReport>(
                                std::get<scan::ScanBatchDeskewReport>(std::move(report_result)));
                        } else {
                            completion.cancelled = true;
                            completion.error = nudglet::OperationError{
                                nudglet::OperationErrorCode::cancelled, "Cancelled"};
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error, "Internal processing error"};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error, "Internal processing error"};
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion.report.reset();
                    completion.cancelled = true;
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled, "Cancelled"};
                }
                if (completion.report) {
                    completion.message = "Analysis finished. Review every page and the suggested order before exporting.";
                    publish_progress(1.0, "Analysis complete — review required");
                } else if (completion.cancelled) {
                    completion.message = "Analysis cancelled. No source file was changed and no output was written.";
                    publish_progress(0.0, "Analysis cancelled");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local scan analysis worker could not be started.");
            summary_->value("No source was changed and no output was written.");
        }
    }

    void choose_output() {
        if (busy_) return;
        std::string error;
        auto selected = choose_output_directory(error);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        output_directory_ = std::move(*selected);
        set_status_label(output_status_, "Local output folder selected — full path hidden");
        set_status("A local output folder is selected. Existing files will never be overwritten.");
        update_controls();
    }

    [[nodiscard]] bool all_pages_reviewed() const {
        return report_ && !reviewed_.empty() &&
            std::all_of(reviewed_.begin(), reviewed_.end(), [](bool value) { return value; });
    }

    [[nodiscard]] bool suggestion_differs() const {
        if (!report_ || report_->suggested_page_order.size() != source_paths_.size()) return false;
        for (std::size_t index = 0U; index < report_->suggested_page_order.size(); ++index)
            if (report_->suggested_page_order[index] != index) return true;
        return false;
    }

    void update_controls() {
        for (auto* widget : editable_widgets_) {
            if (widget != nullptr) {
                if (busy_) widget->deactivate();
                else widget->activate();
            }
        }
        cancel_button_->deactivate();
        if (busy_) cancel_button_->activate();
        const auto source_index = selected_source_index();
        remove_button_->deactivate();
        preview_button_->deactivate();
        move_up_button_->deactivate();
        move_down_button_->deactivate();
        order_hint_->deactivate();
        order_hint_button_->deactivate();
        rotation_choice_->deactivate();
        if (!busy_ && source_index) {
            remove_button_->activate();
            preview_button_->activate();
            order_hint_->activate();
            order_hint_button_->activate();
            rotation_choice_->activate();
            if (*source_index > 0U) move_up_button_->activate();
            if (*source_index + 1U < source_paths_.size()) move_down_button_->activate();
        }
        export_button_->deactivate();
        mark_review_button_->deactivate();
        accept_order_button_->deactivate();
        apply_order_button_->deactivate();
        const auto result_index = selected_result_index();
        if (!busy_ && report_) {
            accept_order_button_->activate();
            if (suggestion_differs()) apply_order_button_->activate();
            if (result_index) {
                mark_review_button_->activate();
                mark_review_button_->copy_label(reviewed_[*result_index] ? "Unmark reviewed" : "Mark reviewed");
            }
            if (output_directory_ && all_pages_reviewed() && order_reviewed_ && valid_prefix(prefix_input_->value()))
                export_button_->activate();
        }
        source_browser_->redraw();
        if (results_browser_ != nullptr) results_browser_->redraw();
    }

    void invalidate_report() {
        preview_box_->image(nullptr);
        preview_image_.reset();
        report_.reset();
        reviewed_.clear();
        order_reviewed_ = false;
        results_browser_->clear();
        summary_->value("No current analysis. Any change to sources or settings clears stale results; analyze again before export.");
        detail_->value("Select a page after analysis to inspect its findings.");
        preview_box_->label("Analyze the selected batch to preview pages");
        progress_->value(0.0F);
        update_controls();
    }

    void publish_progress(double fraction, std::string message) {
        std::lock_guard lock(result_mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_message_ = safe_display(message, 500U);
    }

    void poll_worker() {
        std::optional<Completion> completed;
        double fraction{};
        std::string message;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
            fraction = progress_fraction_;
            message = progress_message_;
        }
        progress_->value(static_cast<float>(fraction * 100.0));
        if (busy_ && !message.empty()) set_status(message);
        if (!completed) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->is_export) {
            apply_export_completion(std::move(*completed));
            return;
        }
        if (completed->error || !completed->report) {
            const auto error = completed->error ? safe_operation_error(completed->error->code)
                                                : "No scan report was produced.";
            set_status(completed->cancelled ? completed->message : error);
            summary_->value((completed->cancelled ? completed->message : error).c_str());
            update_controls();
            return;
        }
        report_ = std::move(completed->report);
        reviewed_.assign(report_->pages.size(), false);
        order_reviewed_ = false;
        render_results();
        if (!report_->pages.empty()) results_browser_->value(1);
        render_selected_result();
        render_batch_summary();
        set_status("Candidate previews are ready. Inspect all pages and page-order guidance before export.");
        update_controls();
    }

    void set_busy(bool value) {
        busy_ = value;
        update_controls();
    }

    void render_results() {
        results_browser_->clear();
        if (!report_) return;
        for (std::size_t index = 0U; index < report_->pages.size(); ++index) {
            const auto& page = report_->pages[index];
            std::string label = "Page " + std::to_string(index + 1U) + " — ";
            label.append(page.is_blank_page ? "BLANK CANDIDATE" : "content detected");
            if (page.requires_review) label.append(" — REVIEW REQUIRED");
            else label.append(" — review pending");
            if (page.deskew_applied) label.append(" — deskew applied");
            results_browser_->add(label.c_str());
        }
    }

    void render_batch_summary() {
        if (!report_) return;
        std::string text = std::to_string(report_->input_page_count) + " page(s); " +
            std::to_string(report_->total_input_pixels) + " input pixels; " +
            std::to_string(report_->blank_page_count) + " blank-page candidate(s).\n";
        text.append("Order basis: ").append(scan::to_string(report_->page_order_basis))
            .append("; confidence ").append(format_number(report_->page_order_confidence, 3)).append(".\n");
        text.append("Suggested page order (guidance only): ");
        for (std::size_t index = 0U; index < report_->suggested_page_order.size(); ++index) {
            if (index != 0U) text.append(" → ");
            const auto input_index = report_->suggested_page_order[index];
            text.append(std::to_string(input_index + 1U));
            if (input_index < source_paths_.size()) {
                text.append(" ").append(safe_display(path_to_utf8(source_paths_[input_index].filename()), 64U));
            }
        }
        text.append("\nThe tool preserves the input order unless you explicitly apply the suggestion. Accept the chosen order, mark each page reviewed, then export.");
        summary_->value(safe_display(text, kMaximumStatusBytes).c_str());
    }

    void render_selected_result() {
        preview_box_->image(nullptr);
        preview_image_.reset();
        const auto index = selected_result_index();
        if (!report_ || !index) {
            preview_box_->label("Select a page to view its candidate preview");
            update_controls();
            return;
        }
        const auto& page = report_->pages[*index];
        if (!page.preview_rgba.empty()) {
            preview_image_ = std::make_unique<Fl_RGB_Image>(page.preview_rgba.data(),
                static_cast<int>(page.output_width), static_cast<int>(page.output_height), 4,
                static_cast<int>(static_cast<std::size_t>(page.output_width) * 4U));
            preview_image_->scale(std::max(64, preview_box_->w() - 12),
                                  std::max(64, preview_box_->h() - 12), 1, 1);
            preview_box_->image(preview_image_.get());
            preview_box_->label("");
        } else {
            preview_box_->label("No candidate pixels are available for this page");
        }
        const auto source_name = safe_display(path_to_utf8(source_paths_[*index].filename()), 180U);
        std::string detail = "Source label: " + source_name + "\n";
        detail.append("Input ").append(std::to_string(page.input_width)).append(" × ")
            .append(std::to_string(page.input_height)).append(" px; candidate ")
            .append(std::to_string(page.output_width)).append(" × ")
            .append(std::to_string(page.output_height)).append(" px.\n");
        detail.append("Clockwise quarter turns applied: ")
            .append(std::to_string(page.applied_clockwise_quarter_turns)).append(" (")
            .append(std::to_string(page.applied_clockwise_quarter_turns * 90U)).append("°).\n");
        detail.append("Estimated skew correction: ").append(format_number(page.estimated_correction_degrees, 3))
            .append("°; confidence ").append(format_number(page.deskew_confidence, 3)).append("; ")
            .append(page.deskew_applied ? "applied." : "not applied.").append("\n");
        detail.append("Page boundary: ").append(page.page_boundary_detected ? "detected" : "not detected")
            .append("; confidence ").append(format_number(page.page_boundary_confidence, 3)).append(".\n");
        detail.append("Foreground: ").append(page.foreground_detected ? "detected" : "not detected")
            .append("; ").append(std::to_string(page.foreground_pixel_count)).append(" pixels; ")
            .append(page.is_blank_page ? "blank-page candidate." : "content candidate.").append("\n");
        detail.append("Measured margins L/T/R/B: ").append(std::to_string(page.measured_margins.left))
            .append(" / ").append(std::to_string(page.measured_margins.top)).append(" / ")
            .append(std::to_string(page.measured_margins.right)).append(" / ")
            .append(std::to_string(page.measured_margins.bottom)).append(" px.\n");
        detail.append("Isolated speckles removed: ").append(std::to_string(page.isolated_speckles_removed))
            .append(". Manual review required by core: ").append(page.requires_review ? "yes" : "no")
            .append(". User review: ").append(reviewed_[*index] ? "marked" : "pending").append(".\n");
        detail.append("All estimates are heuristic. Inspect page content, crop edges, orientation and text before relying on a saved preview.");
        detail_->value(safe_display(detail, kMaximumStatusBytes).c_str());
        update_controls();
        preview_box_->redraw();
    }

    void toggle_page_review() {
        const auto index = selected_result_index();
        if (!index || !report_) return;
        reviewed_[*index] = !reviewed_[*index];
        render_results();
        results_browser_->value(static_cast<int>(*index + 1U));
        render_selected_result();
        set_status(std::string("Page ") + std::to_string(*index + 1U) +
                   (reviewed_[*index] ? " marked reviewed." : " review mark removed."));
        update_controls();
    }

    void accept_current_order() {
        if (!report_) return;
        order_reviewed_ = true;
        set_status(suggestion_differs()
            ? "Current input order accepted explicitly; the suggestion was not applied."
            : "The suggested/current batch order was reviewed and accepted.");
        update_controls();
    }

    void apply_suggested_order() {
        if (!report_ || !suggestion_differs() ||
            report_->suggested_page_order.size() != source_paths_.size()) return;
        std::vector<std::filesystem::path> reordered_paths;
        std::vector<std::optional<std::uint64_t>> reordered_hints;
        std::vector<std::optional<std::uint8_t>> reordered_rotations;
        reordered_paths.reserve(source_paths_.size());
        reordered_hints.reserve(source_paths_.size());
        reordered_rotations.reserve(source_paths_.size());
        for (const auto index : report_->suggested_page_order) {
            if (index >= source_paths_.size()) {
                set_status("The order suggestion contains an invalid page index.");
                return;
            }
            reordered_paths.push_back(source_paths_[index]);
            reordered_hints.push_back(order_hints_[index]);
            reordered_rotations.push_back(quarter_turns_[index]);
        }
        source_paths_ = std::move(reordered_paths);
        order_hints_ = std::move(reordered_hints);
        quarter_turns_ = std::move(reordered_rotations);
        invalidate_report();
        refresh_sources(0U);
        set_status("The suggested order was applied to the source list. Analyze again and review the new batch before export.");
    }

    void start_export() {
        if (busy_ || !report_ || !output_directory_) return;
        if (!all_pages_reviewed() || !order_reviewed_) {
            set_status("Review every page and explicitly accept the chosen page order before export.");
            return;
        }
        const char* raw_prefix = prefix_input_->value();
        const std::string prefix = raw_prefix == nullptr ? std::string{} : std::string(raw_prefix);
        if (!valid_prefix(prefix)) {
            set_status("Use a 1–40 character file prefix containing only letters, digits, dot, underscore or hyphen.");
            return;
        }
        auto report = std::shared_ptr<const scan::ScanBatchDeskewReport>(report_);
        const auto output_directory = *output_directory_;
        const auto paths = source_paths_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_message_ = "Preparing reviewed page previews for export...";
        }
        set_busy(true);
        set_status("Writing new PPM page previews with exclusive creation and byte-for-byte read-back.");
        try {
            worker_ = std::jthread([this, report, output_directory, paths, prefix, token]
                                   (std::stop_token thread_stop) {
                Completion completion;
                completion.is_export = true;
                const auto count = report->pages.size();
                try {
                    std::error_code error;
                    const auto directory_status = std::filesystem::symlink_status(output_directory, error);
                    if (error || std::filesystem::is_symlink(directory_status) ||
                        !std::filesystem::is_directory(directory_status) ||
                        windows_remote_or_unclassified(output_directory)) {
                        completion.message = "The selected output folder is no longer an ordinary local directory.";
                    } else {
                        for (std::size_t index = 0U; index < count; ++index) {
                            if (thread_stop.stop_requested() || token.stop_requested()) {
                                completion.cancelled = true;
                                completion.message = "Export cancelled. Completed new pages remain; the current page was removed if incomplete.";
                                break;
                            }
                            std::ostringstream filename;
                            filename.imbue(std::locale::classic());
                            filename << prefix << "-page-" << std::setw(3) << std::setfill('0')
                                     << index + 1U << ".ppm";
                            const auto destination = output_directory / filename.str();
                            bool aliases_source = false;
                            for (const auto& source : paths) {
                                std::error_code compare_error;
                                if (std::filesystem::exists(source, compare_error) &&
                                    std::filesystem::equivalent(destination, source, compare_error) &&
                                    !compare_error) {
                                    aliases_source = true;
                                    break;
                                }
                            }
                            if (aliases_source) {
                                completion.message = "An output page would alias a selected source; no source was changed.";
                                break;
                            }
                            publish_progress(static_cast<double>(index) / static_cast<double>(count),
                                "Writing and verifying page " + std::to_string(index + 1U) + " of " +
                                std::to_string(count) + "...");
                            auto written = write_page_ppm(destination, report->pages[index], token);
                            if (!written.success) {
                                completion.cancelled = written.cancelled || thread_stop.stop_requested() ||
                                                       token.stop_requested();
                                completion.message = written.error +
                                    (completion.succeeded > 0U
                                        ? " Previously completed new pages remain in the output folder."
                                        : " No output page was retained.");
                                break;
                            }
                            completion.exported_files.push_back(filename.str());
                            ++completion.succeeded;
                        }
                        if (!completion.cancelled && completion.message.empty()) {
                            completion.message = "Export finished. " + std::to_string(completion.succeeded) +
                                " new PPM page(s) were written and read-back verified; existing files were not overwritten.";
                        }
                    }
                } catch (const std::exception&) {
                    completion.message = completion.succeeded == 0U
                        ? "Export stopped after an internal error; no page was retained."
                        : "Export stopped after an internal error. Previously completed new pages remain.";
                } catch (...) {
                    completion.message = completion.succeeded == 0U
                        ? "Export stopped after an internal error; no page was retained."
                        : "Export stopped after an internal error. Previously completed new pages remain.";
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion.cancelled = true;
                    if (completion.message.empty())
                        completion.message = "Export cancelled. Completed new pages remain.";
                }
                publish_progress(count == 0U ? 0.0 :
                    static_cast<double>(completion.succeeded) / static_cast<double>(count),
                    completion.cancelled ? "Export cancelled" : "Export complete");
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local page export worker could not be started.");
        }
    }

    void apply_export_completion(Completion completion) {
        if (!completion.exported_files.empty()) {
            std::string detail = "Created and verified:\n";
            for (const auto& name : completion.exported_files)
                detail.append(safe_display(name)).append("\n");
            detail.append("\n").append(completion.message);
            summary_->value(safe_display(detail, kMaximumStatusBytes).c_str());
        } else {
            summary_->value(safe_display(completion.message, kMaximumStatusBytes).c_str());
        }
        set_status(completion.message);
        update_controls();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* remove_button_{};
    Fl_Button* move_up_button_{};
    Fl_Button* move_down_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* order_hint_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* output_button_{};
    Fl_Button* export_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* mark_review_button_{};
    Fl_Button* accept_order_button_{};
    Fl_Button* apply_order_button_{};
    Fl_Browser* source_browser_{};
    Fl_Browser* results_browser_{};
    Fl_Int_Input* order_hint_{};
    Fl_Choice* rotation_choice_{};
    Fl_Choice* orientation_choice_{};
    Fl_Check_Button* deskew_check_{};
    Fl_Check_Button* boundary_check_{};
    Fl_Check_Button* crop_check_{};
    Fl_Check_Button* speckle_check_{};
    Fl_Check_Button* margin_check_{};
    Fl_Float_Input* maximum_skew_{};
    Fl_Float_Input* minimum_confidence_{};
    Fl_Int_Input* foreground_threshold_{};
    Fl_Float_Input* blank_ratio_{};
    Fl_Float_Input* margin_ratio_{};
    Fl_Input* prefix_input_{};
    Fl_Box* output_status_{};
    Fl_Box* status_{};
    Fl_Box* preview_box_{};
    Fl_Progress* progress_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* detail_{};
    std::array<ActionContext, 15U> contexts_{};
    std::vector<Fl_Widget*> editable_widgets_;
    std::vector<std::filesystem::path> source_paths_;
    std::vector<std::optional<std::uint64_t>> order_hints_;
    std::vector<std::optional<std::uint8_t>> quarter_turns_;
    std::vector<bool> reviewed_;
    std::optional<std::filesystem::path> output_directory_;
    std::shared_ptr<scan::ScanBatchDeskewReport> report_;
    std::unique_ptr<Fl_RGB_Image> preview_image_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_message_;
    bool busy_{};
    bool order_reviewed_{};
    bool poll_scheduled_{};
};

ScanBatchDeskewerWorkspace::ScanBatchDeskewerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ScanBatchDeskewerWorkspace::~ScanBatchDeskewerWorkspace() = default;

} // namespace nudglet::desktop
