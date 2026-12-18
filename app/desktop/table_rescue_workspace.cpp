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

#include "table_rescue_workspace.h"
#include "table_rescue_raster_adapter.h"
#include "screen_to_table_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/platform/screen_table_tesseract_ocr.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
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
#include <cerrno>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <exception>
#include <filesystem>
#include <functional>
#include <iterator>
#include <limits>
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

namespace diag = nudglet::diagnostics;
using diag::DecodedRasterImage;
using diag::TableRescueCandidate;
using diag::TableRescueExportFormat;
using diag::TableRescueNumericConvention;
using diag::TableRescueReport;
using diag::TableRescueSourceKind;

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumRenderedCells = 10'000U;
constexpr std::size_t kMaximumEditBytes = 64U << 10U;
constexpr double kPollSeconds = 0.10;

enum class Action { choose_source, analyze, cancel, use_full_region, select_candidate, select_cell,
                    apply_edit, header_changed, numeric_changed, preview_export, save_export,
                    choose_ocr_data, configure_ocr, clear_source, refresh_ocr_packs, use_ocr_pack };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct ReadResult {
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
    std::optional<nudglet::OperationError> error;
};

struct Completion {
    std::shared_ptr<const std::vector<std::uint8_t>> source_bytes;
    std::shared_ptr<const DecodedRasterImage> image;
    std::filesystem::path path;
    std::optional<TableRescueReport> report;
    std::optional<nudglet::OperationError> error;
    std::string status;
    bool load_completed{};
    bool ocr_discovery_completed{};
    bool ocr_setup_completed{};
    std::vector<std::string> available_ocr_languages;
    std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider> ocr_provider;
    struct OcrPackOption {
        std::string engine_id;
        std::string display_label;
    };
    std::vector<OcrPackOption> ocr_packs;
    std::optional<nudglet::engines::EngineActivation> ocr_activation;
    std::filesystem::path tessdata_directory;
    bool ocr_pack_list_completed{};
    bool ocr_pack_activation_completed{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

void secure_erase(std::vector<std::uint8_t>& value) noexcept {
    volatile std::uint8_t* bytes = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = 0U;
    value.clear();
}

void secure_erase(std::string& value) noexcept {
    volatile char* bytes = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = '\0';
    value.clear();
}

[[nodiscard]] std::shared_ptr<std::vector<std::uint8_t>> make_sensitive_byte_buffer() {
    return {new std::vector<std::uint8_t>(), [](std::vector<std::uint8_t>* value) noexcept {
        if (value == nullptr) return;
        secure_erase(*value);
        delete value;
    }};
}

[[nodiscard]] std::shared_ptr<const DecodedRasterImage> make_sensitive_raster(
    DecodedRasterImage value) {
    return {new DecodedRasterImage(std::move(value)), [](const DecodedRasterImage* image) noexcept {
        if (image == nullptr) return;
        auto* mutable_image = const_cast<DecodedRasterImage*>(image);
        secure_erase(mutable_image->rgb24);
        secure_erase(mutable_image->alpha8);
        delete image;
    }};
}

void secure_erase(TableRescueReport& report) noexcept {
    secure_erase(report.confidence_formula);
    for (auto& note : report.unsupported_coverage) secure_erase(note);
    for (auto& candidate : report.candidates) {
        secure_erase(candidate.source_reference);
        for (auto& cell : candidate.cells) {
            secure_erase(cell.source_display_text);
            secure_erase(cell.editable_text);
            secure_erase(cell.interpretation_explanation);
            if (cell.canonical_numeric) secure_erase(*cell.canonical_numeric);
        }
        for (auto& merge : candidate.merged_cell_candidates) secure_erase(merge.explanation);
        for (auto& issue : candidate.issues) secure_erase(issue.explanation);
    }
}

void secure_erase(std::optional<TableRescueReport>& report) noexcept {
    if (report) secure_erase(*report);
    report.reset();
}

[[nodiscard]] std::string bounded_error_text(std::string_view operation,
                                              const nudglet::OperationError& error) {
    std::string result(operation);
    result.append(" could not complete (").append(nudglet::to_string(error.code)).append("): ")
        .append(error.message);
    if (result.size() > 8U << 10U) result.resize(8U << 10U);
    return result;
}

[[nodiscard]] nudglet::OperationError managed_ocr_pack_error(
    const nudglet::engines::EngineManagerError& error) {
    std::string message("The local engine manager could not complete the OCR pack request (");
    message.append(nudglet::engines::to_string(error.code)).append(").");
    return {nudglet::OperationErrorCode::io_error, std::move(message)};
}

void set_label(Fl_Widget* widget, std::string_view text) {
    widget->copy_label(std::string(text).c_str());
}

[[nodiscard]] std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n')) text.remove_prefix(1U);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n')) text.remove_suffix(1U);
    return text;
}

[[nodiscard]] std::vector<std::string> parse_ocr_language_ids(std::string_view value) {
    std::vector<std::string> result;
    while (!value.empty()) {
        const auto comma = value.find(',');
        const auto item = trim_ascii(value.substr(0U, comma));
        if (item.empty() || item.size() > 32U || result.size() >= 16U) return {};
        const bool valid = std::all_of(item.begin(), item.end(), [](unsigned char character) {
            return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
                   (character >= '0' && character <= '9') || character == '_' || character == '-';
        });
        if (!valid || std::find(result.begin(), result.end(), item) != result.end()) return {};
        result.emplace_back(item);
        if (comma == std::string_view::npos) break;
        value.remove_prefix(comma + 1U);
        if (value.empty()) return {};
    }
    return result;
}

[[nodiscard]] std::string escaped_cell_text(std::string_view value, std::size_t maximum = 280U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 14U> hidden{{
        {"\xC2\xAD", "\\u00AD"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(value.size() + 32U, maximum + 64U));
    for (std::size_t offset = 0U; offset < value.size() && output.size() < maximum;) {
        const unsigned char byte = static_cast<unsigned char>(value[offset]);
        if (byte == '\n') { output.append("\\n"); ++offset; continue; }
        if (byte == '\r') { output.append("\\r"); ++offset; continue; }
        if (byte == '\t') { output.append("\\t"); ++offset; continue; }
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
            ++offset;
            continue;
        }
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (value.size() - offset >= sequence.size() && value.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (!escaped) output.push_back(value[offset++]);
    }
    if (output.size() >= maximum && value.size() > output.size()) output.append("…");
    return output;
}

[[nodiscard]] std::string utf8_filename(const std::filesystem::path& path) {
    const auto value = path.filename().u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

[[nodiscard]] bool is_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    return GetDriveTypeW(root.c_str()) != DRIVE_FIXED && GetDriveTypeW(root.c_str()) != DRIVE_REMOVABLE;
#else
    (void)path;
    // Portable C++ has no reliable way to distinguish a local mount from a network mount.
    return false;
#endif
}

[[nodiscard]] ReadResult read_ordinary_source(const std::filesystem::path& path,
                                               std::size_t maximum_bytes,
                                               std::stop_token cancellation) {
    ReadResult result;
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                  "The selected path exceeds the 16 KiB path limit.");
        return result;
    }
    if (is_remote_or_unclassified(path)) {
        result.error = make_error(nudglet::OperationErrorCode::unsupported,
                                  "Network and unclassified Windows drives are not opened; choose a local drive.");
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = make_error(nudglet::OperationErrorCode::io_error,
                                  "The selected local file could not be opened.");
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U && GetFileSizeEx(file, &size) != 0 &&
        size.QuadPart > 0 && static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                  "Choose an ordinary nonempty source within the fixed byte limit.");
        return result;
    }
    auto bytes = make_sensitive_byte_buffer();
    bytes->reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::uint8_t, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.error = make_error(nudglet::OperationErrorCode::cancelled, "Source loading was cancelled.");
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.error = make_error(nudglet::OperationErrorCode::io_error,
                                      "The selected source could not be read completely.");
            return result;
        }
        if (count == 0U) break;
        if (count > maximum_bytes - bytes->size()) {
            CloseHandle(file);
            result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                      "The source grew beyond the fixed byte limit while it was read.");
            return result;
        }
        bytes->insert(bytes->end(), chunk.begin(),
                      chunk.begin() + static_cast<std::ptrdiff_t>(count));
    }
    CloseHandle(file);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) {
        result.error = make_error(nudglet::OperationErrorCode::io_error,
                                  "The selected source could not be opened without following a symbolic link.");
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > maximum_bytes) {
        ::close(file);
        result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                  "Choose an ordinary nonempty source within the fixed byte limit.");
        return result;
    }
    auto bytes = make_sensitive_byte_buffer();
    bytes->reserve(static_cast<std::size_t>(information.st_size));
    std::array<std::uint8_t, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            result.error = make_error(nudglet::OperationErrorCode::cancelled, "Source loading was cancelled.");
            return result;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(file);
            result.error = make_error(nudglet::OperationErrorCode::io_error,
                                      "The selected source could not be read completely.");
            return result;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - bytes->size()) {
            ::close(file);
            result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                      "The source grew beyond the fixed byte limit while it was read.");
            return result;
        }
        bytes->insert(bytes->end(), chunk.begin(),
                      chunk.begin() + static_cast<std::ptrdiff_t>(amount));
    }
    ::close(file);
#endif
    if (bytes->empty()) {
        result.error = make_error(nudglet::OperationErrorCode::invalid_input, "The selected source is empty.");
        return result;
    }
    result.bytes = std::move(bytes);
    return result;
}

[[nodiscard]] bool is_pdf_path(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char byte) {
        return static_cast<char>(std::tolower(byte));
    });
    return extension == ".pdf";
}

[[nodiscard]] std::optional<std::filesystem::path> choose_source(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open a local PDF or table image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.filter("PDF and images\t*.pdf\n*.png\n*.jpg\n*.jpeg\n*.bmp\n*.tif\n*.tiff\n*.webp\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local source picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The selected source path exceeds the supported path length.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(path_text);
        const auto extension = path.extension().string();
        if (is_pdf_path(path)) return path;
        std::string lower = extension;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char byte) {
            return static_cast<char>(std::tolower(byte));
        });
        if (lower == ".png" || lower == ".jpg" || lower == ".jpeg" || lower == ".bmp" ||
            lower == ".tif" || lower == ".tiff" || lower == ".webp") return path;
        error = "Choose a PDF, PNG, JPEG, BMP, TIFF, or WebP source.";
    } catch (const std::exception&) {
        error = "The selected source path could not be represented as UTF-8.";
    }
    return std::nullopt;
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

constexpr char kRescueKeyboardHint[] =
    "Arrows move corner (Shift=10)  N next  Enter apply  Esc cancel";

class SourceCanvas final : public Fl_Widget {
public:
    using ChangeCallback = std::function<void(diag::ScreenTableRect)>;

    SourceCanvas(int x, int y, int w, int h, ChangeCallback on_change)
        : Fl_Widget(x, y, w, h), on_change_(std::move(on_change)) {
        box(FL_DOWN_BOX);
        set_visible_focus();
    }

    void set_image(std::shared_ptr<const DecodedRasterImage> image) {
        image_ = std::move(image);
        rgb_image_.reset();
        if (image_ && !image_->rgb24.empty()) {
            rgb_image_ = std::make_unique<Fl_RGB_Image>(image_->rgb24.data(),
                static_cast<int>(image_->width), static_cast<int>(image_->height), 3,
                static_cast<int>(image_->row_stride));
        }
        if (image_) set_region({0U, 0U, image_->width, image_->height});
        else region_ = {};
        redraw();
    }

    void use_full_image() {
        if (!image_) return;
        set_region({0U, 0U, image_->width, image_->height});
        if (on_change_) on_change_(region_);
    }

    [[nodiscard]] diag::ScreenTableRect region() const noexcept { return region_; }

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
            if (Fl::event_button() != FL_LEFT_MOUSE || Fl::event_x() < bounds[0] ||
                Fl::event_y() < bounds[1] || Fl::event_x() >= bounds[0] + bounds[2] ||
                Fl::event_y() >= bounds[1] + bounds[3]) return 0;
            keyboard_edit_active_ = false;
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
            fl_font(FL_HELVETICA, 13);
            fl_draw("Choose a local raster image to preview and select its table region",
                    x() + 12, y() + h() / 2, w() - 24, 30, FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
            draw_keyboard_hint(*this, kRescueKeyboardHint);
            if (Fl::focus() == this) draw_focus();
            return;
        }
        const auto bounds = image_bounds();
        rgb_image_->draw(bounds[0], bounds[1], bounds[2], bounds[3]);
        if (region_.width == 0U || region_.height == 0U) {
            draw_keyboard_hint(*this, kRescueKeyboardHint);
            if (Fl::focus() == this) draw_focus();
            return;
        }
        const double sx = static_cast<double>(bounds[2]) / image_->width;
        const double sy = static_cast<double>(bounds[3]) / image_->height;
        const int left = bounds[0] + static_cast<int>(static_cast<double>(region_.x) * sx);
        const int top = bounds[1] + static_cast<int>(static_cast<double>(region_.y) * sy);
        const int width = std::max(1, static_cast<int>(static_cast<double>(region_.width) * sx));
        const int height = std::max(1, static_cast<int>(static_cast<double>(region_.height) * sy));
        fl_color(FL_RED);
        fl_line_style(FL_SOLID, 2);
        fl_rect(left, top, width, height);
        fl_line_style(0);
        draw_active_corner(bounds);
        draw_keyboard_hint(*this, kRescueKeyboardHint);
        if (Fl::focus() == this) draw_focus();
    }

private:
    void set_region(diag::ScreenTableRect region) {
        region_ = region;
        dragging_ = false;
        keyboard_edit_active_ = false;
        active_corner_ = -1;
        redraw();
        if (on_change_) on_change_(region_);
    }

    [[nodiscard]] std::array<int, 4U> image_bounds() const noexcept {
        constexpr int inset = 8;
        const int available_w = std::max(1, w() - inset * 2);
        const int available_h = std::max(1, h() - inset * 2);
        if (!image_ || image_->width == 0U || image_->height == 0U)
            return {x() + inset, y() + inset, available_w, available_h};
        const double scale = std::min(static_cast<double>(available_w) / image_->width,
                                      static_cast<double>(available_h) / image_->height);
        const int draw_w = std::max(1, static_cast<int>(image_->width * scale));
        const int draw_h = std::max(1, static_cast<int>(image_->height * scale));
        return {x() + (w() - draw_w) / 2, y() + (h() - draw_h) / 2, draw_w, draw_h};
    }

    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> image_point(
        int mouse_x, int mouse_y, const std::array<int, 4U>& bounds) const noexcept {
        const double rx = static_cast<double>(mouse_x - bounds[0]) / bounds[2];
        const double ry = static_cast<double>(mouse_y - bounds[1]) / bounds[3];
        const auto px = static_cast<std::uint32_t>(std::clamp(rx, 0.0, 1.0) * image_->width);
        const auto py = static_cast<std::uint32_t>(std::clamp(ry, 0.0, 1.0) * image_->height);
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
        const double sx = static_cast<double>(bounds[2]) / static_cast<double>(image_->width);
        const double sy = static_cast<double>(bounds[3]) / static_cast<double>(image_->height);
        const int x0 = bounds[0] + static_cast<int>(static_cast<double>(region_.x) * sx);
        const int y0 = bounds[1] + static_cast<int>(static_cast<double>(region_.y) * sy);
        const int x1 = bounds[0] + static_cast<int>(
            static_cast<double>(region_.x + region_.width - 1U) * sx);
        const int y1 = bounds[1] + static_cast<int>(
            static_cast<double>(region_.y + region_.height - 1U) * sy);
        const int cx = (active_corner_ == 0 || active_corner_ == 3) ? x0 : x1;
        const int cy = (active_corner_ == 0 || active_corner_ == 1) ? y0 : y1;
        fl_color(fl_rgb_color(255U, 140U, 0U));
        fl_rectf(cx - 4, cy - 4, 8, 8);
    }

    std::shared_ptr<const DecodedRasterImage> image_;
    std::unique_ptr<Fl_RGB_Image> rgb_image_;
    ChangeCallback on_change_;
    std::pair<std::uint32_t, std::uint32_t> drag_start_{};
    diag::ScreenTableRect region_{};
    diag::ScreenTableRect saved_region_{};
    int active_corner_{-1};
    int saved_active_corner_{-1};
    bool keyboard_edit_active_{};
    bool dragging_{};
};

[[nodiscard]] std::string candidate_label(const TableRescueCandidate& candidate) {
    std::string label;
    label.reserve(120U);
    label.append("#").append(std::to_string(candidate.rank)).append("  ")
        .append(std::to_string(candidate.row_count)).append(" × ")
        .append(std::to_string(candidate.column_count)).append("  Score ");
    const int score = static_cast<int>(candidate.confidence_score * 100.0 + 0.5);
    label.append(std::to_string(score)).append("/100  ");
    if (candidate.page_number != 0U) label.append("Page ").append(std::to_string(candidate.page_number));
    else label.append(diag::to_string(candidate.source_kind));
    return label;
}

[[nodiscard]] std::string cell_label(const diag::TableRescueCell& cell) {
    std::string label;
    if (cell.header) label.append("[Header] ");
    if (cell.merged_cell_candidate) label.append("[Merge?] ");
    if (cell.edited) label.append("[Edited] ");
    if (!cell.source_present) label.append("[Padded] ");
    label.append("R").append(std::to_string(cell.row)).append(" C")
        .append(std::to_string(cell.column)).append("  ")
        .append(cell.editable_text.empty() ? "[empty]" : escaped_cell_text(cell.editable_text));
    return label;
}

[[nodiscard]] std::string candidate_details(const TableRescueReport& report,
                                             const TableRescueCandidate& candidate) {
    std::string result;
    result.reserve(std::min<std::size_t>(candidate.issues.size() * 180U +
        candidate.merged_cell_candidates.size() * 130U + 2'048U, kMaximumDisplayBytes));
    const auto append_line = [&result](std::string_view text) {
        if (result.size() < kMaximumDisplayBytes) result.append(text).push_back('\n');
    };
    append_line("Table Rescue is a ranked review aid. Its score is a structural heuristic, not a probability.");
    result.append("Source: ").append(escaped_cell_text(candidate.source_reference, 512U)).push_back('\n');
    result.append("Kind: ").append(diag::to_string(candidate.source_kind));
    if (candidate.page_number != 0U) result.append("; page ").append(std::to_string(candidate.page_number));
    result.push_back('\n');
    double left = std::numeric_limits<double>::max();
    double top = std::numeric_limits<double>::max();
    double right = std::numeric_limits<double>::lowest();
    double bottom = std::numeric_limits<double>::lowest();
    std::size_t bounded_cells = 0U;
    for (const auto& cell : candidate.cells) {
        if (!cell.source_bounds) continue;
        const auto& bounds = *cell.source_bounds;
        if (!std::isfinite(bounds.x) || !std::isfinite(bounds.y) ||
            !std::isfinite(bounds.width) || !std::isfinite(bounds.height) ||
            bounds.width <= 0.0 || bounds.height <= 0.0) continue;
        left = std::min(left, bounds.x);
        top = std::min(top, bounds.y);
        right = std::max(right, bounds.x + bounds.width);
        bottom = std::max(bottom, bounds.y + bounds.height);
        ++bounded_cells;
    }
    const auto geometry_unit = candidate.source_kind == TableRescueSourceKind::pdf_document
        ? "PDF points" : "full-image pixels";
    result.append("Source geometry: ").append(std::to_string(bounded_cells)).append(" of ")
        .append(std::to_string(candidate.cells.size())).append(" cells have source bounds in ")
        .append(geometry_unit).append(". ");
    if (bounded_cells > 0U && std::isfinite(right) && std::isfinite(bottom)) {
        result.append("Observed table extent x=").append(std::to_string(left))
            .append(", y=").append(std::to_string(top))
            .append(", width=").append(std::to_string(right - left))
            .append(", height=").append(std::to_string(bottom - top)).push_back('\n');
    } else {
        result.append("No source-coordinate extent was supplied by the evidence provider.\n");
    }
    result.append("Rank ").append(std::to_string(candidate.rank)).append(" of ")
        .append(std::to_string(report.candidates.size())).append("; score ")
        .append(std::to_string(static_cast<int>(candidate.confidence_score * 100.0 + 0.5))).append("/100\n");
    result.append("Components: provider ").append(std::to_string(static_cast<int>(candidate.provider_confidence_component * 100.0)))
        .append("%, boundaries ").append(std::to_string(static_cast<int>(candidate.boundary_confidence_component * 100.0)))
        .append("%, coverage ").append(std::to_string(static_cast<int>(candidate.boundary_coverage_component * 100.0)))
        .append("%, structure ").append(std::to_string(static_cast<int>(candidate.structural_completeness_component * 100.0)))
        .append("%, shape ").append(std::to_string(static_cast<int>(candidate.table_shape_component * 100.0))).append("%\n");
    result.append("Numeric convention: ").append(diag::to_string(candidate.numeric_convention)).push_back('\n');
    result.append("Cells received: ").append(std::to_string(report.source_cells_received))
        .append("; normalized: ").append(std::to_string(report.normalized_cells)).push_back('\n');

    if (!candidate.merged_cell_candidates.empty()) {
        result.append("\nPossible merged cells — review only; a ragged extraction can have the same shape:\n");
        for (const auto& merge : candidate.merged_cell_candidates) {
            if (result.size() >= kMaximumDisplayBytes) break;
            result.append("• Rows ").append(std::to_string(merge.first_row)).append("–")
                .append(std::to_string(merge.last_row)).append(", columns ")
                .append(std::to_string(merge.first_column)).append("–")
                .append(std::to_string(merge.last_column)).append(" (confidence ")
                .append(std::to_string(static_cast<int>(merge.confidence * 100.0))).append("%): ")
                .append(escaped_cell_text(merge.explanation, 300U)).push_back('\n');
        }
    }
    if (!candidate.issues.empty()) {
        result.append("\nIssues and review caveats:\n");
        for (const auto& issue : candidate.issues) {
            if (result.size() >= kMaximumDisplayBytes) break;
            result.append(issue.severity == diag::TableRescueIssueSeverity::warning ? "• Warning: " : "• Note: ")
                .append(escaped_cell_text(issue.explanation, 600U));
            if (issue.row) result.append(" (row ").append(std::to_string(*issue.row)).append(")");
            if (issue.column) result.append(" (column ").append(std::to_string(*issue.column)).append(")");
            result.push_back('\n');
        }
    }
    if (!report.unsupported_coverage.empty()) {
        result.append("\nCoverage limits:\n");
        for (const auto& note : report.unsupported_coverage) {
            if (result.size() >= kMaximumDisplayBytes) break;
            result.append("• ").append(escaped_cell_text(note, 700U)).push_back('\n');
        }
    }
    if (report.issues_truncated || report.merge_candidates_truncated) {
        result.append("\nSome provider issues or merge candidates were omitted at the configured safety limit.\n");
    }
    if (result.size() > kMaximumDisplayBytes) {
        result.resize(kMaximumDisplayBytes - 64U);
        result.append("\n[Details shortened at the 1 MiB display limit.]\n");
    }
    return result;
}

[[nodiscard]] std::vector<std::pair<std::string_view, TableRescueNumericConvention>>
numeric_conventions() {
    return {
        {"Automatic — ambiguous values stay marked", TableRescueNumericConvention::automatic},
        {"Decimal point, grouping comma", TableRescueNumericConvention::decimal_point_group_comma},
        {"Decimal comma, grouping point", TableRescueNumericConvention::decimal_comma_group_point},
        {"Decimal point, grouping space", TableRescueNumericConvention::decimal_point_group_space},
        {"Decimal comma, grouping space", TableRescueNumericConvention::decimal_comma_group_space},
        {"Decimal point, no grouping", TableRescueNumericConvention::decimal_point_no_grouping},
        {"Decimal comma, no grouping", TableRescueNumericConvention::decimal_comma_no_grouping},
    };
}

[[nodiscard]] bool write_new_and_verify(const std::filesystem::path& path, std::string_view content,
                                         std::string& error) {
#if defined(_WIN32)
    const int fd = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                          _S_IREAD | _S_IWRITE);
#else
    const int fd = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
#endif
    if (fd < 0) {
        error = errno == EEXIST ? "That output already exists; choose a new filename."
                                : "A new output file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < content.size()) {
        const auto amount = std::min<std::size_t>(content.size() - offset,
                                                  static_cast<std::size_t>(INT_MAX));
#if defined(_WIN32)
        const int count = _write(fd, content.data() + offset, static_cast<unsigned int>(amount));
#else
        const auto count = ::write(fd, content.data() + offset, amount);
#endif
        if (count < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (count == 0) { succeeded = false; break; }
        offset += static_cast<std::size_t>(count);
    }
#if defined(_WIN32)
    if (succeeded && _commit(fd) != 0) succeeded = false;
    if (_close(fd) != 0) succeeded = false;
#else
    if (succeeded && ::fsync(fd) != 0) succeeded = false;
    if (::close(fd) != 0) succeeded = false;
#endif
    if (!succeeded) {
        error = "The export could not be fully written and flushed.";
        return false;
    }

#if defined(_WIN32)
    const int check = _wopen(path.c_str(), _O_RDONLY | _O_BINARY);
#else
    const int check = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
#endif
    if (check < 0) {
        error = "The output was written, but could not be reopened safely for byte readback.";
        return false;
    }
    std::array<char, kMaximumReadChunkBytes> buffer{};
    offset = 0U;
    bool matches = true;
    for (;;) {
#if defined(_WIN32)
        const int count = _read(check, buffer.data(), static_cast<unsigned int>(buffer.size()));
#else
        const auto count = ::read(check, buffer.data(), buffer.size());
#endif
        if (count < 0) {
            if (errno == EINTR) continue;
            matches = false;
            break;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > content.size() - std::min(content.size(), offset) ||
            content.substr(offset, amount) != std::string_view(buffer.data(), amount)) {
            matches = false;
            break;
        }
        offset += amount;
    }
#if defined(_WIN32)
    if (_close(check) != 0) matches = false;
#else
    if (::close(check) != 0) matches = false;
#endif
    if (!matches || offset != content.size()) {
        error = "The output was written, but its byte readback did not match the export.";
        return false;
    }
    return true;
}

[[nodiscard]] nudglet::OperationResult<TableRescueRasterAdapterResult>
extract_raster_table_evidence(const diag::TableRescueSourceView& source,
                              diag::ScreenTableRect region,
                              const diag::ScreenTableOcrCallback& ocr,
                              std::size_t maximum_candidates,
                              std::size_t maximum_total_cells,
                              std::stop_token cancellation) {
    return adapt_table_rescue_raster(source, region, ocr, maximum_candidates,
                                     maximum_total_cells, {}, cancellation);
}

} // namespace

class TableRescueWorkspace::Impl final {
public:
    Impl(Fl_Tabs& parent, TableRescueWorkspaceProviders providers)
        : parent_(&parent), providers_(std::move(providers)) {
        build_page();
        if (providers_.engine_manager != nullptr) refresh_ocr_packs();
    }

    ~Impl() {
        if (polling_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        providers_.raster_ocr = {};
        ocr_provider_.reset();
        ocr_activation_.reset();
        if (source_canvas_ != nullptr) source_canvas_->set_image({});
        source_bytes_.reset();
        image_.reset();
        secure_erase(report_);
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
        const int margin = 14;
        const int gap = 14;
        const int left_width = std::max(260, (width - margin * 2 - gap) / 2);
        const int right_x = x + margin + left_width + gap;
        const int right_width = std::max(240, width - (right_x - x) - margin);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Table Rescue");
        page_->begin();

        auto* intro = new Fl_Box(x + margin, y + 10, width - margin * 2, 30,
            "Recover a table from a local PDF or image, review ranked candidates, correct cells and export a new file.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        choose_button_ = new Fl_Button(x + margin, y + 48, 138, 32, "Choose source…");
        choose_button_->tooltip(
            "Select one local PDF or PNG, JPEG, BMP, TIFF, or WebP. PDFs are bounded to 128 MiB; "
            "raster files to 64 MiB and 16 million decoded pixels. Source files are read-only.");
        bind_action(choose_button_, Action::choose_source, 0U);
        clear_source_button_ = new Fl_Button(x + margin + 146, y + 48, 90, 32, "Clear source");
        clear_source_button_->tooltip(
            "Clear the selected source snapshot, decoded pixels, extracted table text, and export preview from this workspace.");
        bind_action(clear_source_button_, Action::clear_source, 13U);
        clear_source_button_->deactivate();
        source_label_ = new Fl_Box(x + margin + 244, y + 48,
                                   std::max(100, width - 2 * margin - 244 - 232 - 10), 32,
                                   "No source selected");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_kind_ = new Fl_Choice(x + width - margin - 232, y + 48, 232, 32, "Image type");
        source_kind_->add("Image report");
        source_kind_->add("Scanned document");
        source_kind_->add("Screenshot");
        source_kind_->value(0);
        source_kind_->tooltip("Classifies raster evidence for the report; it does not change the image.");

        const int ocr_first_width = std::max(72, left_width / 3 - 5);
        const int ocr_second_width = std::max(72, left_width / 3 - 5);
        const int ocr_third_width = std::max(72, left_width - ocr_first_width - ocr_second_width - 12);
        choose_ocr_data_button_ = new Fl_Button(x + margin, y + 84, ocr_first_width, 28,
                                                 "OCR data…");
        bind_action(choose_ocr_data_button_, Action::choose_ocr_data, 11U);
        ocr_languages_ = new Fl_Input(x + margin + ocr_first_width + 6, y + 84,
                                      ocr_second_width, 28, "IDs");
        ocr_languages_->value("eng");
        ocr_languages_->tooltip("Exact installed Tesseract language IDs, comma-separated.");
        configure_ocr_button_ = new Fl_Button(x + margin + ocr_first_width + ocr_second_width + 12,
                                               y + 84, ocr_third_width, 28, "Enable OCR");
        bind_action(configure_ocr_button_, Action::configure_ocr, 12U);
        configure_ocr_button_->deactivate();

        const int pack_choice_width = left_width * 45 / 100;
        const int refresh_packs_width = left_width * 22 / 100;
        const int use_pack_width = left_width - pack_choice_width - refresh_packs_width - 12;
        pack_choice_ = new Fl_Choice(x + margin, y + 116, pack_choice_width, 26, "Managed pack");
        pack_choice_->tooltip("Select one installed local OCR language pack explicitly; multiple packs are never guessed.");
        refresh_ocr_packs_button_ = new Fl_Button(x + margin + pack_choice_width + 6,
                                                   y + 116, refresh_packs_width, 26, "Refresh");
        refresh_ocr_packs_button_->tooltip("Refresh the list of installed local OCR language packs.");
        bind_action(refresh_ocr_packs_button_, Action::refresh_ocr_packs, 14U);
        use_ocr_pack_button_ = new Fl_Button(x + margin + pack_choice_width + refresh_packs_width + 12,
                                              y + 116, use_pack_width, 26, "Use pack");
        use_ocr_pack_button_->tooltip("Activate the explicitly selected installed pack and discover its local languages.");
        bind_action(use_ocr_pack_button_, Action::use_ocr_pack, 15U);
        use_ocr_pack_button_->deactivate();
        if (providers_.engine_manager == nullptr) refresh_ocr_packs_button_->deactivate();

        source_canvas_ = new SourceCanvas(x + margin, y + 152, left_width, 220,
            [this](diag::ScreenTableRect region) { update_region_label(region); });
        source_canvas_->tooltip(
            "For raster sources, drag to select a crop in source-image pixels. The built-in adapter uses only this crop; "
            "injected raster providers disclose their own coverage. For PDFs, local PDFium returns positioned text; scanned-only pages need OCR. "
            "Keyboard: arrows move the active crop corner (Shift = 10 px), N cycles corners, Enter applies, Escape restores.");
        auto* full_image = new Fl_Button(x + margin, y + 378, 120, 28, "Use full image");
        bind_action(full_image, Action::use_full_region, 3U);
        region_label_ = new Fl_Box(x + margin + 126, y + 378, left_width - 126, 28,
                                   "Raster crop: no image loaded");
        region_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        auto* candidate_title = new Fl_Box(x + margin, y + 412, left_width, 22, "Ranked table candidates");
        candidate_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_title->labelfont(FL_HELVETICA_BOLD);
        candidates_ = new Fl_Browser(x + margin, y + 434, left_width, 132);
        candidates_->textsize(11);
        bind_action(candidates_, Action::select_candidate, 4U);

        auto* cell_title = new Fl_Box(x + margin, y + 572, left_width, 22,
                                      "Cells — select a row to review its source and correction");
        cell_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        cell_title->labelfont(FL_HELVETICA_BOLD);
        cells_ = new Fl_Browser(x + margin, y + 594, left_width,
                                std::max(88, height - (y - parent_->y()) - 682));
        cells_->textsize(11);
        bind_action(cells_, Action::select_cell, 5U);

        auto* review_title = new Fl_Box(right_x, y + 90, right_width, 22,
                                        "Candidate confidence and review notes");
        review_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        review_title->labelfont(FL_HELVETICA_BOLD);
        details_ = new Fl_Multiline_Input(right_x, y + 112, right_width,
                                           std::max(172, height / 3));
        details_->readonly(1);
        details_->wrap(1);
        details_->textsize(11);

        auto* status_title = new Fl_Box(right_x, y + 90 + std::max(172, height / 3) + 24,
                                        right_width, 24, "Status");
        status_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_title->labelfont(FL_HELVETICA_BOLD);
        status_ = new Fl_Box(right_x, status_title->y() + 24, right_width, 34,
                             "Choose a local source. Existing source files are never changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int action_y = status_->y() + 36;
        analyze_button_ = new Fl_Button(right_x, action_y, 160, 32, "Analyze source");
        analyze_button_->tooltip(
            "Raster sources use bounded local segmentation and only the injected or explicitly configured local OCR callback. "
            "PDF sources use the injected isolated local PDFium evidence provider; no network provider is selected.");
        bind_action(analyze_button_, Action::analyze, 1U);
        cancel_button_ = new Fl_Button(right_x + 168, action_y, 92, 32, "Cancel");
        bind_action(cancel_button_, Action::cancel, 2U);
        cancel_button_->deactivate();

        auto* edit_title = new Fl_Box(right_x, action_y + 40, right_width, 22, "Editable cell value");
        edit_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        edit_title->labelfont(FL_HELVETICA_BOLD);
        edit_ = new Fl_Input(right_x, action_y + 62, right_width, 30);
        edit_->maximum_size(static_cast<int>(kMaximumEditBytes));
        apply_edit_button_ = new Fl_Button(right_x, action_y + 98, 142, 30, "Apply correction");
        bind_action(apply_edit_button_, Action::apply_edit, 6U);
        header_choice_ = new Fl_Choice(right_x + 150, action_y + 98,
                                       std::max(100, right_width - 150), 30, "Header row");
        bind_action(header_choice_, Action::header_changed, 7U);
        numeric_choice_ = new Fl_Choice(right_x, action_y + 134, right_width, 30, "Numeric convention");
        for (const auto& [label, convention] : numeric_conventions()) {
            static_cast<void>(convention);
            numeric_choice_->add(std::string(label).c_str());
        }
        numeric_choice_->value(0);
        bind_action(numeric_choice_, Action::numeric_changed, 8U);
        apply_edit_button_->deactivate();
        header_choice_->deactivate();
        numeric_choice_->deactivate();

        auto* export_title = new Fl_Box(right_x, action_y + 170, right_width, 22, "Preview and save a reviewed export");
        export_title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        export_title->labelfont(FL_HELVETICA_BOLD);
        export_format_ = new Fl_Choice(right_x, action_y + 194, 112, 30, "Format");
        export_format_->add("CSV");
        export_format_->add("TSV");
        export_format_->add("JSON");
        export_format_->value(0);
        auto* preview_button = new Fl_Button(right_x + 120, action_y + 194, 132, 30, "Preview export");
        bind_action(preview_button, Action::preview_export, 9U);
        auto* save_button = new Fl_Button(right_x + 260, action_y + 194, 142, 30, "Save new file…");
        bind_action(save_button, Action::save_export, 10U);
        export_preview_ = new Fl_Multiline_Input(right_x, action_y + 230, right_width,
            std::max(80, height - (action_y - y) - 250));
        export_preview_->readonly(1);
        export_preview_->wrap(1);
        export_preview_->textsize(11);

        page_->end();
        parent_->end();
        clear_report("No table evidence has been analyzed.");
        set_controls(true);
    }

    void bind_action(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        auto* owner = static_cast<Impl*>(context->owner);
        switch (context->action) {
        case Action::choose_source: owner->load_source(); break;
        case Action::analyze: owner->analyze(); break;
        case Action::cancel: owner->cancel(); break;
        case Action::use_full_region: owner->source_canvas_->use_full_image(); break;
        case Action::select_candidate: owner->select_candidate(); break;
        case Action::select_cell: owner->select_cell(); break;
        case Action::apply_edit: owner->apply_edit(); break;
        case Action::header_changed: owner->change_header(); break;
        case Action::numeric_changed: owner->change_numeric_convention(); break;
        case Action::preview_export: owner->preview_export(); break;
        case Action::save_export: owner->save_export(); break;
        case Action::choose_ocr_data: owner->choose_ocr_data(); break;
        case Action::configure_ocr: owner->configure_ocr(); break;
        case Action::clear_source: owner->clear_source(); break;
        case Action::refresh_ocr_packs: owner->refresh_ocr_packs(); break;
        case Action::use_ocr_pack: owner->use_selected_ocr_pack(); break;
        }
    }

    void load_source() {
        if (busy_) return;
        std::string picker_error;
        const auto selected = choose_source(picker_error);
        if (!picker_error.empty()) {
            set_status(picker_error);
            return;
        }
        if (!selected) return;
        const auto path = *selected;
        const bool pdf = is_pdf_path(path);
        const auto maximum = pdf ? diag::TableRescueOptions{}.maximum_source_bytes
                                 : diag::kRasterImageDecoderMaximumInputBytes;
        set_status("Reading the selected local source into a bounded in-memory evidence snapshot…");
        launch([path, pdf, maximum](std::stop_token cancellation) {
            Completion completion;
            completion.path = path;
            completion.load_completed = true;
            auto read = read_ordinary_source(path, maximum, cancellation);
            if (read.error) {
                completion.error = std::move(read.error);
                return completion;
            }
            completion.source_bytes = std::move(read.bytes);
            if (!pdf) {
                diag::RasterImageDecodeOptions decode_options;
                decode_options.maximum_input_bytes = diag::kRasterImageDecoderMaximumInputBytes;
                decode_options.maximum_pixels = diag::kTableRescueHardMaximumRasterPixels;
                decode_options.maximum_dimension = diag::kTableRescueHardMaximumRasterDimension;
                decode_options.maximum_output_bytes = diag::kTableRescueHardMaximumRasterBytes;
                const auto decoded = diag::decode_raster_image_bytes(*completion.source_bytes, decode_options,
                                                                      cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) {
                    completion.error = *error;
                    return completion;
                }
                completion.image = std::make_shared<const DecodedRasterImage>(
                    std::get<DecodedRasterImage>(decoded));
            }
            completion.status = pdf
                ? "PDF source snapshot ready. Positioned-text coverage comes from the local PDFium provider; scanned-only pages are not OCRed by this path."
                : "Image source snapshot ready. Drag around the table region, then analyze the selected crop in source-image pixels.";
            return completion;
        });
    }

    void refresh_ocr_packs() {
        if (busy_) return;
        auto* manager = providers_.engine_manager;
        if (manager == nullptr) {
            pack_choice_->clear();
            pack_engine_ids_.clear();
            use_ocr_pack_button_->deactivate();
            set_status("Managed OCR packs are unavailable; choose a local OCR data folder instead.");
            return;
        }
        pack_choice_->clear();
        pack_engine_ids_.clear();
        use_ocr_pack_button_->deactivate();
        set_status("Finding installed OCR language packs in the local engine store…");
        launch([manager](std::stop_token cancellation) {
            Completion completion;
            completion.ocr_pack_list_completed = true;
            if (cancellation.stop_requested()) {
                completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                    "Managed OCR pack discovery was cancelled.");
                return completion;
            }
            auto inventory = manager->list_engines();
            if (const auto* error = std::get_if<nudglet::engines::EngineManagerError>(&inventory)) {
                completion.error = managed_ocr_pack_error(*error);
                return completion;
            }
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
                completion.ocr_packs.push_back({entry.metadata.id, std::move(label)});
            }
            return completion;
        });
    }

    void use_selected_ocr_pack() {
        if (busy_) return;
        auto* manager = providers_.engine_manager;
        if (manager == nullptr) {
            set_status("Managed OCR packs are unavailable; choose a local OCR data folder instead.");
            return;
        }
        const int selected = pack_choice_->value();
        if (selected < 0 || static_cast<std::size_t>(selected) >= pack_engine_ids_.size()) {
            set_status("Select one installed OCR language pack explicitly.");
            return;
        }
        const std::string engine_id = pack_engine_ids_[static_cast<std::size_t>(selected)];
        set_status("Activating the selected managed pack read-only and discovering its local language IDs…");
        launch([manager, engine_id](std::stop_token cancellation) {
            Completion completion;
            completion.ocr_pack_activation_completed = true;
            if (cancellation.stop_requested()) {
                completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                    "Managed OCR pack activation was cancelled.");
                return completion;
            }
            auto activated = manager->activate(engine_id);
            if (const auto* error = std::get_if<nudglet::engines::EngineManagerError>(&activated)) {
                completion.error = managed_ocr_pack_error(*error);
                return completion;
            }
            auto activation = std::get<nudglet::engines::EngineActivation>(std::move(activated));
            const auto lease = activation.as<nudglet::engines::InstalledEngineDirectoryLease>();
            if (activation.engine_id != engine_id || !lease || lease->metadata().id != engine_id ||
                lease->metadata().kind != nudglet::engines::EngineKind::ocr_language_pack) {
                completion.error = make_error(nudglet::OperationErrorCode::permission_denied,
                    "The selected engine did not provide a valid read-only OCR pack directory lease.");
                return completion;
            }
            auto directory = resolve_screen_to_table_language_pack_directory(*lease);
            if (const auto* error = std::get_if<nudglet::OperationError>(&directory)) {
                completion.error = *error;
                return completion;
            }
            const auto tessdata = std::get<std::filesystem::path>(std::move(directory));
            auto discovered = nudglet::platform::ScreenTableLocalOcrProvider::discover_languages(
                tessdata, {}, cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&discovered)) {
                completion.error = *error;
                return completion;
            }
            const auto availability = std::get<
                nudglet::workers::TesseractOcrWorkerAvailability>(std::move(discovered));
            if (!availability.tessdata_directory_available || availability.installed_languages.empty()) {
                completion.error = make_error(nudglet::OperationErrorCode::not_found,
                    "The selected managed pack has no usable local Tesseract language data.");
                return completion;
            }
            completion.available_ocr_languages = availability.installed_languages;
            completion.tessdata_directory = tessdata;
            completion.ocr_activation = std::move(activation);
            return completion;
        });
    }

    void choose_ocr_data() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose installed local Tesseract language data");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(Fl_Native_File_Chooser::NEW_FOLDER);
        const int result = chooser.show();
        if (result != 0 || chooser.filename() == nullptr || chooser.filename()[0] == '\0') return;
        const std::string selected(chooser.filename());
        if (selected.size() > kMaximumPathBytes) {
            set_status("The selected OCR data path exceeds the 16 KiB path limit.");
            return;
        }
        auto directory = std::filesystem::u8path(selected);
        if (!directory.is_absolute()) {
            set_status("Select an absolute local Tesseract language-data directory.");
            return;
        }
        ocr_provider_.reset();
        providers_.raster_ocr = {};
        if (managed_tessdata_directory_.empty() ||
            directory.lexically_normal() != managed_tessdata_directory_) {
            ocr_activation_.reset();
            managed_tessdata_directory_.clear();
        }
        tessdata_directory_ = std::move(directory);
        configure_ocr_button_->deactivate();
        set_status("Discovering installed local Tesseract language IDs…");
        const auto path = tessdata_directory_;
        launch([path](std::stop_token cancellation) {
            Completion completion;
            completion.ocr_discovery_completed = true;
            auto discovered = nudglet::platform::ScreenTableLocalOcrProvider::discover_languages(
                path, {}, cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&discovered)) {
                completion.error = *error;
            } else {
                completion.available_ocr_languages = std::get<
                    nudglet::workers::TesseractOcrWorkerAvailability>(std::move(discovered)).installed_languages;
            }
            return completion;
        });
    }

    void configure_ocr() {
        if (busy_) return;
        if (tessdata_directory_.empty()) {
            set_status("Choose a local Tesseract language-data directory before enabling raster OCR.");
            return;
        }
        const char* raw = ocr_languages_->value();
        const auto languages = parse_ocr_language_ids(raw == nullptr ? std::string_view{} : raw);
        if (languages.empty()) {
            set_status("Enter one to sixteen exact installed language IDs separated by commas.");
            return;
        }
        const auto tessdata = tessdata_directory_;
        set_status("Checking the selected local OCR worker and language models…");
        launch([tessdata, languages](std::stop_token cancellation) {
            Completion completion;
            completion.ocr_setup_completed = true;
            nudglet::platform::ScreenTableLocalOcrOptions options;
            options.tessdata_directory = tessdata;
            options.selected_languages = languages;
            auto configured = nudglet::platform::ScreenTableLocalOcrProvider::create(
                std::move(options), cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&configured)) {
                completion.error = *error;
            } else {
                completion.ocr_provider = std::get<
                    std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider>>(
                        std::move(configured));
            }
            return completion;
        });
    }

    void analyze() {
        if (busy_) return;
        if (!source_bytes_ || source_path_.empty()) {
            set_status("Choose a local PDF or raster image before analyzing.");
            return;
        }
        const bool pdf = is_pdf_path(source_path_);
        if (pdf && !providers_.pdf_evidence) {
            set_status("No local PDF table evidence provider is connected. PDF text alone is not treated as a table.");
            return;
        }
        if (!pdf && !image_) {
            set_status("No decoded image evidence is available. Load a supported raster source first.");
            return;
        }
        const auto region = source_canvas_->region();
        if (!pdf && (region.width == 0U || region.height == 0U)) {
            set_status("Select a non-empty table region in the source image.");
            return;
        }
        auto bytes = source_bytes_;
        auto image = image_;
        const auto path = source_path_;
        const auto source_reference = utf8_filename(path);
        const auto source_kind = pdf ? TableRescueSourceKind::pdf_document : selected_raster_kind();
        const auto providers = providers_;
        diag::TableRescueOptions options;
        options.maximum_candidates = 100U;
        options.maximum_rows_or_columns = 1'000U;
        options.maximum_cells_per_candidate = kMaximumRenderedCells;
        options.maximum_total_cells = 25'000U;
        options.maximum_text_bytes_per_cell = 64U << 10U;
        options.maximum_total_text_bytes = 16U << 20U;
        options.maximum_issues = 2'000U;
        options.maximum_merge_candidates = 2'000U;
        set_status("Extracting local table evidence and ranking candidates…");
        launch([bytes = std::move(bytes), image = std::move(image), path, source_reference,
                source_kind, pdf, region, providers, options](std::stop_token cancellation) mutable {
            Completion completion;
            completion.path = path;
            diag::TableRescueSourceView view;
            view.source_reference = source_reference;
            view.source_kind = source_kind;
            if (pdf) {
                view.document_bytes = std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(bytes->data()), bytes->size());
            } else {
                view.rgb24 = image->rgb24;
                view.raster_width = image->width;
                view.raster_height = image->height;
                view.raster_row_stride = image->row_stride;
            }
            diag::TableRescueEvidenceProvider provider;
            std::vector<std::string> raster_adapter_coverage;
            if (pdf) {
                provider = providers.pdf_evidence;
            } else if (providers.raster_evidence) {
                provider = providers.raster_evidence;
            } else {
                provider = [region, ocr = providers.raster_ocr, &raster_adapter_coverage](
                    const diag::TableRescueSourceView& source, std::size_t maximum_candidates,
                    std::size_t maximum_total_cells, std::stop_token token)
                    -> nudglet::OperationResult<std::vector<diag::TableRescueCandidateEvidence>> {
                    auto adapted = extract_raster_table_evidence(
                        source, region, ocr, maximum_candidates, maximum_total_cells, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&adapted)) return *error;
                    auto result = std::get<TableRescueRasterAdapterResult>(std::move(adapted));
                    raster_adapter_coverage = std::move(result.coverage_notes);
                    return std::move(result.candidates);
                };
            }
            auto analyzed = diag::rescue_table_source(view, provider, options, cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&analyzed)) {
                completion.error = *error;
                return completion;
            }
            auto report = std::get<TableRescueReport>(std::move(analyzed));
            // The core has conservative global coverage defaults. Replace only those defaults
            // with provider-specific notes so an injected provider is never misdescribed.
            report.unsupported_coverage.clear();
            const auto& provider_notes = pdf ? providers.pdf_coverage_notes : providers.raster_coverage_notes;
            for (const auto& note : provider_notes) {
                if (report.unsupported_coverage.size() >= 64U) break;
                report.unsupported_coverage.push_back(note.substr(0U, 2U << 10U));
            }
            if (!pdf && !providers.raster_evidence) {
                for (auto& note : raster_adapter_coverage) {
                    if (report.unsupported_coverage.size() >= 63U) break;
                    report.unsupported_coverage.push_back(std::move(note));
                }
            } else {
                if (report.unsupported_coverage.size() < 64U) {
                    report.unsupported_coverage.push_back(
                        "Only candidates returned by the configured local provider are ranked; omitted source tables are not covered.");
                }
                if (pdf && report.unsupported_coverage.size() < 63U) {
                    report.unsupported_coverage.push_back(
                        "PDF cell bounds, when returned, use page-point coordinates. Positioned-text extraction does not cover scanned-only content and does not establish page-wide table completeness.");
                }
            }
            if (!pdf && report.unsupported_coverage.size() < 63U) {
                std::string geometry("Raster geometry: source ");
                geometry.append(std::to_string(view.raster_width)).append(" × ")
                    .append(std::to_string(view.raster_height)).append(" pixels; selected crop x=")
                    .append(std::to_string(region.x)).append(", y=")
                    .append(std::to_string(region.y)).append(", width=")
                    .append(std::to_string(region.width)).append(", height=")
                    .append(std::to_string(region.height))
                    .append(" pixels. The built-in adapter uses this crop; returned cell bounds use full-image coordinates. An injected raster provider may use different coverage.");
                report.unsupported_coverage.push_back(std::move(geometry));
            }
            if (report.unsupported_coverage.size() < 64U) {
                report.unsupported_coverage.push_back(
                    "Header and merge suggestions are review aids; verify them against the immutable source evidence.");
            }
            completion.report = std::move(report);
            completion.source_bytes = bytes;
            completion.image = image;
            completion.status = completion.report->candidates.empty()
                ? "The provider returned no table candidates. The source evidence remains available for another provider."
                : "Table evidence ranked. Review each candidate, correct uncertain cells and confirm headers/numbers.";
            return completion;
        });
    }

    void launch(std::function<Completion(std::stop_token)> work) {
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(false);
        cancel_button_->activate();
        polling_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
        try {
            worker_ = std::jthread([this, work = std::move(work)](std::stop_token cancellation) mutable {
                Completion completed;
                try {
                    completed = work(cancellation);
                } catch (const std::exception&) {
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "The local table operation stopped unexpectedly; source paths and recognized text are omitted.");
                } catch (...) {
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "The local table operation stopped unexpectedly.");
                }
                {
                    std::lock_guard lock(completion_mutex_);
                    completion_ = std::move(completed);
                }
            });
        } catch (const std::exception&) {
            busy_ = false;
            polling_ = false;
            Fl::remove_timeout(poll_callback, this);
            set_controls(true);
            cancel_button_->deactivate();
            set_status("The bounded local worker could not be started.");
        }
    }

    void cancel() {
        if (!busy_ || !worker_.joinable()) return;
        worker_.request_stop();
        set_status("Cancellation requested. Waiting for the local operation to stop…");
    }

    void clear_source() {
        if (busy_) return;
        source_canvas_->set_image({});
        source_bytes_.reset();
        image_.reset();
        source_path_.clear();
        secure_erase(report_);
        set_label(source_label_, "No source selected");
        source_kind_->value(0);
        source_kind_->deactivate();
        clear_report("Source, decoded pixels, extracted table text, and preview cleared from the workspace.");
        set_status("Workspace source and extraction state cleared. The original file was never changed.");
        set_controls(true);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->completion_mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->polling_ = false;
            self->set_controls(true);
            self->cancel_button_->deactivate();
            if (completed->error) {
                const auto operation = completed->load_completed ? "Source load" :
                    completed->ocr_pack_activation_completed ? "Managed OCR pack activation" :
                    completed->ocr_pack_list_completed ? "Managed OCR pack discovery" :
                    completed->ocr_discovery_completed ? "OCR language discovery" :
                    completed->ocr_setup_completed ? "OCR setup" : "Table analysis";
                self->set_status(bounded_error_text(operation, *completed->error));
                if (completed->load_completed) {
                    self->source_canvas_->set_image({});
                    self->source_bytes_.reset();
                    self->image_.reset();
                    self->source_path_.clear();
                    set_label(self->source_label_, "No source selected");
                    self->clear_report("Source loading failed; no partial evidence was retained.");
                }
            } else if (completed->ocr_pack_list_completed) {
                self->pack_choice_->clear();
                self->pack_engine_ids_.clear();
                for (const auto& pack : completed->ocr_packs) {
                    self->pack_choice_->add(pack.display_label.c_str());
                    self->pack_engine_ids_.push_back(pack.engine_id);
                }
                if (self->pack_engine_ids_.size() == 1U) {
                    self->pack_choice_->value(0);
                    self->use_ocr_pack_button_->activate();
                    self->set_status("One installed OCR language pack is available. Activate it explicitly to use its data.");
                } else if (self->pack_engine_ids_.empty()) {
                    self->pack_choice_->value(-1);
                    self->use_ocr_pack_button_->deactivate();
                    self->set_status("No installed OCR language packs were found. Choose a local OCR data folder instead.");
                } else {
                    self->pack_choice_->value(-1);
                    self->use_ocr_pack_button_->activate();
                    self->set_status("Multiple OCR language packs are installed. Choose one explicitly before activation.");
                }
            } else if (completed->ocr_pack_activation_completed) {
                if (completed->available_ocr_languages.empty() || !completed->ocr_activation ||
                    completed->tessdata_directory.empty()) {
                    self->set_status("The selected managed pack contains no usable Tesseract language IDs.");
                } else {
                    self->ocr_provider_.reset();
                    self->providers_.raster_ocr = {};
                    self->ocr_activation_ = std::move(completed->ocr_activation);
                    self->managed_tessdata_directory_ = completed->tessdata_directory;
                    self->tessdata_directory_ = self->managed_tessdata_directory_;
                    self->ocr_languages_->value("");
                    if (std::find(completed->available_ocr_languages.begin(),
                                  completed->available_ocr_languages.end(), "eng") !=
                        completed->available_ocr_languages.end()) self->ocr_languages_->value("eng");
                    std::string ids("Installed languages in the selected managed OCR pack:\n");
                    for (const auto& language : completed->available_ocr_languages)
                        ids.append("• ").append(language).push_back('\n');
                    ids.append("\nEnter exact IDs, comma-separated, then enable OCR. The pack stays leased while its provider is active.");
                    self->details_->value(ids.c_str());
                    self->configure_ocr_button_->activate();
                    self->set_status("Managed pack activated read-only. Choose language IDs and enable raster OCR.");
                }
            } else if (completed->ocr_discovery_completed) {
                if (completed->available_ocr_languages.empty()) {
                    self->details_->value("No installed Tesseract language IDs were reported for this local folder.");
                    self->set_status("No local OCR language models were discovered; manual cell correction remains available.");
                } else {
                    std::string ids("Installed local language IDs:\n");
                    for (const auto& language : completed->available_ocr_languages)
                        ids.append("• ").append(language).push_back('\n');
                    ids.append("\nEnter exact IDs, comma-separated, then enable local OCR.");
                    self->details_->value(ids.c_str());
                    if (std::find(completed->available_ocr_languages.begin(),
                                  completed->available_ocr_languages.end(), "eng") !=
                        completed->available_ocr_languages.end()) self->ocr_languages_->value("eng");
                    else self->ocr_languages_->value("");
                    self->configure_ocr_button_->activate();
                    self->set_status("Choose installed language IDs to configure OCR for raster sources.");
                }
            } else if (completed->ocr_setup_completed) {
                self->ocr_provider_ = std::move(completed->ocr_provider);
                if (self->ocr_provider_) {
                    self->providers_.raster_ocr = self->ocr_provider_->callback();
                    std::string status("Local OCR ready (Tesseract ");
                    status.append(self->ocr_provider_->availability().tesseract_version)
                        .append("); models stay on this device.");
                    self->set_status(status);
                }
            } else if (completed->load_completed) {
                self->source_canvas_->set_image({});
                self->source_bytes_ = std::move(completed->source_bytes);
                self->image_ = std::move(completed->image);
                self->source_path_ = std::move(completed->path);
                self->source_canvas_->set_image(self->image_);
                const auto name = utf8_filename(self->source_path_);
                std::string label = name;
                if (self->source_bytes_) label.append(" — ").append(std::to_string(self->source_bytes_->size())).append(" bytes");
                set_label(self->source_label_, label);
                self->source_kind_->activate();
                if (is_pdf_path(self->source_path_)) self->source_kind_->deactivate();
                self->clear_report("Source snapshot is held in memory. The selected file is unchanged.");
                self->set_status(completed->status);
            } else {
                if (completed->source_bytes) self->source_bytes_ = std::move(completed->source_bytes);
                if (completed->image) self->image_ = std::move(completed->image);
                self->report_ = std::move(completed->report);
                self->refresh_report();
                self->set_status(completed->status);
            }
            self->set_controls(true);
        } else if (self->busy_) {
            Fl::repeat_timeout(kPollSeconds, poll_callback, self);
        }
    }

    [[nodiscard]] TableRescueSourceKind selected_raster_kind() const noexcept {
        switch (source_kind_->value()) {
        case 1: return TableRescueSourceKind::scanned_document_raster;
        case 2: return TableRescueSourceKind::screenshot;
        default: return TableRescueSourceKind::image_report;
        }
    }

    void set_controls(bool enabled) {
        if (enabled) {
            choose_button_->activate();
            if (source_bytes_) clear_source_button_->activate();
            else clear_source_button_->deactivate();
            choose_ocr_data_button_->activate();
            ocr_languages_->activate();
            if (providers_.engine_manager != nullptr) {
                refresh_ocr_packs_button_->activate();
                if (pack_engine_ids_.empty()) pack_choice_->deactivate();
                else pack_choice_->activate();
                if (pack_engine_ids_.empty()) use_ocr_pack_button_->deactivate();
                else use_ocr_pack_button_->activate();
            } else {
                pack_choice_->deactivate();
                refresh_ocr_packs_button_->deactivate();
                use_ocr_pack_button_->deactivate();
            }
            if (tessdata_directory_.empty()) configure_ocr_button_->deactivate();
            else configure_ocr_button_->activate();
            source_kind_->activate();
            if (!source_bytes_ || is_pdf_path(source_path_)) source_kind_->deactivate();
            analyze_button_->activate();
            if (!source_bytes_) analyze_button_->deactivate();
            source_canvas_->activate();
            candidates_->activate();
            cells_->activate();
            edit_->activate();
        } else {
            choose_button_->deactivate();
            clear_source_button_->deactivate();
            choose_ocr_data_button_->deactivate();
            ocr_languages_->deactivate();
            configure_ocr_button_->deactivate();
            pack_choice_->deactivate();
            refresh_ocr_packs_button_->deactivate();
            use_ocr_pack_button_->deactivate();
            source_kind_->deactivate();
            analyze_button_->deactivate();
            source_canvas_->deactivate();
            candidates_->deactivate();
            cells_->deactivate();
            edit_->deactivate();
            apply_edit_button_->deactivate();
            header_choice_->deactivate();
            numeric_choice_->deactivate();
        }
    }

    void update_region_label(diag::ScreenTableRect region) {
        std::string label;
        if (!image_) {
            label = "Raster crop: no image loaded";
        } else {
            label.append("Source ").append(std::to_string(image_->width)).append("×")
                .append(std::to_string(image_->height)).append(" px; crop: ")
                .append(std::to_string(region.x)).append(",")
                .append(std::to_string(region.y)).append("  ")
                .append(std::to_string(region.width)).append("×")
                .append(std::to_string(region.height)).append(" px");
        }
        set_label(region_label_, label);
    }

    [[nodiscard]] std::optional<std::size_t> selected_candidate_index() const noexcept {
        const int selected = candidates_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > shown_candidate_indexes_.size()) return std::nullopt;
        return shown_candidate_indexes_[static_cast<std::size_t>(selected - 1)];
    }

    void refresh_report() {
        candidates_->clear();
        cells_->clear();
        details_->value("");
        apply_edit_button_->deactivate();
        header_choice_->clear();
        header_choice_->deactivate();
        numeric_choice_->deactivate();
        shown_candidate_indexes_.clear();
        if (!report_ || report_->candidates.empty()) {
            clear_report("No table candidates were returned by the configured evidence provider.");
            return;
        }
        for (const auto index : report_->candidate_indexes_by_rank) {
            if (index >= report_->candidates.size()) continue;
            shown_candidate_indexes_.push_back(index);
            const auto label = candidate_label(report_->candidates[index]);
            candidates_->add(label.c_str());
        }
        if (candidates_->size() > 0) {
            candidates_->value(1);
            refresh_selected_candidate();
            candidates_->activate();
            cells_->activate();
        }
        analyze_button_->activate();
        set_controls(true);
    }

    void select_candidate() {
        if (busy_) return;
        refresh_selected_candidate();
    }

    void refresh_selected_candidate() {
        const auto candidate_index = selected_candidate_index();
        if (!candidate_index || !report_) {
            cells_->clear();
            details_->value("");
            apply_edit_button_->deactivate();
            header_choice_->deactivate();
            numeric_choice_->deactivate();
            return;
        }
        selected_candidate_index_ = *candidate_index;
        const auto& candidate = report_->candidates[*candidate_index];
        const auto details = candidate_details(*report_, candidate);
        details_->value(details.c_str());
        cells_->clear();
        const std::size_t shown = std::min(candidate.cells.size(), kMaximumRenderedCells);
        for (std::size_t index = 0U; index < shown; ++index) {
            const auto label = cell_label(candidate.cells[index]);
            cells_->add(label.c_str());
        }
        if (candidate.cells.size() > shown) {
            const std::string note = "[Cell list limited to " + std::to_string(shown) + " rows]";
            cells_->add(note.c_str());
        }
        header_choice_->clear();
        header_choice_->add("No header row");
        for (std::size_t row = 1U; row <= candidate.row_count; ++row) {
            const auto label = "Row " + std::to_string(row);
            header_choice_->add(label.c_str());
        }
        header_choice_->value(static_cast<int>(candidate.header_row_candidate.value_or(0U)));
        const auto conventions = numeric_conventions();
        const auto numeric_found = std::find_if(conventions.begin(), conventions.end(), [&candidate](const auto& entry) {
            return entry.second == candidate.numeric_convention;
        });
        const int numeric_value = numeric_found == conventions.end()
            ? 0 : static_cast<int>(std::distance(conventions.begin(), numeric_found));
        numeric_choice_->value(numeric_value);
        header_choice_->activate();
        numeric_choice_->activate();
        if (candidate.cells.empty()) {
            apply_edit_button_->deactivate();
            edit_->value("");
        } else {
            apply_edit_button_->activate();
        }
        cells_->value(0);
        edit_->value("");
    }

    void select_cell() {
        if (!report_ || !selected_candidate_index_) return;
        const int selected = cells_->value();
        const auto& candidate = report_->candidates[*selected_candidate_index_];
        if (selected <= 0 || static_cast<std::size_t>(selected) > candidate.cells.size()) return;
        const auto& cell = candidate.cells[static_cast<std::size_t>(selected - 1)];
        edit_->value(cell.editable_text.c_str());
        apply_edit_button_->activate();
        if (cell.source_bounds) {
            const auto& bounds = *cell.source_bounds;
            const auto unit = candidate.source_kind == TableRescueSourceKind::pdf_document
                ? "PDF points" : "full-image pixels";
            std::string message("Selected cell source bounds: x=");
            message.append(std::to_string(bounds.x)).append(", y=")
                .append(std::to_string(bounds.y)).append(", width=")
                .append(std::to_string(bounds.width)).append(", height=")
                .append(std::to_string(bounds.height)).append(" ").append(unit)
                .append(". Coordinates are evidence-provider positions; verify visually.");
            set_status(message);
        } else {
            set_status("Selected cell has no source-coordinate bounds from the evidence provider.");
        }
    }

    void apply_edit() {
        if (busy_ || !report_ || !selected_candidate_index_) return;
        const int selected = cells_->value();
        const auto& candidate = report_->candidates[*selected_candidate_index_];
        if (selected <= 0 || static_cast<std::size_t>(selected) > candidate.cells.size()) {
            set_status("Select a real table cell before applying a correction.");
            return;
        }
        const auto& cell = candidate.cells[static_cast<std::size_t>(selected - 1)];
        const auto changed = diag::edit_table_rescue_cell(*report_, *selected_candidate_index_,
            cell.row, cell.column, std::string(edit_->value() == nullptr ? "" : edit_->value()));
        if (const auto* error = std::get_if<nudglet::OperationError>(&changed)) {
            set_status(bounded_error_text("Cell correction", *error));
            return;
        }
        refresh_selected_candidate();
        cells_->value(selected);
        select_cell();
        set_status("Cell correction applied in memory. Original source text and pixels remain unchanged.");
    }

    void change_header() {
        if (busy_ || !report_ || !selected_candidate_index_) return;
        const int selection = header_choice_->value();
        const std::optional<std::size_t> row = selection <= 0
            ? std::nullopt : std::optional<std::size_t>(static_cast<std::size_t>(selection));
        const auto changed = diag::set_table_rescue_header_row(*report_, *selected_candidate_index_, row);
        if (const auto* error = std::get_if<nudglet::OperationError>(&changed)) {
            set_status(bounded_error_text("Header selection", *error));
            return;
        }
        refresh_selected_candidate();
        set_status("Header row selection updated. Review the source before relying on it.");
    }

    void change_numeric_convention() {
        if (busy_ || !report_ || !selected_candidate_index_) return;
        const auto conventions = numeric_conventions();
        const int index = numeric_choice_->value();
        if (index < 0 || static_cast<std::size_t>(index) >= conventions.size()) return;
        const auto changed = diag::set_table_rescue_numeric_convention(
            *report_, *selected_candidate_index_, conventions[static_cast<std::size_t>(index)].second);
        if (const auto* error = std::get_if<nudglet::OperationError>(&changed)) {
            set_status(bounded_error_text("Numeric convention", *error));
            return;
        }
        refresh_selected_candidate();
        set_status("Numeric interpretation updated; the original display text is preserved.");
    }

    [[nodiscard]] std::optional<std::string> export_contents() {
        if (!report_ || !selected_candidate_index_) {
            set_status("Analyze a source and select a table candidate before exporting.");
            return std::nullopt;
        }
        const int selection = export_format_->value();
        const auto format = selection == 1 ? TableRescueExportFormat::tsv
                           : selection == 2 ? TableRescueExportFormat::json
                                            : TableRescueExportFormat::csv;
        auto result = diag::export_table_rescue_candidate(*report_, *selected_candidate_index_, format);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            set_status(bounded_error_text("Table export", *error));
            return std::nullopt;
        }
        return std::get<std::string>(std::move(result));
    }

    void preview_export() {
        if (busy_) return;
        auto content = export_contents();
        if (!content) return;
        std::string preview = content->size() <= kMaximumDisplayBytes
            ? *content : content->substr(0U, kMaximumDisplayBytes) +
                "\n[Preview shortened at 1 MiB; the saved output remains bounded and complete.]\n";
        export_preview_->value(preview.c_str());
        set_status("Preview reflects the selected candidate's current corrections and conventions.");
    }

    void save_export() {
        if (busy_) return;
        auto content = export_contents();
        if (!content) return;
        const char* extension = export_format_->value() == 1 ? "tsv"
                              : export_format_->value() == 2 ? "json" : "csv";
        Fl_Native_File_Chooser chooser;
        chooser.title("Save reviewed table as a new file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(Fl_Native_File_Chooser::NEW_FOLDER);
        const std::string filter = std::string("Table export\t*.") + extension;
        chooser.filter(filter.c_str());
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local save dialog could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        const std::string path_text(selected);
        if (path_text.size() > kMaximumPathBytes) {
            set_status("The selected output path exceeds the supported path length.");
            return;
        }
        std::filesystem::path path;
        try { path = std::filesystem::u8path(path_text); }
        catch (const std::exception&) {
            set_status("The output path could not be represented as UTF-8.");
            return;
        }
        if (is_remote_or_unclassified(path)) {
            set_status("Choose an output location on a local drive.");
            return;
        }
        const std::string required_extension = std::string(".") + extension;
        if (path.extension().empty()) {
            path += required_extension;
        } else {
            auto actual = path.extension().string();
            std::transform(actual.begin(), actual.end(), actual.begin(), [](unsigned char byte) {
                return static_cast<char>(std::tolower(byte));
            });
            if (actual != required_extension) {
                set_status(std::string("Choose a filename ending in ") + required_extension + ".");
                return;
            }
        }
        std::string error;
        if (!write_new_and_verify(path, *content, error)) {
            set_status(error);
            return;
        }
        set_status("Export created as a new file and verified by byte-for-byte readback.");
    }

    void clear_report(std::string_view message) {
        secure_erase(report_);
        shown_candidate_indexes_.clear();
        selected_candidate_index_.reset();
        candidates_->clear();
        cells_->clear();
        details_->value(std::string(message).c_str());
        edit_->value("");
        export_preview_->value("");
        apply_edit_button_->deactivate();
        header_choice_->clear();
        header_choice_->deactivate();
        numeric_choice_->deactivate();
        if (analyze_button_ != nullptr) {
            if (source_bytes_) analyze_button_->activate();
            else analyze_button_->deactivate();
        }
    }

    void set_status(std::string_view message) {
        set_label(status_, message);
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* clear_source_button_{};
    Fl_Button* choose_ocr_data_button_{};
    Fl_Button* refresh_ocr_packs_button_{};
    Fl_Button* use_ocr_pack_button_{};
    Fl_Button* configure_ocr_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* apply_edit_button_{};
    Fl_Box* source_label_{};
    Fl_Box* region_label_{};
    Fl_Box* status_{};
    Fl_Choice* source_kind_{};
    Fl_Choice* pack_choice_{};
    Fl_Choice* header_choice_{};
    Fl_Choice* numeric_choice_{};
    Fl_Choice* export_format_{};
    Fl_Browser* candidates_{};
    Fl_Browser* cells_{};
    Fl_Input* edit_{};
    Fl_Input* ocr_languages_{};
    Fl_Multiline_Input* details_{};
    Fl_Multiline_Input* export_preview_{};
    SourceCanvas* source_canvas_{};
    std::array<ActionContext, 16U> contexts_{};
    std::vector<std::string> pack_engine_ids_;

    TableRescueWorkspaceProviders providers_;
    std::shared_ptr<const std::vector<std::uint8_t>> source_bytes_;
    std::shared_ptr<const DecodedRasterImage> image_;
    std::filesystem::path source_path_;
    std::filesystem::path tessdata_directory_;
    std::filesystem::path managed_tessdata_directory_;
    std::optional<nudglet::engines::EngineActivation> ocr_activation_;
    std::shared_ptr<nudglet::platform::ScreenTableLocalOcrProvider> ocr_provider_;
    std::optional<TableRescueReport> report_;
    std::optional<std::size_t> selected_candidate_index_;
    std::vector<std::size_t> shown_candidate_indexes_;
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool polling_{};
};

TableRescueWorkspace::TableRescueWorkspace(Fl_Tabs& parent_tabs,
                                           TableRescueWorkspaceProviders providers)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(providers))) {}

TableRescueWorkspace::~TableRescueWorkspace() = default;

} // namespace nudglet::desktop
