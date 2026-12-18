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

#include "document_photo_rectifier_workspace.h"

#include "nudglet/diagnostics/document_photo_rectifier.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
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

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace rectifier = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kIoChunkBytes = 64U << 10U;

enum class Action { choose_image, detect_corners, rectify, reset_corners, cancel, export_image };

enum class ExportFormat { png, ppm };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    enum class Kind { load, detect, rectify, export_image } kind{Kind::load};
    std::optional<rectifier::DecodedRasterImage> decoded;
    std::optional<rectifier::DocumentPhotoCornerDetection> detection;
    std::optional<rectifier::DocumentPhotoRectifierResult> result;
    std::optional<nudglet::OperationError> error;
    bool export_succeeded{};
    ExportFormat export_format{ExportFormat::png};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local document photograph");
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
            error = "Choose a local image path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image_destination(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Save the reviewed page as a new PNG or PPM");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("PNG or portable pixmap\t*.{png,ppm,PNG,PPM}");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local save dialog could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected destination exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an output path with a filename.";
            return std::nullopt;
        }
        auto extension = path.extension().u8string();
        std::string extension_ascii;
        extension_ascii.reserve(extension.size());
        for (const char8_t character : extension) {
            if (character > 0x7fU) {
                error = "Use a .png or .ppm output filename.";
                return std::nullopt;
            }
            extension_ascii.push_back(static_cast<char>(character));
        }
        std::transform(extension_ascii.begin(), extension_ascii.end(), extension_ascii.begin(),
                       [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
        if (extension_ascii != ".png" && extension_ascii != ".ppm") {
            error = "Choose a new destination whose filename ends in .png or .ppm.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The destination path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool is_windows_network_or_unknown_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_ordinary_local_image(const std::filesystem::path& path,
                                           std::string& error) {
    if (is_windows_network_or_unknown_path(path)) {
        error = "Choose an image on a local Windows drive. Network and unclassified drives are not opened.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary image file. Links and special files are not accepted.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size > rectifier::kDocumentPhotoRectifierMaximumBytes) {
        error = "The image must be non-empty and no larger than 64 MiB.";
        return false;
    }
    return true;
}

[[nodiscard]] bool valid_new_image_destination(const std::filesystem::path& path,
                                             std::string& error) {
    if (path.empty() || path.filename().empty() || is_windows_network_or_unknown_path(path)) {
        error = "Choose a new filename on a local destination. Windows network and unclassified drives are not used.";
        return false;
    }
    std::error_code filesystem_error;
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    if (!std::filesystem::is_directory(parent, filesystem_error) || filesystem_error) {
        error = "The destination folder must already exist and be a directory.";
        return false;
    }
    filesystem_error.clear();
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (!filesystem_error && status.type() != std::filesystem::file_type::not_found) {
        error = "That destination already exists. Choose a new filename; existing files are never replaced.";
        return false;
    }
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        error = "The destination could not be checked safely.";
        return false;
    }
    return true;
}

[[nodiscard]] bool write_new_verified_image(const std::filesystem::path& path,
                                          std::span<const std::uint8_t> bytes,
                                          std::stop_token cancellation,
                                          std::string& error) {
    if (bytes.empty() || bytes.size() > rectifier::kRasterImageEncoderMaximumOutputBytes ||
        path.filename().empty() || is_windows_network_or_unknown_path(path)) {
        error = "Choose a local filename for a non-empty bounded image output.";
        return false;
    }
    std::error_code filesystem_error;
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    if (!std::filesystem::is_directory(parent, filesystem_error) || filesystem_error) {
        error = "The destination folder must already exist and be a directory.";
        return false;
    }
    if (cancellation.stop_requested()) {
        error = "Export was cancelled before a new file was created.";
        return false;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That destination already exists. Existing files are never replaced."
            : "The new image file could not be created.";
        return false;
    }
    bool success = true;
    std::size_t offset{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
            error = "The complete image could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Export was cancelled; the incomplete new file will be removed."
                                              : "The new image could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        error = "The new image could not be rewound for read-back verification.";
        success = false;
    }
    std::array<std::uint8_t, kIoChunkBytes> readback{};
    offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(readback.size(), bytes.size() - offset));
        DWORD received{};
        if (ReadFile(file, readback.data(), amount, &received, nullptr) == 0 || received == 0U ||
            !std::equal(readback.begin(), readback.begin() + static_cast<std::ptrdiff_t>(received),
                        bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            error = "Image read-back verification did not match the encoded output.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
                    GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(final_size.QuadPart) != bytes.size())) {
        error = "Image read-back verification found an unexpected output size.";
        success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && success) {
        error = "The verified image file could not be closed cleanly.";
        success = false;
    }
    return success;
#else
    int flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0) {
        error = errno == EEXIST ? "That destination already exists. Existing files are never replaced."
                                : "The new image file could not be created.";
        return false;
    }
    struct stat created{};
    bool success = ::fstat(file, &created) == 0 && S_ISREG(created.st_mode);
    if (!success) error = "The new destination is not an ordinary file.";
    std::size_t offset{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes);
        const auto written = ::write(file, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete image could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && cancellation.stop_requested()) {
        error = "Export was cancelled; the incomplete new file will be removed.";
        success = false;
    }
    if (success && ::fsync(file) != 0) {
        error = "The new image could not be flushed to disk.";
        success = false;
    }
    std::array<std::uint8_t, kIoChunkBytes> readback{};
    offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(readback.size(), bytes.size() - offset);
        const auto received = ::pread(file, readback.data(), amount, static_cast<off_t>(offset));
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0 || !std::equal(readback.begin(),
                readback.begin() + static_cast<std::ptrdiff_t>(received),
                bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            error = "Image read-back verification did not match the encoded output.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    struct stat verified{};
    std::uint8_t trailing{};
    const auto trailing_count = success ? ::pread(file, &trailing, 1U, static_cast<off_t>(bytes.size())) : -1;
    success = success && ::fstat(file, &verified) == 0 && S_ISREG(verified.st_mode) &&
        verified.st_dev == created.st_dev && verified.st_ino == created.st_ino && verified.st_size >= 0 &&
        static_cast<std::uint64_t>(verified.st_size) == bytes.size() && trailing_count == 0;
    if (!success && error.empty()) error = "Image read-back verification found an unexpected output size.";
    if (::close(file) != 0 && success) {
        error = "The verified image file could not be closed cleanly.";
        success = false;
    }
    if (!success) {
        struct stat current{};
        if (::lstat(path.c_str(), &current) == 0 && current.st_dev == created.st_dev &&
            current.st_ino == created.st_ino) (void)::unlink(path.c_str());
    }
    return success;
#endif
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code, bool loading) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return loading
            ? "The selected image is unsupported, malformed, or exceeds the bounded image limits."
            : "The selected corners, options, or rectified image exceed supported bounds. Check the corner order and retry.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to the selected image was denied.";
    case nudglet::OperationErrorCode::io_error:
        return loading ? "The selected image could not be read or decoded."
                       : "The rectified image could not be processed.";
    case nudglet::OperationErrorCode::cancelled:
        return "The operation was cancelled. No partial image result was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return loading ? "This image format is not supported by the installed decoder."
                       : "The requested operation is not supported by the installed image components.";
    case nudglet::OperationErrorCode::internal_error:
        return "The image operation stopped after an internal processing error.";
    }
    return "The image operation could not be completed.";
}

[[nodiscard]] std::string number(double value) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(1) << value;
    return output.str();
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

constexpr char kRectifierKeyboardHint[] =
    "Arrows move corner (Shift=10)  N next corner  Enter apply  Esc cancel";

class RectifierCanvas final : public Fl_Widget {
public:
    RectifierCanvas(int x, int y, int width, int height, bool interactive)
        : Fl_Widget(x, y, width, height), interactive_(interactive) {
        box(FL_DOWN_BOX);
        color(fl_rgb_color(242U, 244U, 246U));
        if (interactive_) {
            set_visible_focus();
            tooltip("Keyboard: arrows move the active corner (Shift = 10 px), N cycles corners, Enter applies, Escape cancels.");
        }
    }

    void set_image(Fl_RGB_Image* image, std::uint32_t image_width, std::uint32_t image_height) {
        image_ = image;
        image_width_ = image == nullptr ? 0U : image_width;
        image_height_ = image == nullptr ? 0U : image_height;
        reset_corners();
        redraw();
    }

    void set_corner_callback(std::function<void()> callback) {
        corner_callback_ = std::move(callback);
    }

    void reset_corners() {
        corners_ = {};
        corner_count_ = 0U;
        drag_index_ = -1;
        active_corner_ = -1;
        keyboard_edit_active_ = false;
        redraw();
        notify_corners();
    }

    [[nodiscard]] std::optional<rectifier::DocumentPhotoQuadrilateral> quadrilateral() const {
        if (corner_count_ != corners_.size()) return std::nullopt;
        return rectifier::DocumentPhotoQuadrilateral{corners_};
    }

    [[nodiscard]] std::size_t corner_count() const noexcept { return corner_count_; }

    void set_suggested_corners(const rectifier::DocumentPhotoQuadrilateral& quadrilateral) {
        corners_ = quadrilateral.corners;
        corner_count_ = corners_.size();
        drag_index_ = -1;
        active_corner_ = -1;
        keyboard_edit_active_ = false;
        redraw();
    }

    int handle(int event) override {
        switch (event) {
        case FL_FOCUS:
        case FL_UNFOCUS:
            if (!interactive_) return 0;
            redraw();
            return 1;
        case FL_PUSH:
            if (interactive_) (void)take_focus();
            break;
        default:
            break;
        }
        if (!interactive_ || image_ == nullptr) return Fl_Widget::handle(event);
        switch (event) {
        case FL_PUSH:
            if (Fl::event_button() != FL_LEFT_MOUSE) return 0;
            keyboard_edit_active_ = false;
            if (corner_count_ < corners_.size()) {
                rectifier::DocumentPhotoPoint point{};
                if (!map_event_to_image(point)) return 0;
                corners_[corner_count_] = point;
                ++corner_count_;
                active_corner_ = static_cast<int>(corner_count_) - 1;
                notify_corners();
                redraw();
                return 1;
            }
            drag_index_ = nearest_corner(Fl::event_x(), Fl::event_y());
            if (drag_index_ >= 0) {
                active_corner_ = drag_index_;
                rectifier::DocumentPhotoPoint point{};
                if (map_event_to_image(point)) corners_[static_cast<std::size_t>(drag_index_)] = point;
                notify_corners();
                redraw();
                return 1;
            }
            return 0;
        case FL_DRAG:
            if (drag_index_ < 0) return 0;
            update_dragged_corner();
            return 1;
        case FL_RELEASE:
            if (drag_index_ < 0) return 0;
            update_dragged_corner();
            drag_index_ = -1;
            return 1;
        case FL_KEYDOWN:
            return handle_key();
        default:
            return Fl_Widget::handle(event);
        }
    }

    void draw() override {
        draw_box();
        fl_push_clip(x() + 1, y() + 1, w() - 2, h() - 2);
        const auto placement = image_rect();
        if (image_ != nullptr && placement.width > 0 && placement.height > 0) {
            image_->draw(placement.x, placement.y, placement.width, placement.height);
            if (interactive_) draw_corners(placement);
        } else {
            fl_color(fl_rgb_color(106U, 116U, 122U));
            fl_font(FL_HELVETICA, 12);
            fl_draw(interactive_ ? "Choose a document photograph to begin." : "Rectified review preview appears here.",
                    x() + 14, y() + 12, w() - 28, h() - 24, FL_ALIGN_CENTER | FL_ALIGN_WRAP);
        }
        fl_pop_clip();
        if (interactive_) {
            draw_keyboard_hint(*this, kRectifierKeyboardHint);
            if (Fl::focus() == this) draw_focus();
        }
    }

private:
    struct ImageRect { int x{}; int y{}; int width{}; int height{}; };

    [[nodiscard]] ImageRect image_rect() const noexcept {
        if (image_ == nullptr || image_width_ == 0U || image_height_ == 0U || w() < 4 || h() < 4) return {};
        const double available_width = static_cast<double>(w() - 20);
        const double available_height = static_cast<double>(h() - 20);
        const double scale = std::min(available_width / static_cast<double>(image_width_),
                                      available_height / static_cast<double>(image_height_));
        if (!std::isfinite(scale) || scale <= 0.0) return {};
        const int draw_width = std::max(1, static_cast<int>(std::lround(image_width_ * scale)));
        const int draw_height = std::max(1, static_cast<int>(std::lround(image_height_ * scale)));
        return {x() + (w() - draw_width) / 2, y() + (h() - draw_height) / 2,
                draw_width, draw_height};
    }

    [[nodiscard]] bool map_event_to_image(rectifier::DocumentPhotoPoint& point) const noexcept {
        if (image_width_ < 2U || image_height_ < 2U) return false;
        const auto placement = image_rect();
        if (placement.width <= 1 || placement.height <= 1) return false;
        const int event_x = Fl::event_x();
        const int event_y = Fl::event_y();
        if (event_x < placement.x || event_y < placement.y ||
            event_x > placement.x + placement.width - 1 || event_y > placement.y + placement.height - 1) return false;
        point.x = static_cast<double>(event_x - placement.x) * static_cast<double>(image_width_ - 1U) /
                  static_cast<double>(placement.width - 1);
        point.y = static_cast<double>(event_y - placement.y) * static_cast<double>(image_height_ - 1U) /
                  static_cast<double>(placement.height - 1);
        return std::isfinite(point.x) && std::isfinite(point.y);
    }

    [[nodiscard]] int nearest_corner(int mouse_x, int mouse_y) const noexcept {
        const auto placement = image_rect();
        int selected = -1;
        double selected_distance = 18.0 * 18.0;
        for (std::size_t index = 0U; index < corner_count_; ++index) {
            const auto& point = corners_[index];
            const double screen_x = placement.x + point.x * static_cast<double>(placement.width - 1) /
                static_cast<double>(image_width_ - 1U);
            const double screen_y = placement.y + point.y * static_cast<double>(placement.height - 1) /
                static_cast<double>(image_height_ - 1U);
            const double dx = screen_x - static_cast<double>(mouse_x);
            const double dy = screen_y - static_cast<double>(mouse_y);
            const double distance_squared = dx * dx + dy * dy;
            if (distance_squared <= selected_distance) {
                selected_distance = distance_squared;
                selected = static_cast<int>(index);
            }
        }
        return selected;
    }

    void update_dragged_corner() {
        rectifier::DocumentPhotoPoint point{};
        if (map_event_to_image(point)) {
            corners_[static_cast<std::size_t>(drag_index_)] = point;
            notify_corners();
            redraw();
        }
    }

    void draw_corners(const ImageRect& placement) const {
        if (corner_count_ == 0U) return;
        const auto screen_point = [&](std::size_t index) {
            const auto& point = corners_[index];
            return std::pair<int, int>{
                placement.x + static_cast<int>(std::lround(point.x * static_cast<double>(placement.width - 1) /
                                                            static_cast<double>(image_width_ - 1U))),
                placement.y + static_cast<int>(std::lround(point.y * static_cast<double>(placement.height - 1) /
                                                            static_cast<double>(image_height_ - 1U)))};
        };
        fl_line_style(FL_SOLID, 2);
        fl_color(fl_rgb_color(21U, 150U, 132U));
        for (std::size_t index = 1U; index < corner_count_; ++index) {
            const auto from = screen_point(index - 1U);
            const auto to = screen_point(index);
            fl_line(from.first, from.second, to.first, to.second);
        }
        if (corner_count_ == corners_.size()) {
            const auto from = screen_point(corner_count_ - 1U);
            const auto to = screen_point(0U);
            fl_line(from.first, from.second, to.first, to.second);
        }
        fl_line_style(0);
        for (std::size_t index = 0U; index < corner_count_; ++index) {
            const auto [cx, cy] = screen_point(index);
            const bool selected = Fl::focus() == this &&
                static_cast<int>(index) == active_corner_;
            fl_color(FL_WHITE);
            fl_pie(cx - 9, cy - 9, 18, 18, 0.0, 360.0);
            fl_color(selected ? fl_rgb_color(255U, 140U, 0U) : fl_rgb_color(21U, 150U, 132U));
            fl_pie(cx - 6, cy - 6, 12, 12, 0.0, 360.0);
            fl_color(FL_WHITE);
            fl_font(FL_HELVETICA_BOLD, 12);
            const std::string label = std::to_string(index + 1U);
            fl_draw(label.c_str(), cx + 8, cy - 7);
        }
    }

    int handle_key() {
        if (image_width_ == 0U || image_height_ == 0U) return 0;
        const bool shift = (Fl::event_state() & FL_SHIFT) != 0;
        const int step = shift ? 10 : 1;
        switch (Fl::event_key()) {
        case FL_Left: move_active_corner(-step, 0); return 1;
        case FL_Right: move_active_corner(step, 0); return 1;
        case FL_Up: move_active_corner(0, -step); return 1;
        case FL_Down: move_active_corner(0, step); return 1;
        case 'n':
        case 'N':
            if (corner_count_ != 0U) {
                active_corner_ = active_corner_ < 0
                    ? 0 : (active_corner_ + 1) % static_cast<int>(corner_count_);
                redraw();
            }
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
        if (corner_count_ == 0U) {
            begin_keyboard_edit();
            corners_[0] = {static_cast<double>(image_width_) / 2.0,
                           static_cast<double>(image_height_) / 2.0};
            corner_count_ = 1U;
            active_corner_ = 0;
        }
        if (active_corner_ < 0 || static_cast<std::size_t>(active_corner_) >= corner_count_)
            active_corner_ = 0;
        begin_keyboard_edit();
        auto& point = corners_[static_cast<std::size_t>(active_corner_)];
        const double maximum_x = static_cast<double>(image_width_ - 1U);
        const double maximum_y = static_cast<double>(image_height_ - 1U);
        point.x = std::clamp(point.x + static_cast<double>(dx), 0.0, maximum_x);
        point.y = std::clamp(point.y + static_cast<double>(dy), 0.0, maximum_y);
        notify_corners();
        redraw();
    }

    void begin_keyboard_edit() {
        if (keyboard_edit_active_) return;
        saved_corners_ = corners_;
        saved_corner_count_ = corner_count_;
        saved_active_corner_ = active_corner_;
        keyboard_edit_active_ = true;
    }

    void commit_keyboard_edit() {
        if (!keyboard_edit_active_) return;
        keyboard_edit_active_ = false;
        notify_corners();
    }

    int cancel_keyboard_edit() {
        if (!keyboard_edit_active_) return 0;
        corners_ = saved_corners_;
        corner_count_ = saved_corner_count_;
        active_corner_ = saved_active_corner_;
        keyboard_edit_active_ = false;
        notify_corners();
        redraw();
        return 1;
    }

    void notify_corners() {
        if (corner_callback_) corner_callback_();
    }

    Fl_RGB_Image* image_{};
    std::uint32_t image_width_{};
    std::uint32_t image_height_{};
    std::array<rectifier::DocumentPhotoPoint, 4U> corners_{};
    std::size_t corner_count_{};
    int drag_index_{-1};
    int active_corner_{-1};
    int saved_active_corner_{-1};
    std::array<rectifier::DocumentPhotoPoint, 4U> saved_corners_{};
    std::size_t saved_corner_count_{};
    bool keyboard_edit_active_{};
    bool interactive_{};
    std::function<void()> corner_callback_;
};

} // namespace

class DocumentPhotoRectifierWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, DocumentPhotoRectifierWorkspaceDependencies dependencies)
        : parent_tabs_(&parent_tabs), dependencies_(std::move(dependencies)) {
        if (!dependencies_.choose_image) dependencies_.choose_image = choose_image;
        if (!dependencies_.choose_destination) dependencies_.choose_destination = choose_image_destination;
        if (!dependencies_.decode_image) {
            dependencies_.decode_image = [](const std::filesystem::path& path,
                                             const rectifier::RasterImageDecodeOptions& options,
                                             std::stop_token token) {
                return rectifier::decode_raster_image_file(path, options, token);
            };
        }
        if (!dependencies_.detect_corners) {
            dependencies_.detect_corners = [](const rectifier::DocumentPhotoRasterView& image,
                                               const rectifier::DocumentPhotoCornerDetectionOptions& options,
                                               std::stop_token token) {
                return rectifier::detect_document_photo_quadrilateral(image, options, token);
            };
        }
        if (!dependencies_.rectify) {
            dependencies_.rectify = [](const rectifier::DocumentPhotoRasterView& image,
                                       const rectifier::DocumentPhotoQuadrilateral& corners,
                                       const rectifier::DocumentPhotoRectifierOptions& options,
                                       std::stop_token token) {
                return rectifier::rectify_document_photo(image, corners, options, token);
            };
        }
        build_page();
    }

    ~Impl() {
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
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

    static void settings_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->clear_result();
            self->set_status("Rectification options changed. Run the preview again to refresh the result.");
            self->update_controls();
        }
    }

    static void review_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->update_controls();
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
        const int third = (full - gap * 2) / 3;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Document Photo Rectifier");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 14, full, 40,
            "Straighten a document photo using suggested or manually selected page corners. Inspect the corrected preview and confirm review before saving a new PNG or PPM copy.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = new Fl_Button(left, y + 59, 188, 30, "Choose document photo...");
        choose_button_->tooltip("Select one local PNG, JPEG, BMP, TIFF, or WebP raster image. Its path remains hidden.");
        detect_button_ = new Fl_Button(left + 200, y + 59, 150, 30, "Suggest corners");
        detect_button_->tooltip("Run bounded local edge and line analysis. Suggestions may be wrong; inspect and drag each page corner.");
        source_status_ = new Fl_Box(left + 362, y + 61, std::max(100, full - 362), 25,
            "No image selected. File name and path stay hidden.");
        source_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        source_status_->labelsize(11);

        auto* options_caption = new Fl_Box(left, y + 95, full, 19, "Optional corrections (all are reviewable and may be disabled)");
        options_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        options_caption->labelsize(11);

        const std::array<const char*, 3U> option_labels{{"Page orientation", "Uneven light / shadow", "Near-white cleanup"}};
        const std::array<int, 3U> option_x{{left, left + third + gap, left + 2 * (third + gap)}};
        const std::array<int, 3U> option_width{{third, third, full - 2 * (third + gap)}};
        std::array<Fl_Choice**, 3U> option_fields{{&orientation_choice_, &illumination_choice_, &background_choice_}};
        for (std::size_t i = 0U; i < option_labels.size(); ++i) {
            auto* label = new Fl_Box(option_x[i], y + 116, option_width[i], 17, option_labels[i]);
            label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            label->labelsize(10);
            *option_fields[i] = new Fl_Choice(option_x[i], y + 134, option_width[i], 28);
        }
        orientation_choice_->add("Upright");
        orientation_choice_->add("Rotate 90° clockwise");
        orientation_choice_->add("Rotate 180°");
        orientation_choice_->add("Rotate 270° clockwise");
        orientation_choice_->value(0);
        orientation_choice_->tooltip("Applied after cropping and perspective correction. It does not infer the page's text orientation.");
        illumination_choice_->add("Off");
        illumination_choice_->add("Mild (0.25)");
        illumination_choice_->add("Moderate (0.50)");
        illumination_choice_->add("Strong (0.75)");
        illumination_choice_->value(0);
        illumination_choice_->tooltip("Optional coarse low-frequency paper-field normalization. It may reduce gradual shading or shadows, but does not remove sharply bounded shadows.");
        background_choice_->add("Off");
        background_choice_->add("Whiten ≥ 230");
        background_choice_->add("Whiten ≥ 240");
        background_choice_->add("Whiten ≥ 250");
        background_choice_->value(0);
        background_choice_->tooltip("Pixels with all RGB channels at or above the chosen threshold become white. This can erase pale marks or texture; inspect the preview.");
        for (Fl_Choice* choice : {orientation_choice_, illumination_choice_, background_choice_})
            choice->callback(settings_callback, this);

        auto* curvature_caption = new Fl_Box(left, y + 164, full, 17,
            "Approximate page curl · 0% leaves that edge uncorrected; range 0–15% of estimated page height");
        curvature_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        curvature_caption->labelsize(10);
        const int curve_half = (full - gap) / 2;
        auto* top_sag_label = new Fl_Box(left, y + 181, curve_half, 15, "Top-edge inward sag");
        top_sag_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        top_sag_label->labelsize(10);
        auto* bottom_sag_label = new Fl_Box(left + curve_half + gap, y + 181,
            curve_half, 15, "Bottom-edge inward sag");
        bottom_sag_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        bottom_sag_label->labelsize(10);
        top_sag_slider_ = new Fl_Value_Slider(left, y + 196, curve_half, 27);
        bottom_sag_slider_ = new Fl_Value_Slider(left + curve_half + gap, y + 196, curve_half, 27);
        for (Fl_Value_Slider* slider : {top_sag_slider_, bottom_sag_slider_}) {
            slider->type(FL_HORIZONTAL);
            slider->bounds(0.0, 0.15);
            slider->step(0.01);
            slider->value(0.0);
            slider->precision(2);
            slider->callback(settings_callback, this);
        }
        top_sag_slider_->tooltip("Half-sine inward displacement of the top edge, as a fraction of estimated page height. Set to 0 for no top-edge correction.");
        bottom_sag_slider_->tooltip("Half-sine inward displacement of the bottom edge, as a fraction of estimated page height. Set to 0 for no bottom-edge correction.");

        rectify_button_ = new Fl_Button(left, y + 228, 157, 30, "Rectify & preview");
        reset_button_ = new Fl_Button(left + 168, y + 228, 126, 30, "Reset corners");
        cancel_button_ = new Fl_Button(left + 305, y + 228, 92, 30, "Cancel");
        cancel_button_->deactivate();
        export_button_ = new Fl_Button(left + 408, y + 228, 182, 30, "Export reviewed copy...");
        export_button_->deactivate();
        auto* privacy = new Fl_Box(left + 602, y + 227, std::max(100, full - 602), 34,
            "Local only. No source path is displayed.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(10);

        review_check_ = new Fl_Check_Button(left, y + 263, 340, 22,
            "I reviewed the before and after images");
        review_check_->deactivate();
        review_check_->callback(review_callback, this);
        status_ = new Fl_Box(left + 350, y + 263, full - 350, 24, "Choose a local document photo to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Multiline_Output(left, y + 290, full, 61,
            "Input is bounded to 64 MiB, 16 million pixels, and 8,192 pixels per side. Automatic corner suggestions are approximate; inspect and refine them or select the four page corners manually. Page-curl controls model only simple top and bottom edge sag; arbitrary curvature correction is unsupported.");
        summary_->readonly(true);
        summary_->textsize(10);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        const int half = (full - 14) / 2;
        auto* input_caption = new Fl_Box(left, y + 355, half, 19, "Source photo · inspect suggestions or click four corners");
        input_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        input_caption->labelsize(10);
        auto* output_caption = new Fl_Box(left + half + 14, y + 355, half, 19, "Rectified result · review before export");
        output_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        output_caption->labelsize(10);
        const int canvas_y = y + 376;
        const int canvas_height = std::max(190, height - 562);
        source_canvas_ = new RectifierCanvas(left, canvas_y, half, canvas_height, true);
        output_canvas_ = new RectifierCanvas(left + half + 14, canvas_y, half, canvas_height, false);
        source_canvas_->set_corner_callback([this] { corners_changed(); });

        details_ = new Fl_Multiline_Output(left, canvas_y + canvas_height + 10, full,
            std::max(50, y + height - 18 - (canvas_y + canvas_height + 10)),
            "Corner suggestions are heuristic and require visual review. Manual corner selection remains available after reset. The optional top/bottom page-curl approximation is limited to inward half-sine edge sag. PNG and PPM copies omit source metadata; pixel changes may invalidate embedded credentials. Animated inputs use the first decoded frame. POSIX network mounts cannot be classified portably.");
        details_->readonly(true);
        details_->textsize(10);
        details_->color(fl_rgb_color(248U, 249U, 250U));

        bind(choose_button_, Action::choose_image, 0U);
        bind(detect_button_, Action::detect_corners, 1U);
        bind(rectify_button_, Action::rectify, 2U);
        bind(reset_button_, Action::reset_corners, 3U);
        bind(cancel_button_, Action::cancel, 4U);
        bind(export_button_, Action::export_image, 5U);

        page_->end();
        parent_tabs_->end();
        update_controls();
    }

    void set_status(std::string_view message) {
        const std::string safe(message.substr(0U, 512U));
        status_->copy_label(safe.c_str());
    }

    void update_controls() {
        if (busy_) {
            choose_button_->deactivate();
            detect_button_->deactivate();
            rectify_button_->deactivate();
            reset_button_->deactivate();
            orientation_choice_->deactivate();
            illumination_choice_->deactivate();
            background_choice_->deactivate();
            top_sag_slider_->deactivate();
            bottom_sag_slider_->deactivate();
            export_button_->deactivate();
            review_check_->deactivate();
            source_canvas_->deactivate();
            cancel_button_->activate();
            return;
        }
        choose_button_->activate();
        const bool has_source = source_image_ != nullptr;
        if (has_source) detect_button_->activate();
        else detect_button_->deactivate();
        const bool has_quad = has_source && source_canvas_->quadrilateral().has_value();
        if (has_quad) rectify_button_->activate();
        else rectify_button_->deactivate();
        if (has_source) reset_button_->activate();
        else reset_button_->deactivate();
        orientation_choice_->activate();
        illumination_choice_->activate();
        background_choice_->activate();
        top_sag_slider_->activate();
        bottom_sag_slider_->activate();
        const bool reviewable_result = result_ != nullptr && preview_available_;
        if (reviewable_result) review_check_->activate();
        else { review_check_->value(0); review_check_->deactivate(); }
        if (reviewable_result && review_check_->value() != 0) export_button_->activate();
        else export_button_->deactivate();
        if (has_source) source_canvas_->activate();
        else source_canvas_->deactivate();
        cancel_button_->deactivate();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_image: choose_source(); break;
        case Action::detect_corners: start_corner_detection(); break;
        case Action::rectify: start_rectification(); break;
        case Action::reset_corners:
            if (!busy_ && source_image_) {
                clear_result();
                detection_.reset();
                source_canvas_->reset_corners();
                set_status("Corner selection was reset. Request a new suggestion or select the four page corners clockwise from the top-left.");
                update_controls();
            }
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The source image remains unchanged.");
            }
            break;
        case Action::export_image: choose_export_destination(); break;
        }
    }

    void clear_result() {
        output_canvas_->set_image(nullptr, 0U, 0U);
        preview_image_.reset();
        result_.reset();
        preview_available_ = false;
        review_check_->value(0);
        details_->value("No rectified result is available. Inspect or manually select four corners, generate a fresh preview, and confirm that you reviewed it before export. The source is unchanged.");
        update_controls();
    }

    void choose_source() {
        if (busy_) return;
        std::string error;
        const auto selected = dependencies_.choose_image(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (!is_ordinary_local_image(*selected, error)) {
            set_status(error);
            return;
        }
        source_path_ = *selected;
        clear_result();
        source_canvas_->set_image(nullptr, 0U, 0U);
        source_image_.reset();
        source_display_image_.reset();
        source_status_->copy_label("Image selected (file name and path hidden).");
        start_load();
    }

    void start_load() {
        if (busy_ || !source_path_) return;
        std::string error;
        if (!is_ordinary_local_image(*source_path_, error)) {
            set_status(error);
            return;
        }
        const auto path = *source_path_;
        rectifier::RasterImageDecodeOptions options;
        options.maximum_input_bytes = rectifier::kDocumentPhotoRectifierMaximumBytes;
        options.maximum_pixels = rectifier::kDocumentPhotoRectifierMaximumPixels;
        options.maximum_dimension = rectifier::kDocumentPhotoRectifierMaximumDimension;
        options.maximum_output_bytes = rectifier::kDocumentPhotoRectifierMaximumBytes;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_controls();
        summary_->value("Decoding the explicitly selected local image within 64 MiB, 16 million pixels, and 8,192 pixels per side. No source file will be changed.");
        details_->value("Loading is cancellable. Supported inputs are PNG, JPEG, BMP, TIFF, and WebP still rasters; animation inputs use the first decoded frame.");
        set_status("Decoding the selected image locally...");
        schedule_poll();
        const auto decode = dependencies_.decode_image;
        try {
            worker_ = std::jthread([this, path, options, token, decode](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = Completion::Kind::load;
                try {
                    auto decoded = decode(path, options, token);
                    if (const auto* decode_error = std::get_if<nudglet::OperationError>(&decoded))
                        completion.error = *decode_error;
                    else if (thread_stop.stop_requested() || token.stop_requested())
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Image loading was cancelled.");
                    else completion.decoded = std::get<rectifier::DecodedRasterImage>(std::move(decoded));
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image loading stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image loading stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.kind = Completion::Kind::load;
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Image loading was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            stop_after_worker_start_failure("The local image-loading worker could not be started.");
        }
    }

    [[nodiscard]] bool read_options(rectifier::DocumentPhotoRectifierOptions& options) const noexcept {
        switch (orientation_choice_->value()) {
        case 1: options.orientation = rectifier::DocumentPhotoOrientation::clockwise_90; break;
        case 2: options.orientation = rectifier::DocumentPhotoOrientation::clockwise_180; break;
        case 3: options.orientation = rectifier::DocumentPhotoOrientation::clockwise_270; break;
        default: options.orientation = rectifier::DocumentPhotoOrientation::upright; break;
        }
        switch (illumination_choice_->value()) {
        case 1: options.illumination_correction_strength = 0.25; break;
        case 2: options.illumination_correction_strength = 0.50; break;
        case 3: options.illumination_correction_strength = 0.75; break;
        default: options.illumination_correction_strength = 0.0; break;
        }
        switch (background_choice_->value()) {
        case 1: options.background_whiten_threshold = 230U; break;
        case 2: options.background_whiten_threshold = 240U; break;
        case 3: options.background_whiten_threshold = 250U; break;
        default: options.background_whiten_threshold.reset(); break;
        }
        options.maximum_input_bytes = rectifier::kDocumentPhotoRectifierMaximumBytes;
        options.maximum_output_bytes = rectifier::kDocumentPhotoRectifierMaximumBytes;
        options.maximum_pixels = rectifier::kDocumentPhotoRectifierMaximumPixels;
        options.maximum_dimension = rectifier::kDocumentPhotoRectifierMaximumDimension;
        options.top_edge_sag_fraction = top_sag_slider_->value();
        options.bottom_edge_sag_fraction = bottom_sag_slider_->value();
        return true;
    }

    void start_corner_detection() {
        if (busy_ || !source_image_) return;
        const auto source = source_image_;
        rectifier::DocumentPhotoCornerDetectionOptions options;
        options.maximum_input_bytes = rectifier::kDocumentPhotoRectifierMaximumBytes;
        options.maximum_pixels = rectifier::kDocumentPhotoRectifierMaximumPixels;
        options.maximum_dimension = rectifier::kDocumentPhotoRectifierMaximumDimension;
        options.maximum_analysis_dimension = 1'024U;
        clear_result();
        detection_.reset();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_controls();
        summary_->value("Analyzing a downsampled copy of the selected raster for four page-like boundaries. This is a heuristic suggestion; inspect and refine all corners before rectifying.");
        details_->value("Corner suggestions use bounded Sobel edges and a Hough line accumulator with at most 2,048 pixels on the long edge. Low-contrast, borderless, curved, cluttered, or occluded pages may not produce a reliable result. Manual corner selection remains available.");
        set_status("Suggesting corners locally. This may take a moment...");
        schedule_poll();
        const auto detect = dependencies_.detect_corners;
        try {
            worker_ = std::jthread([this, source, options, token, detect](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = Completion::Kind::detect;
                try {
                    const rectifier::DocumentPhotoRasterView raster{source->rgb24, source->width,
                        source->height, source->row_stride};
                    auto detected = detect(raster, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&detected)) completion.error = *error;
                    else if (thread_stop.stop_requested() || token.stop_requested())
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Corner detection was cancelled.");
                    else completion.detection = std::get<rectifier::DocumentPhotoCornerDetection>(std::move(detected));
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Corner detection stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Corner detection stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.kind = Completion::Kind::detect;
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Corner detection was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            stop_after_worker_start_failure("The local corner-suggestion worker could not be started.");
        }
    }

    void start_rectification() {
        if (busy_ || !source_image_) return;
        const auto quadrilateral = source_canvas_->quadrilateral();
        if (!quadrilateral) {
            set_status("Select all four page corners in order before rectifying.");
            return;
        }
        rectifier::DocumentPhotoRectifierOptions options;
        (void)read_options(options);
        clear_result();
        const auto source = source_image_;
        const auto selected_corners = *quadrilateral;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_controls();
        summary_->value("Mapping the selected document quadrilateral into a rectangular review preview. The selected source raster remains unchanged.");
        details_->value("Perspective correction, crop, orientation, optional top/bottom half-sine page-curl approximation, low-frequency illumination normalization, and conservative near-white cleanup are processed locally. The curvature model is user-set and cannot recover lost detail.");
        set_status("Rectifying the selected page locally...");
        schedule_poll();
        const auto rectify = dependencies_.rectify;
        try {
            worker_ = std::jthread([this, source, selected_corners, options, token, rectify](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = Completion::Kind::rectify;
                try {
                    const rectifier::DocumentPhotoRasterView view{source->rgb24, source->width,
                        source->height, source->row_stride};
                    auto processed = rectify(view, selected_corners, options, token);
                    if (const auto* process_error = std::get_if<nudglet::OperationError>(&processed))
                        completion.error = *process_error;
                    else if (thread_stop.stop_requested() || token.stop_requested())
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Rectification was cancelled.");
                    else completion.result = std::get<rectifier::DocumentPhotoRectifierResult>(std::move(processed));
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Rectification stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Rectification stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.kind = Completion::Kind::rectify;
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Rectification was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            stop_after_worker_start_failure("The local rectification worker could not be started.");
        }
    }

    void choose_export_destination() {
        if (busy_ || !result_ || !preview_available_ || review_check_->value() == 0) return;
        std::string error;
        const auto destination = dependencies_.choose_destination(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!destination) return;
        if (!valid_new_image_destination(*destination, error)) {
            set_status(error);
            return;
        }
        start_export(*destination);
    }

    void start_export(const std::filesystem::path& destination) {
        if (busy_ || !result_ || !preview_available_ || review_check_->value() == 0) return;
        auto extension = destination.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
        const ExportFormat format = extension == ".ppm" ? ExportFormat::ppm : ExportFormat::png;
        const auto retained_result = result_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_controls();
        const char* format_name = format == ExportFormat::ppm ? "PPM" : "PNG";
        summary_->value((std::string("Encoding the reviewed rectified pixels as a standalone ") + format_name +
            ". The source image remains unchanged; embedded source metadata is not copied.").c_str());
        details_->value("Export uses exclusive creation, bounded writes, a disk flush, and byte-for-byte read-back verification. Existing destinations are never replaced. Pixel edits may invalidate embedded credentials.");
        set_status(std::string("Encoding and writing a new ") + format_name + " locally...");
        schedule_poll();
        try {
            worker_ = std::jthread([this, retained_result, destination, format, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = Completion::Kind::export_image;
                completion.export_format = format;
                try {
                    const auto& image = retained_result->preview;
                    const auto width = static_cast<std::size_t>(image.width);
                    const auto height = static_cast<std::size_t>(image.height);
                    if (image.width == 0U || image.height == 0U ||
                        width > rectifier::kDocumentPhotoRectifierMaximumPixels / height ||
                        width > std::numeric_limits<std::size_t>::max() / 3U ||
                        image.row_stride < width * 3U || height > std::numeric_limits<std::size_t>::max() / image.row_stride ||
                        image.rgb24.size() < image.row_stride * height) {
                        completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                            "The retained rectified raster is outside the bounded export limits.");
                    } else {
                        nudglet::OperationResult<std::vector<std::uint8_t>> encoded;
                        if (format == ExportFormat::ppm) {
                            encoded = rectifier::encode_document_photo_preview_ppm(
                                image, rectifier::kDocumentPhotoRectifierMaximumPreviewBytes, token);
                        } else {
                            const auto pixel_count = width * height;
                            if (pixel_count > rectifier::kRasterImageEncoderMaximumOutputBytes / 4U) {
                                completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                    "The retained rectified raster exceeds the bounded PNG export limits.");
                            } else {
                                std::vector<std::uint8_t> rgba(pixel_count * 4U);
                                for (std::size_t pixel = 0U; pixel < pixel_count; ++pixel) {
                                    if ((pixel & 4095U) == 0U && (thread_stop.stop_requested() || token.stop_requested())) {
                                        completion.error = make_error(nudglet::OperationErrorCode::cancelled, "PNG export was cancelled.");
                                        break;
                                    }
                                    const auto row = pixel / width, column = pixel % width;
                                    const auto from = row * image.row_stride + column * 3U, to = pixel * 4U;
                                    rgba[to] = image.rgb24[from]; rgba[to + 1U] = image.rgb24[from + 1U];
                                    rgba[to + 2U] = image.rgb24[from + 2U]; rgba[to + 3U] = 255U;
                                }
                                if (!completion.error) encoded = rectifier::encode_raster_png(
                                    {image.width, image.height, width * 4U, rgba},
                                    rectifier::kRasterImageEncoderMaximumOutputBytes, token);
                            }
                        }
                        if (!completion.error) {
                            if (const auto* encode_error = std::get_if<nudglet::OperationError>(&encoded)) completion.error = *encode_error;
                            else if (thread_stop.stop_requested() || token.stop_requested()) completion.error = make_error(
                                nudglet::OperationErrorCode::cancelled, "Image export was cancelled.");
                            else {
                                std::string write_error;
                                const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
                                if (!write_new_verified_image(destination, bytes, token, write_error))
                                    completion.error = make_error(token.stop_requested() ? nudglet::OperationErrorCode::cancelled :
                                        nudglet::OperationErrorCode::io_error,
                                        write_error.empty() ? "The new image could not be safely written." : std::move(write_error));
                                else completion.export_succeeded = true;
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image export stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Image export stopped after an internal processing error.");
                }
                if ((thread_stop.stop_requested() || token.stop_requested()) && !completion.export_succeeded) {
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Image export was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            stop_after_worker_start_failure("The local image-export worker could not be started.");
        }
    }

    void stop_after_worker_start_failure(std::string_view message) {
        busy_ = false;
        if (poll_scheduled_) {
            Fl::remove_timeout(poll_callback, this);
            poll_scheduled_ = false;
        }
        update_controls();
        set_status(message);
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
        busy_ = false;

        if (completion->kind == Completion::Kind::export_image) {
            const char* format_name = completion->export_format == ExportFormat::ppm ? "PPM" : "PNG";
            update_controls();
            if (completion->error) {
                if (completion->error->code == nudglet::OperationErrorCode::cancelled)
                    set_status(std::string(format_name) + " export was cancelled. Any incomplete file created by this operation was removed where possible.");
                else set_status(std::string("The new ") + format_name + " could not be written and read-back verified. Choose another destination or try again.");
            } else if (completion->export_succeeded) {
                set_status(std::string("A new ") + format_name + " was written and read-back verified. The source image was not changed.");
                summary_->value((std::string("The reviewed rectified pixels were saved to a new ") + format_name +
                    ". The source image remains unchanged; the export does not retain EXIF, ICC, or other source metadata. Pixel edits may invalidate embedded credentials.").c_str());
            } else set_status(std::string(format_name) + " export returned no verified output.");
            return;
        }

        if (completion->error) {
            const bool loading = completion->kind == Completion::Kind::load;
            const bool detecting = completion->kind == Completion::Kind::detect;
            const auto message = detecting && completion->error->code == nudglet::OperationErrorCode::unsupported
                ? std::string("No clear page boundary was detected. Select the four corners manually or try a clearer image.")
                : safe_error(completion->error->code, loading);
            if (loading) {
                source_status_->copy_label("Image could not be loaded (file name and path hidden).");
                summary_->value("No complete decoded image was retained. The source file was not changed.");
            } else if (detecting) {
                summary_->value("No corner suggestion was retained. Existing manual corner selection, if any, remains available. No source pixels or files were changed.");
            } else {
                summary_->value("No complete rectified preview was retained. The source raster and selected corners remain available for another attempt.");
            }
            details_->value(message.c_str());
            set_status(message);
            update_controls();
            return;
        }

        if (completion->kind == Completion::Kind::detect) {
            if (!completion->detection) {
                set_status("Corner detection returned no suggestion. Select corners manually.");
                update_controls();
                return;
            }
            detection_ = *completion->detection;
            source_canvas_->set_suggested_corners(detection_->quadrilateral);
            std::ostringstream report;
            report.imbue(std::locale::classic());
            report << "Suggested page boundary (heuristic confidence " << number(detection_->confidence * 100.0)
                   << "%, edge support " << number(detection_->edge_support * 100.0)
                   << "%). This score is not a probability. Inspect each numbered corner and drag it to the page edge; manual selection remains available after reset.";
            summary_->value(report.str().c_str());
            details_->value("The automatic result is only a starting point. Background edges, text, shadows, low contrast, curved pages, or partial occlusion can mislead detection. Rectification uses the visible corner positions and still requires review before export.");
            set_status("Corner suggestions are ready. Inspect all four points and drag any that do not match the document boundary.");
            update_controls();
            return;
        }

        if (completion->kind == Completion::Kind::load) {
            if (!completion->decoded) {
                set_status("Image loading returned no complete raster.");
                update_controls();
                return;
            }
            source_image_ = std::make_shared<rectifier::DecodedRasterImage>(std::move(*completion->decoded));
            try {
                source_display_image_ = std::make_unique<Fl_RGB_Image>(source_image_->rgb24.data(),
                    static_cast<int>(source_image_->width), static_cast<int>(source_image_->height), 3);
                if (source_display_image_->fail()) source_display_image_.reset();
            } catch (const std::exception&) {
                source_display_image_.reset();
            }
            if (!source_display_image_) {
                source_canvas_->set_image(nullptr, 0U, 0U);
                source_status_->copy_label("Image loaded but a review preview could not be allocated.");
                summary_->value("The bounded raster was decoded, but the source preview could not be created. Corner selection and rectification are unavailable until a display preview can be allocated.");
                set_status("The source preview could not be allocated; no rectification was performed.");
                update_controls();
                return;
            }
            source_canvas_->set_image(source_display_image_.get(), source_image_->width, source_image_->height);
            source_status_->copy_label("Image ready (file name and path hidden).");
            summary_->value(("Decoded " + std::to_string(source_image_->width) + " × " +
                std::to_string(source_image_->height) + " pixels. Suggest corners automatically or select four clockwise from the top-left. Animated inputs use their first decoded frame.").c_str());
            details_->value("The loaded raster is held in memory for local preview and processing. No source file is modified. PNG and PPM exports omit source metadata; pixel changes may invalidate embedded credentials.");
            set_status("Image loaded. Suggest corners, or select four document corners manually and drag to refine.");
            update_controls();
            return;
        }

        if (!completion->result) {
            set_status("Rectification returned no complete preview.");
            update_controls();
            return;
        }
        result_ = std::make_shared<rectifier::DocumentPhotoRectifierResult>(std::move(*completion->result));
        try {
            preview_image_ = std::make_unique<Fl_RGB_Image>(result_->preview.rgb24.data(),
                static_cast<int>(result_->preview.width), static_cast<int>(result_->preview.height), 3);
            preview_available_ = !preview_image_->fail();
            if (!preview_available_) preview_image_.reset();
        } catch (const std::exception&) {
            preview_image_.reset();
            preview_available_ = false;
        }
        if (preview_available_) {
            output_canvas_->set_image(preview_image_.get(), result_->preview.width, result_->preview.height);
            render_result_details(*result_);
            review_check_->value(0);
            set_status("Rectification preview is ready. Inspect both images, then confirm review before exporting.");
        } else {
            output_canvas_->set_image(nullptr, 0U, 0U);
            details_->value("Rectification completed, but the output preview could not be allocated. Export is disabled because this result cannot be reviewed in the workspace.");
            summary_->value("A rectified pixel result exists in memory but could not be displayed. The source was not changed, and no file was written.");
            set_status("The result preview could not be allocated, so export remains disabled.");
        }
        update_controls();
    }

    void render_result_details(const rectifier::DocumentPhotoRectifierResult& result) {
        const auto& metadata = result.metadata;
        std::ostringstream summary;
        summary.imbue(std::locale::classic());
        summary << "Rectified preview: " << metadata.preview_width << " × " << metadata.preview_height
                << " px; estimated page dimensions before orientation: "
                << number(metadata.estimated_document_width_pixels) << " × "
                << number(metadata.estimated_document_height_pixels) << " px.\n"
                << "Perspective correction/crop: applied from the four selected corners; orientation: "
                << (metadata.orientation_corrected ? "rotated as selected" : "upright") << "; low-frequency illumination normalization: "
                << (metadata.illumination_corrected ? "applied" : "off") << "; near-white cleanup: "
                << (metadata.background_cleanup_applied ? "applied" : "off") << "; page-curl approximation: "
                << (metadata.curvature_corrected ? "applied" : "off") << " (top "
                << number(metadata.top_edge_sag_fraction * 100.0) << "%, bottom "
                << number(metadata.bottom_edge_sag_fraction * 100.0)
                << "% of estimated page height). Review is required before export.";
        summary_->value(summary.str().c_str());

        std::ostringstream details;
        details.imbue(std::locale::classic());
        details << "Selected corners in source pixels (top-left, top-right, bottom-right, bottom-left):\n";
        for (std::size_t i = 0U; i < metadata.selected_corners.corners.size(); ++i) {
            const auto& point = metadata.selected_corners.corners[i];
            details << (i + 1U) << ". " << number(point.x) << ", " << number(point.y) << "\n";
        }
        details << "\nLimits: corner suggestions are heuristic and must be inspected; reset restores manual corner selection. Page-curl correction is an approximation using independent top and bottom half-sine inward displacement values from 0% to 15% of estimated page height; 0% leaves that edge uncorrected. It does not measure arbitrary page shape or recover detail lost to blur, occlusion, or capture. Illumination normalization estimates only a coarse background field and may affect page colors; it cannot reliably remove sharply bounded shadows. Near-white cleanup can erase pale text, marks, or paper texture. PNG and PPM exports do not retain source EXIF, ICC, ancillary metadata, or C2PA credentials; pixel changes may cause credentials to stop validating. The source remains unchanged. Export creates a new file, refuses to overwrite existing files, and requires review confirmation.";
        details_->value(details.str().c_str());
    }

    void corners_changed() {
        if (source_canvas_ == nullptr || details_ == nullptr || busy_) return;
        clear_result();
        detection_.reset();
        const auto count = source_canvas_->corner_count();
        if (count < 4U) {
            const std::array<const char*, 4U> names{{"top-left", "top-right", "bottom-right", "bottom-left"}};
            set_status(std::string("Select corner ") + std::to_string(count + 1U) + " of 4: " + names[count] + ".");
        } else {
            set_status("Four corners set. Drag any numbered point to refine it, then rectify the page.");
        }
        update_controls();
    }

    Fl_Tabs* parent_tabs_{};
    DocumentPhotoRectifierWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* detect_button_{};
    Fl_Button* rectify_button_{};
    Fl_Button* reset_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Check_Button* review_check_{};
    Fl_Choice* orientation_choice_{};
    Fl_Choice* illumination_choice_{};
    Fl_Choice* background_choice_{};
    Fl_Value_Slider* top_sag_slider_{};
    Fl_Value_Slider* bottom_sag_slider_{};
    Fl_Box* source_status_{};
    Fl_Box* status_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* details_{};
    RectifierCanvas* source_canvas_{};
    RectifierCanvas* output_canvas_{};
    std::array<ActionContext, 6U> contexts_{};
    std::optional<std::filesystem::path> source_path_;
    std::shared_ptr<rectifier::DecodedRasterImage> source_image_;
    std::shared_ptr<rectifier::DocumentPhotoRectifierResult> result_;
    std::optional<rectifier::DocumentPhotoCornerDetection> detection_;
    std::unique_ptr<Fl_RGB_Image> source_display_image_;
    std::unique_ptr<Fl_RGB_Image> preview_image_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
    bool preview_available_{};
};

DocumentPhotoRectifierWorkspace::DocumentPhotoRectifierWorkspace(
    Fl_Tabs& parent_tabs, DocumentPhotoRectifierWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

DocumentPhotoRectifierWorkspace::~DocumentPhotoRectifierWorkspace() = default;

} // namespace nudglet::desktop
