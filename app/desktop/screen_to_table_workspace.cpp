// SPDX-License-Identifier: GPL-3.0-only
#include "screen_to_table_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/platform/screen_table_tesseract_ocr.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

using nudglet::diagnostics::DecodedRasterImage;
using nudglet::diagnostics::ScreenTableCell;
using nudglet::diagnostics::ScreenTableExportFormat;
using nudglet::diagnostics::ScreenTableImageView;
using nudglet::diagnostics::ScreenTableRect;
using nudglet::diagnostics::ScreenTableReport;

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumEditBytes = nudglet::diagnostics::kScreenTableHardMaximumCellTextBytes;
constexpr std::size_t kMaximumPreviewBytes = 1U << 20U;
constexpr double kPollSeconds = 0.10;

enum class Action { choose_image, choose_tessdata, configure_ocr, use_full_image, analyze,
                    cancel, apply_edit, select_cell, header_changed, preview_export, save_export,
                    refresh_ocr_packs, use_ocr_pack };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::shared_ptr<DecodedRasterImage> image;
    std::optional<ScreenTableReport> report;
    std::optional<nudglet::OperationError> error;
    std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider> ocr_provider;
    std::vector<std::string> available_languages;
    struct OcrPackOption {
        std::string engine_id;
        std::string display_label;
    };
    std::vector<OcrPackOption> ocr_packs;
    std::optional<nudglet::engines::EngineActivation> ocr_activation;
    std::filesystem::path tessdata_directory;
    std::filesystem::path path;
    ScreenTableRect region;
    bool image_loaded{};
    bool ocr_discovery_completed{};
    bool ocr_setup_completed{};
    bool ocr_pack_list_completed{};
    bool ocr_pack_activation_completed{};
};

[[nodiscard]] std::string bounded_error_text(std::string_view operation,
                                             const nudglet::OperationError& error) {
    std::string result(operation);
    result.append(" could not complete (").append(nudglet::to_string(error.code)).append("): ")
        .append(error.message);
    if (result.size() > 8U << 10U) result.resize(8U << 10U);
    return result;
}

[[nodiscard]] nudglet::OperationError managed_engine_error(
    const nudglet::engines::EngineManagerError& error) {
    std::string message("The local engine manager could not complete the OCR pack request (");
    message.append(nudglet::engines::to_string(error.code)).append(").");
    return {nudglet::OperationErrorCode::io_error, std::move(message)};
}

void copy_label(Fl_Widget* widget, std::string_view value) {
    widget->copy_label(std::string(value).c_str());
}

[[nodiscard]] std::string escaped_cell_text(std::string_view value, std::size_t maximum_bytes = 320U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(value.size() + 32U, maximum_bytes + 64U));
    const auto append_hex_byte = [&](unsigned char byte) {
        output.append("\\x");
        output.push_back(hex[byte >> 4U]);
        output.push_back(hex[byte & 0x0fU]);
    };
    std::size_t index = 0U;
    while (index < value.size() && output.size() < maximum_bytes) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '\n') { output.append("\\n"); ++index; continue; }
        if (byte == '\r') { output.append("\\r"); ++index; continue; }
        if (byte == '\t') { output.append("\\t"); ++index; continue; }
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            append_hex_byte(byte);
            ++index;
            continue;
        }
        // Escape directional controls and invisible formatting characters that can disguise
        // the order or identity of text in a browser or review list.
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 14U> hidden{{
            {"\xC2\xAD", "\\u00AD"}, {"\xE2\x80\x8B", "\\u200B"},
            {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
            {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
            {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
            {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
            {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x81\xA6", "\\u2066"},
            {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA9", "\\u2069"},
        }};
        bool hidden_character = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (sequence.size() <= value.size() - index && value.substr(index, sequence.size()) == sequence) {
                output.append(escaped);
                index += sequence.size();
                hidden_character = true;
                break;
            }
        }
        if (!hidden_character) output.push_back(value[index++]);
    }
    if (index < value.size()) output.append("…");
    return output;
}

[[nodiscard]] std::string cell_browser_label(const ScreenTableCell& cell) {
    std::string result;
    if (cell.header) result.append("[Header] ");
    if (cell.merged_cell_candidate) result.append("[Merged?] ");
    result.append("R").append(std::to_string(cell.row)).append(" C")
        .append(std::to_string(cell.column)).append("  ");
    result.append(cell.text.empty() ? "[empty]" : escaped_cell_text(cell.text));
    return result;
}

[[nodiscard]] std::string report_details(const ScreenTableReport& report) {
    std::string result;
    result.reserve(std::min<std::size_t>(report.findings.size() * 140U + 2'048U,
                                         kMaximumPreviewBytes));
    result.append("Extracted ").append(std::to_string(report.row_count)).append(" rows × ")
        .append(std::to_string(report.column_count)).append(" columns\n");
    result.append("Row boundaries: ").append(nudglet::diagnostics::to_string(report.row_boundary_method))
        .append("; column boundaries: ")
        .append(nudglet::diagnostics::to_string(report.column_boundary_method)).append("\n");
    if (report.header_row_candidate) {
        result.append("Suggested header row: ").append(std::to_string(*report.header_row_candidate)).append("\n");
    } else {
        result.append("Suggested header row: none\n");
    }
    result.append("OCR: ").append(report.ocr_configured ? "configured" : "not configured")
        .append("; cells attempted: ").append(std::to_string(report.ocr_cells_attempted))
        .append("; failures: ").append(std::to_string(report.ocr_cells_failed)).append("\n");
    if (!report.ocr_configured) {
        result.append("This workspace has no configured local OCR provider. You can still edit every detected cell manually.\n");
    }
    result.append("Possible merged cells: ").append(std::to_string(report.merged_cell_candidates.size()))
        .append("; findings: ").append(std::to_string(report.findings.size()));
    if (report.findings_omitted != 0U) {
        result.append(" (+").append(std::to_string(report.findings_omitted)).append(" omitted by core)");
    }
    result.append("\n\nReview findings:\n");
    for (const auto& candidate : report.merged_cell_candidates) {
        result.append("• Possible merged cell at rows ").append(std::to_string(candidate.first_row))
            .append("–").append(std::to_string(candidate.last_row)).append(", columns ")
            .append(std::to_string(candidate.first_column)).append("–")
            .append(std::to_string(candidate.last_column)).append(": ")
            .append(candidate.evidence).append("\n");
        if (result.size() >= kMaximumPreviewBytes) break;
    }
    for (const auto& finding : report.findings) {
        if (result.size() >= kMaximumPreviewBytes) break;
        result.append("• ").append(nudglet::diagnostics::to_string(finding.severity)).append(": ")
            .append(finding.explanation);
        if (finding.row) result.append(" (row ").append(std::to_string(*finding.row)).append(")");
        if (finding.column) result.append(" (column ").append(std::to_string(*finding.column)).append(")");
        result.push_back('\n');
    }
    if (result.size() > kMaximumPreviewBytes) {
        result.resize(kMaximumPreviewBytes - 48U);
        result.append("\n[Further details are hidden at the 1 MiB display limit.]\n");
    }
    return result;
}

// One-line keyboard hint drawn along the bottom edge of an interactive canvas.
void draw_keyboard_hint(const Fl_Widget& widget, const char* text) {
    constexpr int hint_height = 16;
    const int top = widget.y() + widget.h() - hint_height;
    fl_font(FL_HELVETICA, 10);
    fl_color(fl_rgb_color(34U, 43U, 49U));
    fl_rectf(widget.x() + 1, top, widget.w() - 2, hint_height - 1);
    fl_color(FL_WHITE);
    fl_push_clip(widget.x() + 1, top, widget.w() - 2, hint_height - 1);
    fl_draw(text, widget.x() + 6, top + 12);
    fl_pop_clip();
}

constexpr char kCropKeyboardHint[] =
    "Arrows move corner (Shift=10)  N next  Enter apply  Esc cancel";

class CropCanvas final : public Fl_Widget {
public:
    CropCanvas(int x, int y, int w, int h, std::function<void(ScreenTableRect)> on_change)
        : Fl_Widget(x, y, w, h), on_change_(std::move(on_change)) {
        box(FL_DOWN_BOX);
        set_visible_focus();
        tooltip("Keyboard: arrows move the active crop corner (Shift = 10 px), N cycles corners, Enter applies the crop, Escape restores it.");
    }

    void set_image(std::shared_ptr<DecodedRasterImage> image) {
        image_ = std::move(image);
        rgb_image_.reset();
        keyboard_edit_active_ = false;
        active_corner_ = -1;
        if (image_ && !image_->rgb24.empty()) {
            rgb_image_ = std::make_unique<Fl_RGB_Image>(image_->rgb24.data(),
                static_cast<int>(image_->width), static_cast<int>(image_->height), 3,
                static_cast<int>(image_->row_stride));
        }
        redraw();
    }

    void set_region(ScreenTableRect region) {
        region_ = region;
        dragging_ = false;
        keyboard_edit_active_ = false;
        active_corner_ = -1;
        redraw();
    }

    [[nodiscard]] ScreenTableRect region() const noexcept { return region_; }

    int handle(int event) override {
        switch (event) {
        case FL_FOCUS:
        case FL_UNFOCUS:
            if (image_ == nullptr || rgb_image_ == nullptr) return 0;
            redraw();
            return 1;
        case FL_PUSH:
            (void)take_focus();
            break;
        default:
            break;
        }
        if (!image_ || !rgb_image_) return Fl_Widget::handle(event);
        const auto bounds = image_bounds();
        switch (event) {
        case FL_PUSH:
            if (Fl::event_button() != FL_LEFT_MOUSE) return 0;
            keyboard_edit_active_ = false;
            if (Fl::event_x() < bounds[0] || Fl::event_y() < bounds[1] ||
                Fl::event_x() >= bounds[0] + bounds[2] || Fl::event_y() >= bounds[1] + bounds[3]) return 0;
            dragging_ = true;
            drag_start_ = image_point(Fl::event_x(), Fl::event_y(), bounds);
            region_ = {drag_start_.first, drag_start_.second, 1U, 1U};
            redraw();
            return 1;
        case FL_DRAG:
            if (!dragging_) return 0;
            update_drag(Fl::event_x(), Fl::event_y(), bounds);
            return 1;
        case FL_RELEASE:
            if (!dragging_) return 0;
            update_drag(Fl::event_x(), Fl::event_y(), bounds);
            dragging_ = false;
            if (on_change_) on_change_(region_);
            return 1;
        case FL_KEYDOWN:
            return handle_key();
        default:
            return Fl_Widget::handle(event);
        }
    }

    void draw() override {
        draw_box();
        if (!rgb_image_ || !image_) {
            fl_color(FL_DARK3);
            fl_font(FL_HELVETICA, 14);
            fl_draw("Choose a screenshot, then drag over the table", x() + 14, y() + h() / 2, w() - 28,
                    28, FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
            draw_keyboard_hint(*this, kCropKeyboardHint);
            if (Fl::focus() == this) draw_focus();
            return;
        }
        const auto bounds = image_bounds();
        rgb_image_->draw(bounds[0], bounds[1], bounds[2], bounds[3]);
        if (region_.width == 0U || region_.height == 0U) {
            draw_keyboard_hint(*this, kCropKeyboardHint);
            if (Fl::focus() == this) draw_focus();
            return;
        }
        const double scale_x = static_cast<double>(bounds[2]) / static_cast<double>(image_->width);
        const double scale_y = static_cast<double>(bounds[3]) / static_cast<double>(image_->height);
        const int crop_x = bounds[0] + static_cast<int>(static_cast<double>(region_.x) * scale_x);
        const int crop_y = bounds[1] + static_cast<int>(static_cast<double>(region_.y) * scale_y);
        const int crop_w = std::max(1, static_cast<int>(static_cast<double>(region_.width) * scale_x));
        const int crop_h = std::max(1, static_cast<int>(static_cast<double>(region_.height) * scale_y));
        fl_color(FL_RED);
        fl_line_style(FL_SOLID, 2);
        fl_rect(crop_x, crop_y, crop_w, crop_h);
        fl_line_style(0);
        draw_active_corner(bounds);
        draw_keyboard_hint(*this, kCropKeyboardHint);
        if (Fl::focus() == this) draw_focus();
    }

private:
    [[nodiscard]] std::array<int, 4U> image_bounds() const noexcept {
        const int inset = 8;
        const int available_w = std::max(1, w() - inset * 2);
        const int available_h = std::max(1, h() - inset * 2);
        if (!image_ || image_->width == 0U || image_->height == 0U) return {x() + inset, y() + inset, available_w, available_h};
        const double scale = std::min(static_cast<double>(available_w) / image_->width,
                                      static_cast<double>(available_h) / image_->height);
        const int draw_w = std::max(1, static_cast<int>(image_->width * scale));
        const int draw_h = std::max(1, static_cast<int>(image_->height * scale));
        return {x() + (w() - draw_w) / 2, y() + (h() - draw_h) / 2, draw_w, draw_h};
    }

    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> image_point(
        int mouse_x, int mouse_y, const std::array<int, 4U>& bounds) const noexcept {
        const double x_ratio = static_cast<double>(mouse_x - bounds[0]) / bounds[2];
        const double y_ratio = static_cast<double>(mouse_y - bounds[1]) / bounds[3];
        const auto px = static_cast<std::uint32_t>(std::clamp(x_ratio, 0.0, 1.0) * image_->width);
        const auto py = static_cast<std::uint32_t>(std::clamp(y_ratio, 0.0, 1.0) * image_->height);
        return {std::min(px, image_->width - 1U), std::min(py, image_->height - 1U)};
    }

    void update_drag(int mouse_x, int mouse_y, const std::array<int, 4U>& bounds) {
        const auto current = image_point(std::clamp(mouse_x, bounds[0], bounds[0] + bounds[2] - 1),
                                         std::clamp(mouse_y, bounds[1], bounds[1] + bounds[3] - 1), bounds);
        const auto x0 = std::min(drag_start_.first, current.first);
        const auto y0 = std::min(drag_start_.second, current.second);
        const auto x1 = std::max(drag_start_.first, current.first);
        const auto y1 = std::max(drag_start_.second, current.second);
        region_ = {x0, y0, x1 - x0 + 1U, y1 - y0 + 1U};
        redraw();
        if (on_change_) on_change_(region_);
    }

    int handle_key() {
        if (!image_ || image_->width == 0U || image_->height == 0U) return 0;
        const bool shift = (Fl::event_state() & FL_SHIFT) != 0;
        const int step = shift ? 10 : 1;
        switch (Fl::event_key()) {
        case FL_Left: move_active_corner(-step, 0); return 1;
        case FL_Right: move_active_corner(step, 0); return 1;
        case FL_Up: move_active_corner(0, -step); return 1;
        case FL_Down: move_active_corner(0, step); return 1;
        case 'n':
        case 'N':
            active_corner_ = active_corner_ < 0 ? 0 : (active_corner_ + 1) % 4;
            redraw();
            return 1;
        case FL_Enter:
        case ' ':
            commit_keyboard_edit();
            return 1;
        case FL_Escape:
            return cancel_keyboard_edit();
        default:
            return 0;
        }
    }

    void move_active_corner(int dx, int dy) {
        if (!image_) return;
        begin_keyboard_edit();
        if (region_.width == 0U || region_.height == 0U) {
            region_ = {0U, 0U, image_->width, image_->height};
            active_corner_ = 2;
        }
        if (active_corner_ < 0 || active_corner_ > 3) active_corner_ = 2;
        int x0 = static_cast<int>(region_.x);
        int y0 = static_cast<int>(region_.y);
        int x1 = x0 + static_cast<int>(region_.width) - 1;
        int y1 = y0 + static_cast<int>(region_.height) - 1;
        const int maximum_x = static_cast<int>(image_->width) - 1;
        const int maximum_y = static_cast<int>(image_->height) - 1;
        switch (active_corner_) {
        case 0:
            x0 = std::clamp(x0 + dx, 0, x1);
            y0 = std::clamp(y0 + dy, 0, y1);
            break;
        case 1:
            x1 = std::clamp(x1 + dx, x0, maximum_x);
            y0 = std::clamp(y0 + dy, 0, y1);
            break;
        case 3:
            x0 = std::clamp(x0 + dx, 0, x1);
            y1 = std::clamp(y1 + dy, y0, maximum_y);
            break;
        default:
            x1 = std::clamp(x1 + dx, x0, maximum_x);
            y1 = std::clamp(y1 + dy, y0, maximum_y);
            break;
        }
        region_ = {static_cast<std::uint32_t>(x0), static_cast<std::uint32_t>(y0),
                   static_cast<std::uint32_t>(x1 - x0 + 1), static_cast<std::uint32_t>(y1 - y0 + 1)};
        redraw();
    }

    void begin_keyboard_edit() {
        if (keyboard_edit_active_) return;
        saved_region_ = region_;
        saved_active_corner_ = active_corner_;
        keyboard_edit_active_ = true;
    }

    void commit_keyboard_edit() {
        if (!keyboard_edit_active_) return;
        keyboard_edit_active_ = false;
        if (on_change_) on_change_(region_);
    }

    int cancel_keyboard_edit() {
        if (!keyboard_edit_active_) return 0;
        region_ = saved_region_;
        active_corner_ = saved_active_corner_;
        keyboard_edit_active_ = false;
        redraw();
        return 1;
    }

    void draw_active_corner(const std::array<int, 4U>& bounds) const {
        if (Fl::focus() != this || active_corner_ < 0 ||
            region_.width == 0U || region_.height == 0U || !image_) return;
        const double scale_x = static_cast<double>(bounds[2]) / static_cast<double>(image_->width);
        const double scale_y = static_cast<double>(bounds[3]) / static_cast<double>(image_->height);
        const int x0 = bounds[0] + static_cast<int>(static_cast<double>(region_.x) * scale_x);
        const int y0 = bounds[1] + static_cast<int>(static_cast<double>(region_.y) * scale_y);
        const int x1 = bounds[0] + static_cast<int>(
            static_cast<double>(region_.x + region_.width - 1U) * scale_x);
        const int y1 = bounds[1] + static_cast<int>(
            static_cast<double>(region_.y + region_.height - 1U) * scale_y);
        const int cx = (active_corner_ == 0 || active_corner_ == 3) ? x0 : x1;
        const int cy = (active_corner_ == 0 || active_corner_ == 1) ? y0 : y1;
        fl_color(fl_rgb_color(255U, 140U, 0U));
        fl_rectf(cx - 4, cy - 4, 8, 8);
    }

    std::shared_ptr<DecodedRasterImage> image_;
    std::unique_ptr<Fl_RGB_Image> rgb_image_;
    std::function<void(ScreenTableRect)> on_change_;
    std::pair<std::uint32_t, std::uint32_t> drag_start_{};
    ScreenTableRect region_{};
    ScreenTableRect saved_region_{};
    int active_corner_{-1};
    int saved_active_corner_{-1};
    bool keyboard_edit_active_{};
    bool dragging_{};
};

[[nodiscard]] std::optional<std::filesystem::path> choose_image(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open a screenshot for Screen-to-Table");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.filter("Images\t*.png\n*.jpg\n*.jpeg\n*.bmp\n*.tif\n*.tiff\n*.webp\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local image picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    std::string path_text(selected);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The selected image path exceeds the supported path length.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(path_text);
    } catch (const std::exception&) {
        error = "The selected image path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_tessdata_directory(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose an installed local Tesseract language-data directory");
    chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local tessdata folder picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The selected tessdata path exceeds the supported path length.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(path_text);
    } catch (const std::exception&) {
        error = "The selected tessdata path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::vector<std::string> parse_language_ids(std::string_view value) {
    std::vector<std::string> result;
    std::size_t offset = 0U;
    while (offset <= value.size()) {
        const auto comma = value.find(',', offset);
        auto token = value.substr(offset, comma == std::string_view::npos ? value.size() - offset : comma - offset);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.front())) != 0) token.remove_prefix(1U);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back())) != 0) token.remove_suffix(1U);
        if (token.empty() || token.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguageBytes) return {};
        for (const char character : token) {
            const auto byte = static_cast<unsigned char>(character);
            if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                  (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) return {};
        }
        result.emplace_back(token);
        if (result.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguages) return {};
        if (comma == std::string_view::npos) break;
        offset = comma + 1U;
    }
    return result;
}

[[nodiscard]] bool write_exclusive(const std::filesystem::path& path, std::string_view contents,
                                   std::string& error) {
#if defined(_WIN32)
    const int descriptor = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
    if (descriptor < 0) {
        error = errno == EEXIST ? "That output already exists; choose a new filename."
                                : "The new output file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < contents.size()) {
        const auto remaining = std::min<std::size_t>(contents.size() - offset,
                                                     static_cast<std::size_t>(INT_MAX));
#if defined(_WIN32)
        const int written = _write(descriptor, contents.data() + offset, static_cast<unsigned>(remaining));
#else
        const auto written = ::write(descriptor, contents.data() + offset, remaining);
#endif
        if (written < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (written == 0) { succeeded = false; break; }
        offset += static_cast<std::size_t>(written);
    }
#if defined(_WIN32)
    if (_close(descriptor) != 0) succeeded = false;
#else
    if (::close(descriptor) != 0) succeeded = false;
#endif
    if (!succeeded) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        error = "The output could not be written completely; the partial new file was removed where possible.";
        return false;
    }
    return true;
}

} // namespace

OperationResult<std::filesystem::path> resolve_screen_to_table_language_pack_directory(
    const engines::InstalledEngineDirectoryLease& lease) {
    if (lease.metadata().kind != engines::EngineKind::ocr_language_pack) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected managed engine is not an OCR language pack."};
    }
    const auto& install_root = lease.path();
    if (install_root.empty() || !install_root.is_absolute() ||
        install_root != install_root.lexically_normal()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The managed OCR pack has an invalid installation path."};
    }

    std::error_code error;
    const auto root_status = std::filesystem::symlink_status(install_root, error);
    if (error || std::filesystem::is_symlink(root_status) ||
        !std::filesystem::is_directory(root_status)) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The managed OCR pack root is missing, linked, or not a directory."};
    }

    const auto tessdata_directory = install_root / "tessdata";
    error.clear();
    const auto tessdata_status = std::filesystem::symlink_status(tessdata_directory, error);
    if (error == std::errc::no_such_file_or_directory ||
        (!error && tessdata_status.type() == std::filesystem::file_type::not_found)) {
        return OperationError{OperationErrorCode::not_found,
                              "The managed OCR pack must contain a tessdata directory at its package root."};
    }
    if (error || std::filesystem::is_symlink(tessdata_status) ||
        !std::filesystem::is_directory(tessdata_status)) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The managed OCR tessdata path is linked or is not a directory."};
    }
    return tessdata_directory;
}

class ScreenToTableWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, ScreenToTableWorkspaceDependencies dependencies)
        : parent_(&parent), engine_manager_(dependencies.engine_manager) {
        build_page();
        refresh_ocr_packs();
    }

    ~Impl() {
        if (polling_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            cancel_source_.request_stop();
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

private:
    void build_page() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Screen-to-Table");
        page_->begin();

        auto* intro = new Fl_Box(x + 18, y + 12, width - 36, 30,
            "Select a screenshot crop, review detected cells, edit values, then export structured data.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        auto* choose = new Fl_Button(x + 18, y + 50, 154, 34, "Choose screenshot…");
        bind_action(choose, Action::choose_image, 0U);
        status_ = new Fl_Box(x + 182, y + 50, 210, 34,
            "Images stay on this device. No screenshot is captured automatically.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        auto* choose_tessdata = new Fl_Button(x + 398, y + 50, 162, 34, "Choose OCR data…");
        choose_tessdata->tooltip("Select a local tessdata folder. Nudglet never downloads language data.");
        bind_action(choose_tessdata, Action::choose_tessdata, 9U);
        languages_ = new Fl_Input(x + 568, y + 50, 142, 34, "Languages");
        languages_->value("eng");
        languages_->tooltip("Comma-separated exact local language IDs, for example eng,chi_sim.");
        auto* configure_ocr = new Fl_Button(x + 718, y + 50, 164, 34, "Enable local OCR");
        bind_action(configure_ocr, Action::configure_ocr, 10U);

        crop_canvas_ = new CropCanvas(x + 18, y + 96, 424, 286,
            [this](ScreenTableRect region) { update_region_label(region); });
        auto* full = new Fl_Button(x + 454, y + 96, 144, 34, "Use full image");
        bind_action(full, Action::use_full_image, 1U);
        auto* analyze = new Fl_Button(x + 606, y + 96, 144, 34, "Analyze crop");
        bind_action(analyze, Action::analyze, 2U);
        analyze->labelfont(FL_HELVETICA_BOLD);
        cancel_button_ = new Fl_Button(x + 758, y + 96, 132, 34, "Cancel");
        bind_action(cancel_button_, Action::cancel, 3U);
        cancel_button_->deactivate();

        region_label_ = new Fl_Box(x + 454, y + 136, width - 472, 28, "Crop: no image selected");
        region_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        pack_choice_ = new Fl_Choice(x + 454, y + 166, 206, 28, "Installed OCR pack");
        pack_choice_->tooltip("Choose one explicitly installed local OCR language pack.");
        auto* refresh_packs = new Fl_Button(x + 666, y + 166, 102, 28, "Refresh packs");
        bind_action(refresh_packs, Action::refresh_ocr_packs, 11U);
        use_pack_button_ = new Fl_Button(x + 774, y + 166, 116, 28, "Use selected pack");
        bind_action(use_pack_button_, Action::use_ocr_pack, 12U);
        use_pack_button_->deactivate();
        details_ = new Fl_Multiline_Input(x + 454, y + 198, width - 472, 184);
        details_->readonly(1);
        details_->wrap(1);
        details_->textsize(12);

        auto* cells_caption = new Fl_Box(x + 18, y + 398, 424, 24, "Detected cells — select a cell to edit");
        cells_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        cells_caption->labelfont(FL_HELVETICA_BOLD);
        cells_ = new Fl_Browser(x + 18, y + 424, 424, 340);
        bind_action(cells_, Action::select_cell, 4U);
        cells_->textsize(12);

        auto* edit_caption = new Fl_Box(x + 454, y + 398, width - 472, 24, "Selected cell value");
        edit_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        edit_caption->labelfont(FL_HELVETICA_BOLD);
        edit_ = new Fl_Input(x + 454, y + 426, width - 472, 32);
        edit_->maximum_size(static_cast<int>(kMaximumEditBytes));
        edit_button_ = new Fl_Button(x + 454, y + 466, 136, 34, "Apply cell edit");
        bind_action(edit_button_, Action::apply_edit, 5U);
        header_choice_ = new Fl_Choice(x + 604, y + 466, std::max(120, width - 622), 34, "Header row");
        bind_action(header_choice_, Action::header_changed, 6U);
        edit_button_->deactivate();
        header_choice_->deactivate();

        auto* export_caption = new Fl_Box(x + 454, y + 512, width - 472, 24, "Export preview");
        export_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        export_caption->labelfont(FL_HELVETICA_BOLD);
        export_format_ = new Fl_Choice(x + 454, y + 540, 130, 34, "Format");
        export_format_->add("CSV");
        export_format_->add("TSV");
        export_format_->add("JSON");
        export_format_->value(0);
        auto* preview = new Fl_Button(x + 596, y + 540, 142, 34, "Preview export");
        bind_action(preview, Action::preview_export, 7U);
        auto* save = new Fl_Button(x + 748, y + 540, 142, 34, "Save new file…");
        bind_action(save, Action::save_export, 8U);
        export_preview_ = new Fl_Multiline_Input(x + 454, y + 580, width - 472,
                                                  std::max(80, height - 604));
        export_preview_->readonly(1);
        export_preview_->wrap(1);
        export_preview_->textsize(12);
        page_->end();
        parent_->end();
    }

    void bind_action(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        auto* owner = static_cast<Impl*>(context->owner);
        switch (context->action) {
        case Action::choose_image: owner->load_image(); break;
        case Action::choose_tessdata: owner->choose_tessdata(); break;
        case Action::configure_ocr: owner->configure_ocr(); break;
        case Action::use_full_image: owner->use_full_image(); break;
        case Action::analyze: owner->analyze(); break;
        case Action::cancel: owner->cancel(); break;
        case Action::apply_edit: owner->apply_edit(); break;
        case Action::select_cell: owner->select_cell(); break;
        case Action::header_changed: owner->choose_header(); break;
        case Action::preview_export: owner->preview_export(); break;
        case Action::save_export: owner->save_export(); break;
        case Action::refresh_ocr_packs: owner->refresh_ocr_packs(); break;
        case Action::use_ocr_pack: owner->use_selected_ocr_pack(); break;
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        self->poll_completion();
        if (self->busy_) {
            Fl::repeat_timeout(kPollSeconds, poll_callback, data);
        } else {
            self->polling_ = false;
        }
    }

    void start_polling() {
        if (polling_) return;
        polling_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void load_image() {
        if (busy_) return;
        std::string chooser_error;
        const auto selected = choose_image(chooser_error);
        if (!chooser_error.empty()) set_status(chooser_error);
        if (!selected) return;
        const auto path = *selected;
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Decoding the selected local image…");
        try {
            worker_ = std::jthread([this, path, token = cancel_source_.get_token()] {
                Completion result;
                result.path = path;
                result.image_loaded = true;
                try {
                    auto decoded = nudglet::diagnostics::decode_raster_image_file(path, {}, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) {
                        result.error = *error;
                    } else {
                        result.image = std::make_shared<DecodedRasterImage>(
                            std::move(std::get<DecodedRasterImage>(decoded)));
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The image decoder encountered an unexpected local error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The image decoder encountered an unexpected local error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The local image decoder worker could not be started.");
        }
    }

    void use_full_image() {
        if (busy_) return;
        if (!image_) { set_status("Choose an image before selecting its crop."); return; }
        selected_region_ = {0U, 0U, image_->width, image_->height};
        crop_canvas_->set_region(selected_region_);
        update_region_label(selected_region_);
    }

    void analyze() {
        if (busy_) return;
        if (!image_) { set_status("Choose a screenshot first."); return; }
        if (selected_region_.width == 0U || selected_region_.height == 0U) {
            set_status("Drag over a non-empty table region in the screenshot.");
            return;
        }
        const auto image = image_;
        const auto region = selected_region_;
        const auto ocr_provider = ocr_provider_;
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Analyzing the selected table crop locally…");
        try {
            worker_ = std::jthread([this, image, region, ocr_provider, token = cancel_source_.get_token()] {
                Completion result;
                result.image = image;
                result.region = region;
                try {
                    const ScreenTableImageView view{image->rgb24, image->width, image->height, image->row_stride};
                    nudglet::diagnostics::ScreenTableExtractionOptions options;
                    if (ocr_provider) options.ocr = ocr_provider->callback();
                    auto extracted = nudglet::diagnostics::extract_screen_table({view, region}, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&extracted)) {
                        result.error = *error;
                    } else {
                        result.report = std::move(std::get<ScreenTableReport>(extracted));
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The table analyzer encountered an unexpected local error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The table analyzer encountered an unexpected local error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The local table analyzer worker could not be started.");
        }
    }

    void cancel() {
        if (!busy_) return;
        cancel_source_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested; waiting for the local operation to stop…");
    }

    void refresh_ocr_packs() {
        if (busy_) return;
        if (engine_manager_ == nullptr) {
            pack_choice_->clear();
            pack_engine_ids_.clear();
            use_pack_button_->deactivate();
            set_status("Managed OCR packs are unavailable; choose a local tessdata folder instead.");
            return;
        }
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Finding installed OCR language packs in the local engine store…");
        try {
            worker_ = std::jthread([this, manager = engine_manager_, token = cancel_source_.get_token()] {
                Completion result;
                result.ocr_pack_list_completed = true;
                if (token.stop_requested()) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                        "Managed OCR pack discovery was cancelled."};
                    publish(std::move(result));
                    return;
                }
                try {
                    auto inventory = manager->list_engines();
                    if (const auto* error = std::get_if<nudglet::engines::EngineManagerError>(&inventory)) {
                        result.error = managed_engine_error(*error);
                    } else {
                        const auto& entries = std::get<
                            std::vector<nudglet::engines::EngineInventoryEntry>>(inventory);
                        for (const auto& entry : entries) {
                            if (entry.metadata.kind != nudglet::engines::EngineKind::ocr_language_pack ||
                                !entry.installed_path) continue;
                            auto label = escaped_cell_text(entry.metadata.display_name, 120U);
                            label.append(" [").append(escaped_cell_text(entry.metadata.id, 80U)).append("]");
                            if (entry.metadata.version) {
                                label.append(" — ").append(escaped_cell_text(*entry.metadata.version, 48U));
                            }
                            result.ocr_packs.push_back({entry.metadata.id, std::move(label)});
                        }
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Managed OCR pack discovery encountered an unexpected local error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Managed OCR pack discovery encountered an unexpected local error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The installed OCR pack listing worker could not be started.");
        }
    }

    void use_selected_ocr_pack() {
        if (busy_) return;
        if (engine_manager_ == nullptr) {
            set_status("Managed OCR packs are unavailable; choose a local tessdata folder instead.");
            return;
        }
        const int selected = pack_choice_->value();
        if (selected < 0 || static_cast<std::size_t>(selected) >= pack_engine_ids_.size()) {
            set_status("Select one installed OCR language pack explicitly.");
            return;
        }
        const std::string engine_id = pack_engine_ids_[static_cast<std::size_t>(selected)];
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Activating the selected managed pack read-only and discovering its local language IDs…");
        try {
            worker_ = std::jthread([this, manager = engine_manager_, engine_id,
                                    token = cancel_source_.get_token()] {
                Completion result;
                result.ocr_pack_activation_completed = true;
                try {
                    if (token.stop_requested()) {
                        result.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                            "Managed OCR pack activation was cancelled."};
                        publish(std::move(result));
                        return;
                    }
                    auto activated = manager->activate(engine_id);
                    if (const auto* error = std::get_if<nudglet::engines::EngineManagerError>(&activated)) {
                        result.error = managed_engine_error(*error);
                        publish(std::move(result));
                        return;
                    }
                    auto activation = std::get<nudglet::engines::EngineActivation>(std::move(activated));
                    const auto lease = activation.as<nudglet::engines::InstalledEngineDirectoryLease>();
                    if (!lease || lease->metadata().id != engine_id ||
                        lease->metadata().kind != nudglet::engines::EngineKind::ocr_language_pack) {
                        result.error = nudglet::OperationError{nudglet::OperationErrorCode::permission_denied,
                            "The selected engine did not provide a valid read-only OCR pack directory lease."};
                        publish(std::move(result));
                        return;
                    }
                    auto directory = resolve_screen_to_table_language_pack_directory(*lease);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&directory)) {
                        result.error = *error;
                        publish(std::move(result));
                        return;
                    }
                    const auto tessdata_directory = std::get<std::filesystem::path>(std::move(directory));
                    auto languages = nudglet::platform::ScreenTableLocalOcrProvider::discover_languages(
                        tessdata_directory, {}, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&languages)) {
                        result.error = *error;
                        publish(std::move(result));
                        return;
                    }
                    const auto availability = std::get<
                        nudglet::workers::TesseractOcrWorkerAvailability>(std::move(languages));
                    if (!availability.tessdata_directory_available ||
                        availability.installed_languages.empty()) {
                        result.error = nudglet::OperationError{nudglet::OperationErrorCode::not_found,
                            "The selected managed pack has no usable local Tesseract language data."};
                        publish(std::move(result));
                        return;
                    }
                    result.available_languages = availability.installed_languages;
                    result.tessdata_directory = tessdata_directory;
                    result.ocr_activation = std::move(activation);
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Managed OCR activation encountered an unexpected local error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Managed OCR activation encountered an unexpected local error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The managed OCR activation worker could not be started.");
        }
    }

    void choose_tessdata() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_tessdata_directory(error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        ocr_provider_.reset();
        if (managed_tessdata_directory_.empty() ||
            selected->lexically_normal() != managed_tessdata_directory_) {
            ocr_activation_.reset();
            managed_tessdata_directory_.clear();
        }
        tessdata_directory_ = *selected;
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Discovering local Tesseract language IDs…");
        const auto directory = tessdata_directory_;
        try {
            worker_ = std::jthread([this, directory, token = cancel_source_.get_token()] {
                Completion result;
                result.ocr_discovery_completed = true;
                try {
                    auto available = nudglet::platform::ScreenTableLocalOcrProvider::discover_languages(
                        directory, {}, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&available)) {
                        result.error = *error;
                    } else {
                        result.available_languages = std::get<
                            nudglet::workers::TesseractOcrWorkerAvailability>(std::move(available)).installed_languages;
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Local Tesseract language discovery encountered an unexpected error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "Local Tesseract language discovery encountered an unexpected error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The local language discovery worker could not be started.");
        }
    }

    void configure_ocr() {
        if (busy_) return;
        if (tessdata_directory_.empty()) {
            set_status("Choose a local tessdata folder before enabling OCR.");
            return;
        }
        const auto languages = parse_language_ids(languages_->value());
        if (languages.empty()) {
            set_status("Enter one to sixteen exact language IDs separated by commas.");
            return;
        }
        const auto tessdata = tessdata_directory_;
        busy_ = true;
        start_polling();
        cancel_source_ = std::stop_source{};
        cancel_button_->activate();
        set_status("Checking selected local Tesseract languages…");
        try {
            worker_ = std::jthread([this, tessdata, languages, token = cancel_source_.get_token()] {
                Completion result;
                result.ocr_setup_completed = true;
                try {
                    nudglet::platform::ScreenTableLocalOcrOptions options;
                    options.tessdata_directory = tessdata;
                    options.selected_languages = languages;
                    auto configured = nudglet::platform::ScreenTableLocalOcrProvider::create(
                        std::move(options), token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&configured)) {
                        result.error = *error;
                    } else {
                        result.ocr_provider = std::get<
                            std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider>>(
                                std::move(configured));
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The local OCR setup encountered an unexpected error."};
                } catch (...) {
                    result.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                        "The local OCR setup encountered an unexpected error."};
                }
                publish(std::move(result));
            });
        } catch (const std::exception&) {
            busy_ = false;
            cancel_button_->deactivate();
            set_status("The local OCR setup worker could not be started.");
        }
    }

    void publish(Completion result) {
        std::lock_guard lock(completion_mutex_);
        completion_ = std::move(result);
    }

    void poll_completion() {
        std::optional<Completion> result;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) result = std::move(completion_);
            completion_.reset();
        }
        if (!result) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        cancel_button_->deactivate();
        if (result->error) {
            set_status(bounded_error_text(result->image_loaded ? "Image decode" :
                                          result->ocr_pack_activation_completed ? "Managed OCR pack activation" :
                                          result->ocr_pack_list_completed ? "Managed OCR pack discovery" :
                                          result->ocr_discovery_completed ? "Language discovery" :
                                          result->ocr_setup_completed ? "Local OCR setup" : "Table analysis",
                                          *result->error));
            return;
        }
        if (result->ocr_pack_list_completed) {
            pack_choice_->clear();
            pack_engine_ids_.clear();
            for (const auto& pack : result->ocr_packs) {
                pack_choice_->add(pack.display_label.c_str());
                pack_engine_ids_.push_back(pack.engine_id);
            }
            if (pack_engine_ids_.size() == 1U) {
                pack_choice_->value(0);
                use_pack_button_->activate();
                set_status("One installed OCR language pack is available. Select it and activate it explicitly.");
            } else if (pack_engine_ids_.empty()) {
                pack_choice_->value(-1);
                use_pack_button_->deactivate();
                set_status("No installed OCR language packs were found. Choose a local tessdata folder instead.");
            } else {
                pack_choice_->value(-1);
                use_pack_button_->activate();
                set_status("Multiple OCR language packs are installed. Choose one explicitly before activation.");
            }
            return;
        }
        if (result->ocr_pack_activation_completed) {
            if (result->available_languages.empty() || !result->ocr_activation ||
                result->tessdata_directory.empty()) {
                set_status("The selected managed pack contains no usable Tesseract language IDs.");
                return;
            }
            ocr_provider_.reset();
            ocr_activation_ = std::move(result->ocr_activation);
            managed_tessdata_directory_ = result->tessdata_directory;
            tessdata_directory_ = managed_tessdata_directory_;
            languages_->value("");
            if (std::find(result->available_languages.begin(), result->available_languages.end(), "eng") !=
                result->available_languages.end()) {
                languages_->value("eng");
            }
            std::string text("Installed languages in the selected managed OCR pack:\n");
            for (const auto& language : result->available_languages) {
                text.append("• ").append(language).push_back('\n');
            }
            text.append("\nChoose exact language IDs, then enable local OCR. The pack remains leased while this workspace uses it.");
            details_->value(text.c_str());
            set_status("Managed pack activated read-only. Select language IDs and enable local OCR.");
            return;
        }
        if (result->ocr_discovery_completed) {
            if (result->available_languages.empty()) {
                details_->value("No installed Tesseract language IDs were reported for the selected local folder.");
                set_status("No local language models were found in that folder.");
                return;
            }
            std::string text("Installed local Tesseract language IDs:\n");
            for (const auto& language : result->available_languages) {
                text.append("• ").append(language).push_back('\n');
            }
            text.append("\nEnter one or more exact IDs, comma-separated, then enable local OCR.");
            details_->value(text.c_str());
            if (std::find(result->available_languages.begin(), result->available_languages.end(), "eng") !=
                result->available_languages.end()) languages_->value("eng");
            else languages_->value("");
            set_status("Choose installed language IDs and enable OCR.");
            return;
        }
        if (result->ocr_setup_completed) {
            ocr_provider_ = std::move(result->ocr_provider);
            if (ocr_provider_) {
                std::string message("Local OCR ready (Tesseract ");
                message.append(ocr_provider_->availability().tesseract_version).append("; ");
                const auto& selected_languages = ocr_provider_->selected_languages();
                for (std::size_t index = 0U; index < selected_languages.size(); ++index) {
                    if (index != 0U) message.append(", ");
                    message.append(selected_languages[index]);
                }
                message.append("). Models are used only on this device.");
                set_status(message);
            }
            return;
        }
        if (result->image_loaded) {
            image_ = std::move(result->image);
            image_path_ = std::move(result->path);
            report_.reset();
            cells_->clear();
            edit_->value("");
            details_->value("");
            export_preview_->value("");
            selected_region_ = {0U, 0U, image_->width, image_->height};
            crop_canvas_->set_image(image_);
            crop_canvas_->set_region(selected_region_);
            update_region_label(selected_region_);
            set_status("Image ready. Drag around the table, then analyze the crop.");
            return;
        }
        if (result->report) {
            image_ = std::move(result->image);
            selected_region_ = result->region;
            crop_canvas_->set_region(selected_region_);
            report_ = std::move(result->report);
            refresh_review();
            set_status("Review every detected cell and finding before exporting.");
        }
    }

    void refresh_review() {
        cells_->clear();
        if (!report_) return;
        for (const auto& cell : report_->cells) cells_->add(cell_browser_label(cell).c_str());
        update_header_choice();
        details_->value(report_details(*report_).c_str());
        edit_button_->activate();
        header_choice_->activate();
        export_preview_->value("");
        if (!report_->cells.empty()) {
            cells_->value(1);
            select_cell();
        } else {
            edit_->value("");
            edit_button_->deactivate();
        }
    }

    void update_header_choice() {
        header_choice_->clear();
        header_choice_->add("No header row");
        if (!report_) return;
        for (std::size_t row = 1U; row <= report_->row_count; ++row) {
            const auto label = "Row " + std::to_string(row);
            header_choice_->add(label.c_str());
        }
        if (report_->header_row_candidate && *report_->header_row_candidate <= report_->row_count) {
            header_choice_->value(static_cast<int>(*report_->header_row_candidate));
        } else {
            header_choice_->value(0);
        }
    }

    void select_cell() {
        if (!report_) return;
        const int selected = cells_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > report_->cells.size()) return;
        const auto& cell = report_->cells[static_cast<std::size_t>(selected - 1)];
        edit_->value(cell.text.c_str());
    }

    void apply_edit() {
        if (busy_) return;
        if (!report_) return;
        const int selected = cells_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > report_->cells.size()) {
            set_status("Select a detected cell before editing.");
            return;
        }
        const auto& cell = report_->cells[static_cast<std::size_t>(selected - 1)];
        const auto edited = nudglet::diagnostics::edit_screen_table_cell(
            *report_, cell.row, cell.column, std::string(edit_->value()));
        if (const auto* error = std::get_if<nudglet::OperationError>(&edited)) {
            set_status(bounded_error_text("Cell edit", *error));
            return;
        }
        refresh_review();
        cells_->value(selected);
        select_cell();
        set_status("Cell edited in memory. The screenshot and source file are unchanged.");
    }

    void choose_header() {
        if (busy_) return;
        if (!report_) return;
        const int selection = header_choice_->value();
        const std::optional<std::size_t> row = selection <= 0
            ? std::nullopt : std::optional<std::size_t>(static_cast<std::size_t>(selection));
        const auto changed = nudglet::diagnostics::set_screen_table_header_row(*report_, row);
        if (const auto* error = std::get_if<nudglet::OperationError>(&changed)) {
            set_status(bounded_error_text("Header selection", *error));
            return;
        }
        refresh_review();
        set_status("Header selection updated in the editable table.");
    }

    [[nodiscard]] std::optional<std::string> export_contents() {
        if (!report_) { set_status("Analyze a crop before exporting."); return std::nullopt; }
        const auto selected = export_format_->value();
        const auto format = selected == 1 ? ScreenTableExportFormat::tsv
                            : selected == 2 ? ScreenTableExportFormat::json
                                            : ScreenTableExportFormat::csv;
        const auto result = nudglet::diagnostics::export_screen_table(*report_, format);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            set_status(bounded_error_text("Table export", *error));
            return std::nullopt;
        }
        return std::get<std::string>(result);
    }

    void preview_export() {
        if (busy_) return;
        const auto contents = export_contents();
        if (!contents) return;
        const std::string display = contents->size() <= kMaximumPreviewBytes
            ? *contents : contents->substr(0U, kMaximumPreviewBytes) + "\n[Preview truncated at 1 MiB; saved output uses the complete bounded export.]\n";
        export_preview_->value(display.c_str());
        set_status("Export preview generated from the current edited table.");
    }

    void save_export() {
        if (busy_) return;
        const auto contents = export_contents();
        if (!contents) return;
        const char* extension = export_format_->value() == 1 ? "tsv" : export_format_->value() == 2 ? "json" : "csv";
        Fl_Native_File_Chooser chooser;
        chooser.title("Save table export as a new file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(Fl_Native_File_Chooser::NEW_FOLDER);
        const std::string filter = std::string("Table export\t*.") + extension;
        chooser.filter(filter.c_str());
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local save dialog could not open.");
            return;
        }
        const char* selected_path = chooser.filename();
        if (selected_path == nullptr || selected_path[0] == '\0') return;
        std::string path_text(selected_path);
        if (path_text.size() > kMaximumPathBytes) { set_status("The selected output path is too long."); return; }
        std::filesystem::path path;
        try { path = std::filesystem::u8path(path_text); }
        catch (const std::exception&) { set_status("The selected output path is not valid UTF-8."); return; }
        const std::string expected_extension = std::string(".") + extension;
        if (path.extension().empty()) {
            path += expected_extension;
        } else {
            auto actual_extension = path.extension().string();
            std::transform(actual_extension.begin(), actual_extension.end(), actual_extension.begin(),
                [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
            if (actual_extension != expected_extension) {
                set_status(std::string("Choose a filename ending in ") + expected_extension + ".");
                return;
            }
        }
        std::string error;
        if (!write_exclusive(path, *contents, error)) { set_status(error); return; }
        set_status("Export saved as a new file. Existing files are never replaced.");
    }

    void update_region_label(ScreenTableRect region) {
        selected_region_ = region;
        std::string label;
        if (!image_) label = "Crop: no image selected";
        else {
            label = "Crop in image pixels: X " + std::to_string(region.x) + "  Y " +
                std::to_string(region.y) + "  Width " + std::to_string(region.width) +
                "  Height " + std::to_string(region.height);
        }
        copy_label(region_label_, label);
    }

    void set_status(std::string_view message) { copy_label(status_, message); }

    Fl_Tabs* parent_{};
    nudglet::engines::EngineManager* engine_manager_{};
    Fl_Group* page_{};
    CropCanvas* crop_canvas_{};
    Fl_Box* status_{};
    Fl_Box* region_label_{};
    Fl_Multiline_Input* details_{};
    Fl_Browser* cells_{};
    Fl_Input* edit_{};
    Fl_Button* edit_button_{};
    Fl_Button* cancel_button_{};
    Fl_Choice* header_choice_{};
    Fl_Choice* export_format_{};
    Fl_Choice* pack_choice_{};
    Fl_Button* use_pack_button_{};
    Fl_Multiline_Input* export_preview_{};
    Fl_Input* languages_{};
    std::array<ActionContext, 13U> contexts_{};
    std::vector<std::string> pack_engine_ids_;

    std::shared_ptr<DecodedRasterImage> image_;
    std::filesystem::path image_path_;
    std::filesystem::path tessdata_directory_;
    std::filesystem::path managed_tessdata_directory_;
    std::optional<nudglet::engines::EngineActivation> ocr_activation_;
    std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider> ocr_provider_;
    std::optional<ScreenTableReport> report_;
    ScreenTableRect selected_region_{};
    std::jthread worker_;
    std::stop_source cancel_source_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool polling_{};
};

ScreenToTableWorkspace::ScreenToTableWorkspace(
    Fl_Tabs& parent_tabs, ScreenToTableWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, dependencies)) {}

ScreenToTableWorkspace::~ScreenToTableWorkspace() = default;

} // namespace nudglet::desktop
