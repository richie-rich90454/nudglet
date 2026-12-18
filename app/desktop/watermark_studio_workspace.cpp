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

#include "watermark_studio_workspace.h"

#include "../watermark_studio_batch_export.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/watermark_studio.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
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
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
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
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace watermark = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumReadbackChunkBytes = 64U << 10U;
constexpr std::size_t kWriteChunkBytes = 1U << 20U;

enum class Action {
    choose_sources,
    choose_layer_image,
    choose_output_directory,
    preview,
    export_batch,
    cancel,
    clear_results
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Request {
    std::vector<std::filesystem::path> sources;
    std::optional<std::filesystem::path> layer_image_path;
    std::optional<std::filesystem::path> output_directory;
    std::size_t preview_source_index{};
    bool text_layer{true};
    std::string text;
    watermark::WatermarkColor color{255U, 255U, 255U};
    watermark::WatermarkPlacement placement{watermark::WatermarkPlacement::bottom_right};
    watermark::WatermarkExportFormat format{watermark::WatermarkExportFormat::png};
    double size_fraction{0.12};
    double opacity{0.35};
    double rotation_degrees{};
    double edge_inset_fraction{0.02};
    double custom_x_fraction{0.5};
    double custom_y_fraction{0.5};
    double tile_gap_fraction{0.35};
};

struct ExportEntry {
    std::size_t index{};
    bool succeeded{};
    bool partial{};
    std::size_t bytes{};
    std::string message;
};

struct PreviewResult {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> rgba8;
    std::size_t placements{};
};

struct Completion {
    bool preview{};
    std::optional<PreviewResult> preview_result;
    std::vector<ExportEntry> export_entries;
    std::size_t succeeded{};
    std::size_t failed{};
    std::size_t bytes_written{};
    bool cancelled{};
    std::string message;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // POSIX has no portable way to determine whether a selected mount is network-backed.
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
#else
    return path.string();
#endif
}

[[nodiscard]] std::string safe_text(std::string_view value, std::size_t maximum_bytes = 512U) {
    std::string result;
    result.reserve(std::min(value.size(), maximum_bytes));
    for (const unsigned char byte : value) {
        if (result.size() >= maximum_bytes) break;
        if (byte >= 0x20U && byte <= 0x7eU) result.push_back(static_cast<char>(byte));
        else if (byte == '\n' || byte == '\r' || byte == '\t') result.push_back(' ');
        else result.push_back('?');
    }
    return result;
}

[[nodiscard]] std::string safe_filename(const std::filesystem::path& path) {
    try {
        auto value = safe_text(path_to_utf8(path.filename()), 80U);
        return value.empty() ? "selected image" : value;
    } catch (...) {
        return "selected image";
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_single_file(
    const char* title, const char* filter, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(title);
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter(filter);
    const int result = chooser.show();
    if (result != 0) {
        if (result < 0 || chooser.errmsg() != nullptr) error = "The local file picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        if (is_remote_path(path)) {
            error = "Windows network locations are not opened by this workspace.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::variant<std::vector<std::filesystem::path>, std::string>
choose_multiple_images(std::size_t maximum_remaining) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Select source images for Watermark Studio");
    chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
    chooser.options(0);
    chooser.filter("Supported still images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*");
    const int result = chooser.show();
    if (result != 0) {
        if (result < 0 || chooser.errmsg() != nullptr) {
            return std::string("The source image picker could not be opened.");
        }
        return std::vector<std::filesystem::path>{};
    }
    const int count = chooser.count();
    if (count <= 0) return std::vector<std::filesystem::path>{};
    if (static_cast<std::size_t>(count) > maximum_remaining) {
        return std::string("The selection exceeds the 100-image batch limit.");
    }
    std::vector<std::filesystem::path> paths;
    paths.reserve(static_cast<std::size_t>(count));
    try {
        for (int index = 0; index < count; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr || raw[0] == '\0') continue;
            const std::string selected(raw);
            if (selected.size() > kMaximumPathBytes) {
                return std::string("A selected path exceeds the supported 16 KiB path limit.");
            }
            auto path = std::filesystem::u8path(selected);
            if (path.empty() || path.filename().empty()) {
                return std::string("A selected image path has no filename.");
            }
            if (is_remote_path(path)) {
                return std::string("Windows network locations are not opened by this workspace.");
            }
            paths.push_back(std::move(path));
        }
    } catch (const std::exception&) {
        return std::string("A selected path could not be represented as UTF-8.");
    }
    return paths;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_existing_directory(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose an existing output folder");
    chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    chooser.options(0);
    const int result = chooser.show();
    if (result != 0) {
        if (result < 0 || chooser.errmsg() != nullptr) error = "The output folder picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The output folder path exceeds the supported 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        const auto path = std::filesystem::u8path(selected_text);
        const auto status = std::filesystem::symlink_status(path);
        if (path.empty() || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
            error = "Choose an existing folder that is not itself a symbolic link.";
            return std::nullopt;
        }
        if (is_remote_path(path)) {
            error = "Windows network locations are not used as output folders.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The output folder could not be inspected.";
        return std::nullopt;
    }
}

[[nodiscard]] bool parse_bounded_double(const Fl_Float_Input* input, double minimum,
                                        double maximum, double& output) {
    if (input == nullptr || input->value() == nullptr || input->value()[0] == '\0') return false;
    const std::string_view text(input->value());
    double parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                               std::chars_format::general);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(parsed) ||
        parsed < minimum || parsed > maximum) {
        return false;
    }
    output = parsed;
    return true;
}

[[nodiscard]] bool parse_bounded_integer(const Fl_Int_Input* input, int minimum, int maximum, int& output) {
    if (input == nullptr || input->value() == nullptr || input->value()[0] == '\0') return false;
    const std::string_view text(input->value());
    int parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
    }
    output = parsed;
    return true;
}

[[nodiscard]] std::optional<watermark::WatermarkPlacement> placement_from_choice(const Fl_Choice* choice) {
    if (choice == nullptr) return std::nullopt;
    constexpr std::array<watermark::WatermarkPlacement, 11U> values{
        watermark::WatermarkPlacement::top_left,
        watermark::WatermarkPlacement::top_center,
        watermark::WatermarkPlacement::top_right,
        watermark::WatermarkPlacement::middle_left,
        watermark::WatermarkPlacement::center,
        watermark::WatermarkPlacement::middle_right,
        watermark::WatermarkPlacement::bottom_left,
        watermark::WatermarkPlacement::bottom_center,
        watermark::WatermarkPlacement::bottom_right,
        watermark::WatermarkPlacement::custom,
        watermark::WatermarkPlacement::tiled};
    const int value = choice->value();
    if (value < 0 || static_cast<std::size_t>(value) >= values.size()) return std::nullopt;
    return values[static_cast<std::size_t>(value)];
}

[[nodiscard]] std::optional<watermark::WatermarkExportFormat> format_from_choice(const Fl_Choice* choice) {
    if (choice == nullptr) return std::nullopt;
    if (choice->value() == 0) return watermark::WatermarkExportFormat::png;
    if (choice->value() == 1) return watermark::WatermarkExportFormat::pdf;
    return std::nullopt;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

class PreviewCanvas final : public Fl_Widget {
public:
    PreviewCanvas(int x, int y, int width, int height)
        : Fl_Widget(x, y, width, height) {
        box(FL_DOWN_BOX);
    }

    [[nodiscard]] bool set_preview(std::uint32_t width, std::uint32_t height,
                                   std::vector<std::uint8_t> rgba8) {
        clear_preview();
        if (width == 0U || height == 0U || width > 512U || height > 512U ||
            static_cast<std::size_t>(width) > std::numeric_limits<std::size_t>::max() / 4U / height ||
            rgba8.size() != static_cast<std::size_t>(width) * height * 4U) {
            return false;
        }
        pixels_ = std::move(rgba8);
        image_ = std::make_unique<Fl_RGB_Image>(pixels_.data(), static_cast<int>(width),
                                                static_cast<int>(height), 4,
                                                static_cast<int>(width * 4U));
        if (image_->fail()) {
            image_.reset();
            pixels_.clear();
            return false;
        }
        image_width_ = width;
        image_height_ = height;
        redraw();
        return true;
    }

    void clear_preview() {
        image_.reset();
        pixels_.clear();
        image_width_ = 0U;
        image_height_ = 0U;
        redraw();
    }

private:
    void draw() override {
        fl_push_clip(x(), y(), w(), h());
        fl_color(fl_rgb_color(250U, 250U, 248U));
        fl_rectf(x(), y(), w(), h());
        if (!image_) {
            fl_color(fl_rgb_color(104U, 111U, 115U));
            fl_draw("Render a preview of the selected image.", x() + 12, y() + 26);
            fl_pop_clip();
            return;
        }

        const int available_width = std::max(1, w() - 24);
        const int available_height = std::max(1, h() - 24);
        const double scale = std::min(static_cast<double>(available_width) / image_width_,
                                      static_cast<double>(available_height) / image_height_);
        const int draw_width = std::max(1, static_cast<int>(std::round(image_width_ * scale)));
        const int draw_height = std::max(1, static_cast<int>(std::round(image_height_ * scale)));
        const int draw_x = x() + (w() - draw_width) / 2;
        const int draw_y = y() + (h() - draw_height) / 2;
        constexpr int square = 14;
        for (int row = draw_y; row < draw_y + draw_height; row += square) {
            for (int column = draw_x; column < draw_x + draw_width; column += square) {
                const bool alternate = ((row - draw_y) / square + (column - draw_x) / square) % 2 != 0;
                fl_color(alternate ? fl_rgb_color(222U, 224U, 222U) : fl_rgb_color(244U, 245U, 243U));
                fl_rectf(column, row, std::min(square, draw_x + draw_width - column),
                         std::min(square, draw_y + draw_height - row));
            }
        }
        image_->draw(draw_x, draw_y, draw_width, draw_height);
        fl_color(fl_rgb_color(120U, 126U, 129U));
        fl_draw((std::to_string(image_width_) + " × " + std::to_string(image_height_) + " px preview").c_str(),
                x() + 8, y() + h() - 8);
        fl_pop_clip();
    }

    std::vector<std::uint8_t> pixels_;
    std::unique_ptr<Fl_RGB_Image> image_;
    std::uint32_t image_width_{};
    std::uint32_t image_height_{};
};

[[maybe_unused, nodiscard]] nudglet::OperationResult<std::size_t> write_new_file_verified(
    const std::vector<std::filesystem::path>& protected_inputs,
    const std::filesystem::path& output_path,
    std::span<const std::uint8_t> bytes,
    std::stop_token cancellation) {
    using nudglet::OperationErrorCode;
    if (bytes.empty() || bytes.size() > watermark::kWatermarkStudioMaximumOutputBytes ||
        output_path.empty() || output_path.filename().empty() || is_remote_path(output_path)) {
        return make_error(OperationErrorCode::invalid_input,
                          "The new output path or bounded artifact is invalid.");
    }
    for (const auto& input_path : protected_inputs) {
        std::error_code compare_error;
        const bool same = std::filesystem::equivalent(input_path, output_path, compare_error);
        if (same) {
            return make_error(OperationErrorCode::invalid_input,
                              "The output must not replace a selected source or watermark image.");
        }
        if (compare_error && compare_error != std::errc::no_such_file_or_directory) {
            return make_error(OperationErrorCode::io_error,
                              "The selected inputs and output could not be safely compared.");
        }
    }
    std::error_code fs_error;
    const auto parent = output_path.parent_path().empty() ? std::filesystem::path(".") : output_path.parent_path();
    const auto parent_status = std::filesystem::symlink_status(parent, fs_error);
    if (fs_error || std::filesystem::is_symlink(parent_status) || !std::filesystem::is_directory(parent_status)) {
        return make_error(OperationErrorCode::invalid_input,
                          "The output folder must be an existing directory, not a symbolic link.");
    }
    if (cancellation.stop_requested()) {
        return make_error(OperationErrorCode::cancelled, "Watermark export was cancelled before saving.");
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(output_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return make_error(code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                              ? OperationErrorCode::invalid_input : OperationErrorCode::io_error,
                          code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                              ? "The output already exists; existing files are never overwritten."
                              : "A new watermark output could not be created.");
    }
    bool success = GetFileType(file) == FILE_TYPE_DISK;
    std::string failure = success ? std::string{} : "The output handle is not a regular disk file.";
    std::size_t offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Export was cancelled; the incomplete output will be removed.";
            success = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, kWriteChunkBytes));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
            failure = "The complete watermark artifact could not be written.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        failure = cancellation.stop_requested() ? "Export was cancelled; the incomplete output will be removed."
                                                : "The watermark artifact could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        failure = "The output could not be rewound for read-back verification.";
        success = false;
    }
    std::array<std::uint8_t, kMaximumReadbackChunkBytes> readback{};
    std::size_t verified = 0U;
    while (success && verified < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Read-back verification was cancelled; the incomplete output will be removed.";
            success = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(readback.size(), bytes.size() - verified));
        std::size_t received_total = 0U;
        while (success && received_total < amount) {
            DWORD received{};
            const auto remaining = amount - static_cast<DWORD>(received_total);
            if (ReadFile(file, readback.data() + received_total, remaining, &received, nullptr) == 0 ||
                received == 0U ||
                !std::equal(readback.begin() + static_cast<std::ptrdiff_t>(received_total),
                            readback.begin() + static_cast<std::ptrdiff_t>(received_total + received),
                            bytes.begin() + static_cast<std::ptrdiff_t>(verified + received_total))) {
                failure = "Saved watermark bytes did not match the generated artifact.";
                success = false;
            } else {
                received_total += static_cast<std::size_t>(received);
            }
        }
        verified += received_total;
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
                    GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(final_size.QuadPart) != bytes.size() ||
                    cancellation.stop_requested())) {
        failure = cancellation.stop_requested() ? "Export was cancelled; the incomplete output will be removed."
                                                : "Saved watermark output size verification failed.";
        success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) == 0) {
            failure.append(" The incomplete output could not be removed from the selected folder.");
        }
    }
    if (CloseHandle(file) == 0 && success) {
        failure = "The verified output handle could not be closed cleanly.";
        success = false;
        if (DeleteFileW(output_path.c_str()) == 0) {
            failure.append(" The selected output may remain and needs inspection.");
        }
    }
    if (!success) {
        return make_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                        : OperationErrorCode::io_error,
                          std::move(failure));
    }
    return bytes.size();
#else
    int flags = O_RDWR | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(output_path.c_str(), flags, 0600);
    if (descriptor < 0) {
        const int code = errno;
        return make_error(code == EEXIST ? OperationErrorCode::invalid_input
                                         : code == EACCES ? OperationErrorCode::permission_denied
                                                          : OperationErrorCode::io_error,
                          code == EEXIST ? "The output already exists; existing files are never overwritten."
                                         : "A new watermark output could not be created.");
    }
    struct stat created{};
    bool success = ::fstat(descriptor, &created) == 0 && S_ISREG(created.st_mode);
    std::string failure = success ? std::string{} : "The output handle is not a regular file.";
    std::size_t offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Export was cancelled; the incomplete output will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(bytes.size() - offset, kWriteChunkBytes);
        const auto written = ::write(descriptor, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            failure = "The complete watermark artifact could not be written.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && (cancellation.stop_requested() || ::fsync(descriptor) != 0)) {
        failure = cancellation.stop_requested() ? "Export was cancelled; the incomplete output will be removed."
                                                : "The watermark artifact could not be flushed to disk.";
        success = false;
    }
    if (success && ::lseek(descriptor, 0, SEEK_SET) < 0) {
        failure = "The output could not be rewound for read-back verification.";
        success = false;
    }
    std::array<std::uint8_t, kMaximumReadbackChunkBytes> readback{};
    std::size_t verified = 0U;
    while (success && verified < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Read-back verification was cancelled; the incomplete output will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(readback.size(), bytes.size() - verified);
        std::size_t received_total = 0U;
        while (success && received_total < amount) {
            const auto received = ::read(descriptor, readback.data() + received_total, amount - received_total);
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0 ||
                !std::equal(readback.begin() + static_cast<std::ptrdiff_t>(received_total),
                            readback.begin() + static_cast<std::ptrdiff_t>(received_total +
                                static_cast<std::size_t>(received)),
                            bytes.begin() + static_cast<std::ptrdiff_t>(verified + received_total))) {
                failure = "Saved watermark bytes did not match the generated artifact.";
                success = false;
            } else {
                received_total += static_cast<std::size_t>(received);
            }
        }
        verified += received_total;
    }
    std::uint8_t trailing{};
    ssize_t trailing_count{};
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat final_status{};
    if (success && (trailing_count != 0 || ::fstat(descriptor, &final_status) != 0 ||
                    !S_ISREG(final_status.st_mode) || final_status.st_size < 0 ||
                    static_cast<std::uint64_t>(final_status.st_size) != bytes.size() ||
                    cancellation.stop_requested())) {
        failure = cancellation.stop_requested() ? "Export was cancelled; the incomplete output will be removed."
                                                : "Saved watermark output size verification failed.";
        success = false;
    }
    if (::close(descriptor) != 0 && success) {
        failure = "The verified output handle could not be closed cleanly.";
        success = false;
    }
    if (!success) {
        std::error_code cleanup_error;
        const bool removed = std::filesystem::remove(output_path, cleanup_error);
        if (!removed && cleanup_error) {
            failure.append(" The incomplete output could not be removed from the selected folder.");
        }
        return make_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                        : OperationErrorCode::io_error,
                          std::move(failure));
    }
    return bytes.size();
#endif
}

} // namespace

class WatermarkStudioWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) {
        build_ui();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (parent_ != nullptr && page_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_preview();
    }

    static void mode_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->update_layer_controls();
        self->invalidate_preview();
    }

    static void source_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_preview();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_worker();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        action_contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &action_contexts_[index]);
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 16;
        const int full = std::max(120, width - 32);
        const int quarter = std::max(120, full / 4);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Watermark Studio");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Watermark Studio");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 38,
            "Add a visible text or image mark to explicitly selected still images. Preview locally, then save new PNG or raster-PDF files. Source pixels are bounded and decoded through the installed FFmpeg image codecs; Windows network paths are rejected, while POSIX network mounts may be indistinguishable from local paths.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        const int row_one = y + 78;
        choose_sources_button_ = make_button(left, row_one, 145, "Choose images…", true);
        source_status_ = new Fl_Box(left + 151, row_one + 4, std::max(100, full / 2 - 160), 23,
                                    "No source images selected");
        source_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        choose_output_button_ = make_button(left + full / 2, row_one, 155, "Choose output folder…");
        output_status_ = new Fl_Box(left + full / 2 + 162, row_one + 4,
                                    std::max(100, full - full / 2 - 162), 23, "No output folder selected");
        output_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_status_->labelsize(11);
        output_status_->labelsize(11);

        const int row_two = y + 112;
        make_caption(left, row_two + 4, 53, "Layer");
        layer_mode_ = new Fl_Choice(left + 52, row_two, 142, 26);
        layer_mode_->add("Text watermark");
        layer_mode_->add("Image watermark");
        layer_mode_->value(0);
        text_caption_ = new Fl_Box(left + 205, row_two + 3, 43, 22, "Text");
        text_caption_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        text_input_ = new Fl_Input(left + 248, row_two, std::max(90, full - 600), 26);
        text_input_->maximum_size(static_cast<int>(watermark::kWatermarkStudioMaximumTextBytes));
        text_input_->value("Nudglet");
        choose_layer_button_ = make_button(left + full - 337, row_two - 2, 155, "Choose mark image…");
        layer_status_ = new Fl_Box(left + full - 175, row_two + 2, 170, 24, "No mark image selected");
        layer_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        layer_status_->labelsize(10);

        const int row_three = y + 145;
        make_caption(left, row_three + 2, 38, "Text RGB");
        red_input_ = new Fl_Int_Input(left + 39, row_three, 42, 25);
        green_input_ = new Fl_Int_Input(left + 86, row_three, 42, 25);
        blue_input_ = new Fl_Int_Input(left + 133, row_three, 42, 25);
        red_input_->value("255");
        green_input_->value("255");
        blue_input_->value("255");
        for (auto* input : {red_input_, green_input_, blue_input_}) input->maximum_size(3);
        make_caption(left + 188, row_three + 2, 72, "Placement");
        placement_choice_ = new Fl_Choice(left + 260, row_three, std::max(140, quarter), 25);
        placement_choice_->add("Top left");
        placement_choice_->add("Top center");
        placement_choice_->add("Top right");
        placement_choice_->add("Middle left");
        placement_choice_->add("Center");
        placement_choice_->add("Middle right");
        placement_choice_->add("Bottom left");
        placement_choice_->add("Bottom center");
        placement_choice_->add("Bottom right");
        placement_choice_->add("Custom position");
        placement_choice_->add("Tile across image");
        placement_choice_->value(8);
        make_caption(left + 274 + quarter, row_three + 2, 53, "Export");
        format_choice_ = new Fl_Choice(left + 327 + quarter, row_three, 145, 25);
        format_choice_->add("PNG image");
        format_choice_->add("Raster PDF");
        format_choice_->value(0);

        const int row_four = y + 178;
        make_caption(left, row_four + 2, 99, "Size fraction");
        size_input_ = new Fl_Float_Input(left + 100, row_four, 76, 25);
        size_input_->value("0.12");
        make_caption(left + quarter, row_four + 2, 74, "Opacity");
        opacity_input_ = new Fl_Float_Input(left + quarter + 76, row_four, 76, 25);
        opacity_input_->value("0.35");
        make_caption(left + quarter * 2, row_four + 2, 76, "Rotation °");
        rotation_input_ = new Fl_Float_Input(left + quarter * 2 + 80, row_four, 76, 25);
        rotation_input_->value("0");
        make_caption(left + quarter * 3, row_four + 2, 82, "Edge inset");
        inset_input_ = new Fl_Float_Input(left + quarter * 3 + 84, row_four, 76, 25);
        inset_input_->value("0.02");

        const int row_five = y + 210;
        make_caption(left, row_five + 2, 81, "Custom X");
        custom_x_input_ = new Fl_Float_Input(left + 82, row_five, 76, 25);
        custom_x_input_->value("0.5");
        make_caption(left + quarter, row_five + 2, 81, "Custom Y");
        custom_y_input_ = new Fl_Float_Input(left + quarter + 82, row_five, 76, 25);
        custom_y_input_->value("0.5");
        make_caption(left + quarter * 2, row_five + 2, 115, "Tile gap fraction");
        tile_gap_input_ = new Fl_Float_Input(left + quarter * 2 + 118, row_five, 76, 25);
        tile_gap_input_->value("0.35");
        auto* range_note = new Fl_Box(left + quarter * 3, row_five + 1, std::max(100, quarter), 26,
            "Normalized positions: 0–1");
        range_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        range_note->labelsize(10);

        const int row_six = y + 244;
        preview_button_ = make_button(left, row_six, 140, "Render preview", true);
        export_button_ = make_button(left + 150, row_six, 140, "Export selected batch", true);
        cancel_button_ = make_button(left + 300, row_six, 90, "Cancel");
        cancel_button_->deactivate();
        clear_button_ = make_button(left + 400, row_six, 96, "Clear results");
        progress_ = new Fl_Progress(left + 506, row_six + 5, std::max(100, full - 506), 20);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);

        status_ = new Fl_Box(left, y + 277, full, 20, "Choose one or more source images to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_->labelsize(11);

        const int body_y = y + 302;
        const int body_height = std::max(70, height - 316);
        const int source_width = std::max(150, full / 4);
        const int preview_width = std::max(180, full / 2);
        const int result_width = std::max(150, full - source_width - preview_width - 20);
        const int preview_x = left + source_width + 10;
        const int result_x = preview_x + preview_width + 10;
        make_caption(left, body_y - 20, source_width, "Selected source images");
        sources_browser_ = new Fl_Browser(left, body_y, source_width, body_height);
        sources_browser_->type(FL_HOLD_BROWSER);
        sources_browser_->callback(source_selection_callback, this);
        make_caption(preview_x, body_y - 20, preview_width, "Generated preview");
        preview_canvas_ = new PreviewCanvas(preview_x, body_y, preview_width, body_height);
        make_caption(result_x, body_y - 20, result_width, "Latest export results");
        summary_ = new Fl_Multiline_Output(result_x, body_y, result_width, 78,
            "Preview applies to the selected source image. Export processes every selected source in order. Animated inputs use the first decoded frame. Pixel re-encoding does not preserve source metadata or PNG ancillary chunks, including C2PA; edited pixels may invalidate credentials.");
        summary_->readonly(true);
        summary_->textsize(11);
        results_browser_ = new Fl_Browser(result_x, body_y + 86, result_width, std::max(40, body_height - 86));
        results_browser_->type(FL_HOLD_BROWSER);

        bind(choose_sources_button_, Action::choose_sources, 0U);
        bind(choose_layer_button_, Action::choose_layer_image, 1U);
        bind(choose_output_button_, Action::choose_output_directory, 2U);
        bind(preview_button_, Action::preview, 3U);
        bind(export_button_, Action::export_batch, 4U);
        bind(cancel_button_, Action::cancel, 5U);
        bind(clear_button_, Action::clear_results, 6U);
        layer_mode_->callback(mode_changed_callback, this);

        editable_widgets_ = {choose_sources_button_, choose_output_button_, layer_mode_, text_input_,
            choose_layer_button_, red_input_, green_input_, blue_input_, placement_choice_, format_choice_,
            size_input_, opacity_input_, rotation_input_, inset_input_, custom_x_input_, custom_y_input_,
            tile_gap_input_, sources_browser_};
        for (auto* widget : {static_cast<Fl_Widget*>(text_input_), static_cast<Fl_Widget*>(red_input_),
                             static_cast<Fl_Widget*>(green_input_), static_cast<Fl_Widget*>(blue_input_),
                             static_cast<Fl_Widget*>(placement_choice_), static_cast<Fl_Widget*>(format_choice_),
                             static_cast<Fl_Widget*>(size_input_), static_cast<Fl_Widget*>(opacity_input_),
                             static_cast<Fl_Widget*>(rotation_input_), static_cast<Fl_Widget*>(inset_input_),
                             static_cast<Fl_Widget*>(custom_x_input_), static_cast<Fl_Widget*>(custom_y_input_),
                             static_cast<Fl_Widget*>(tile_gap_input_)}) {
            widget->callback(input_changed_callback, this);
        }

        page_->end();
        parent_->end();
        update_layer_controls();
    }

    void update_layer_controls() {
        const bool text_layer = layer_mode_->value() == 0;
        text_caption_->show();
        text_input_->show();
        const auto set_color_active = [this](Fl_Widget* widget) {
            if (busy_ || layer_mode_->value() != 0) widget->deactivate();
            else widget->activate();
        };
        set_color_active(red_input_);
        set_color_active(green_input_);
        set_color_active(blue_input_);
        if (!text_layer) {
            text_caption_->hide();
            text_input_->hide();
            red_input_->deactivate();
            green_input_->deactivate();
            blue_input_->deactivate();
        }
        layer_status_->copy_label(layer_image_path_ ? "Image mark selected (path hidden)" : "No mark image selected");
        page_->redraw();
    }

    void set_status(std::string_view text) {
        const auto safe = safe_text(text, 600U);
        status_->copy_label(safe.c_str());
    }

    void invalidate_preview() {
        preview_canvas_->clear_preview();
        progress_->value(0.0F);
        if (!source_paths_.empty()) {
            summary_->value("The preview was cleared because a source or setting changed. Export rows below reflect the previous run; previously saved files remain in the output folder.");
            set_status("Settings or selected image changed. Render a fresh preview before reviewing the result.");
        }
    }

    void set_busy(bool value) {
        busy_ = value;
        for (auto* widget : editable_widgets_) {
            if (value) widget->deactivate();
            else widget->activate();
        }
        if (value) {
            preview_button_->deactivate();
            export_button_->deactivate();
            clear_button_->deactivate();
            cancel_button_->activate();
        } else {
            preview_button_->activate();
            export_button_->activate();
            clear_button_->activate();
            cancel_button_->deactivate();
        }
        update_layer_controls();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_sources: choose_sources(); break;
        case Action::choose_layer_image: choose_layer_image(); break;
        case Action::choose_output_directory: choose_output_directory(); break;
        case Action::preview: start_operation(true); break;
        case Action::export_batch: start_operation(false); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The batch will be rolled back; existing files are never overwritten.");
            }
            break;
        case Action::clear_results:
            preview_canvas_->clear_preview();
            results_browser_->clear();
            summary_->value("Preview applies to the selected source image. Export processes every selected source in order.");
            progress_->value(0.0F);
            set_status("The preview and on-screen results were cleared. Files already exported remain in the chosen folder.");
            break;
        }
    }

    void choose_sources() {
        auto selected = choose_multiple_images(nudglet::diagnostics::kWatermarkStudioMaximumBatchItems);
        if (const auto* error = std::get_if<std::string>(&selected)) {
            if (!error->empty()) set_status(*error);
            return;
        }
        auto& paths = std::get<std::vector<std::filesystem::path>>(selected);
        if (paths.empty()) return;
        source_paths_.clear();
        for (auto& path : paths) {
            if (std::find(source_paths_.begin(), source_paths_.end(), path) == source_paths_.end()) {
                source_paths_.push_back(std::move(path));
            }
        }
        refresh_source_list();
        results_browser_->clear();
        summary_->value("The source batch was replaced. Prior exported files remain in their output folder.");
        invalidate_preview();
        set_status("Source batch selected. Full paths are kept in this session and are hidden in the results.");
    }

    void choose_layer_image() {
        std::string error;
        const auto path = choose_single_file("Choose a watermark image layer",
            "Supported still images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*",
            error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!path) return;
        layer_image_path_ = *path;
        update_layer_controls();
        invalidate_preview();
        set_status("Image watermark selected. Its alpha is preserved when the decoder provides it; full path is hidden.");
    }

    void choose_output_directory() {
        std::string error;
        const auto path = choose_existing_directory(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!path) return;
        output_directory_ = *path;
        output_status_->copy_label("Output folder selected (path hidden)");
        set_status("New PNG or raster-PDF outputs will be created in the selected folder. Existing files are never overwritten.");
    }

    [[nodiscard]] std::optional<Request> capture_request(bool preview, std::string& error) const {
        if (source_paths_.empty()) {
            error = "Choose at least one source image first.";
            return std::nullopt;
        }
        Request request;
        request.sources = source_paths_;
        request.output_directory = output_directory_;
        const int selected_source = sources_browser_->value();
        if (selected_source <= 0 || static_cast<std::size_t>(selected_source) > source_paths_.size()) {
            error = "Select a source image to preview.";
            return std::nullopt;
        }
        request.preview_source_index = static_cast<std::size_t>(selected_source - 1);
        request.text_layer = layer_mode_->value() == 0;
        if (request.text_layer) {
            const char* text = text_input_->value();
            request.text = text == nullptr ? std::string{} : std::string(text);
            if (request.text.empty() || request.text.size() > watermark::kWatermarkStudioMaximumTextBytes) {
                error = "Enter text within the 1,024-byte watermark limit.";
                return std::nullopt;
            }
            int red{}, green{}, blue{};
            if (!parse_bounded_integer(red_input_, 0, 255, red) ||
                !parse_bounded_integer(green_input_, 0, 255, green) ||
                !parse_bounded_integer(blue_input_, 0, 255, blue)) {
                error = "Text RGB values must be integers from 0 through 255.";
                return std::nullopt;
            }
            request.color = {static_cast<std::uint8_t>(red), static_cast<std::uint8_t>(green),
                             static_cast<std::uint8_t>(blue)};
        } else {
            if (!layer_image_path_) {
                error = "Choose an image watermark layer first.";
                return std::nullopt;
            }
            request.layer_image_path = layer_image_path_;
        }
        const auto placement = placement_from_choice(placement_choice_);
        const auto format = format_from_choice(format_choice_);
        if (!placement || !format) {
            error = "Choose a supported placement and output format.";
            return std::nullopt;
        }
        request.placement = *placement;
        request.format = *format;
        if (!parse_bounded_double(size_input_, 0.001, 1.0, request.size_fraction) ||
            !parse_bounded_double(opacity_input_, 0.0, 1.0, request.opacity) ||
            !parse_bounded_double(rotation_input_, -180.0, 180.0, request.rotation_degrees) ||
            !parse_bounded_double(inset_input_, 0.0, 0.25, request.edge_inset_fraction) ||
            !parse_bounded_double(custom_x_input_, 0.0, 1.0, request.custom_x_fraction) ||
            !parse_bounded_double(custom_y_input_, 0.0, 1.0, request.custom_y_fraction) ||
            !parse_bounded_double(tile_gap_input_, 0.0, 2.0, request.tile_gap_fraction)) {
            error = "Check size (0.001–1), opacity (0–1), rotation (-180–180), inset (0–0.25), custom positions (0–1), and tile gap (0–2).";
            return std::nullopt;
        }
        if (!preview && !request.output_directory) {
            error = "Choose an existing output folder before exporting.";
            return std::nullopt;
        }
        return request;
    }

    void start_operation(bool preview) {
        if (busy_) return;
        std::string error;
        auto request = capture_request(preview, error);
        if (!request) {
            set_status(error);
            return;
        }
        if (!preview) {
            std::error_code fs_error;
            const auto status = std::filesystem::symlink_status(*request->output_directory, fs_error);
            if (fs_error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
                set_status("The selected output folder is no longer an existing non-symlink directory.");
                return;
            }
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_message_ = preview ? "Rendering a bounded preview locally..." : "Preparing selected image batch...";
        }
        if (preview) preview_canvas_->clear_preview();
        if (!preview) {
            results_browser_->clear();
            summary_->value("The complete batch will be rendered first, then saved as one verified export. Existing files are never overwritten.");
        }
        progress_->value(0.0F);
        set_busy(true);
        set_status(preview ? "Rendering a bounded preview on this device..."
                           : "Applying the watermark and saving new verified files...");
        try {
            worker_ = std::jthread([this, request = std::move(*request), preview, token](std::stop_token thread_stop) {
                Completion completion;
                completion.preview = preview;
                try {
                    std::optional<watermark::DecodedRasterImage> image_layer;
                    watermark::WatermarkSpec spec;
                    if (request.text_layer) {
                        spec.layer = watermark::WatermarkTextLayer{request.text, request.color};
                    } else {
                        watermark::RasterImageDecodeOptions decode_options;
                        decode_options.preserve_alpha = true;
                        auto decoded = watermark::decode_raster_image_file(*request.layer_image_path,
                                                                           decode_options, token);
                        if (const auto* decode_error = std::get_if<nudglet::OperationError>(&decoded)) {
                            completion.message = decode_error->message;
                            completion.cancelled = decode_error->code == nudglet::OperationErrorCode::cancelled;
                            if (!completion.cancelled) completion.failed = 1U;
                            std::lock_guard lock(result_mutex_);
                            completion_ = std::move(completion);
                            return;
                        }
                        image_layer.emplace(std::get<watermark::DecodedRasterImage>(std::move(decoded)));
                        watermark::WatermarkRasterView layer_view{image_layer->width, image_layer->height,
                            image_layer->row_stride, image_layer->rgb24, image_layer->alpha8};
                        spec.layer = watermark::WatermarkImageLayer{layer_view};
                    }
                    spec.placement = request.placement;
                    spec.size_fraction = request.size_fraction;
                    spec.opacity = request.opacity;
                    spec.rotation_degrees = request.rotation_degrees;
                    spec.edge_inset_fraction = request.edge_inset_fraction;
                    spec.custom_x_fraction = request.custom_x_fraction;
                    spec.custom_y_fraction = request.custom_y_fraction;
                    spec.tile_gap_fraction = request.tile_gap_fraction;

                    if (preview) {
                        publish_progress(0.2, "Rendering preview for selected image...");
                        const auto& source = request.sources[request.preview_source_index];
                        auto rendered = watermark::render_visible_watermark_file(source, spec, request.format, {}, token);
                        if (const auto* render_error = std::get_if<nudglet::OperationError>(&rendered)) {
                            completion.message = render_error->message;
                            completion.cancelled = render_error->code == nudglet::OperationErrorCode::cancelled;
                            if (!completion.cancelled) completion.failed = 1U;
                        } else {
                            auto artifact = std::get<watermark::WatermarkArtifact>(std::move(rendered));
                            completion.preview_result = PreviewResult{artifact.preview_width,
                                artifact.preview_height, std::move(artifact.preview_rgba8),
                                artifact.watermark_placements};
                            completion.message = "Preview generated from the selected source image. Export uses the full-resolution raster. " +
                                std::to_string(completion.preview_result->placements) + " watermark placement(s).";
                        }
                        publish_progress(1.0, completion.cancelled ? "Preview cancelled"
                            : completion.preview_result ? "Preview ready" : "Preview could not be generated");
                    } else {
                        std::vector<std::filesystem::path> protected_inputs = request.sources;
                        if (request.layer_image_path) protected_inputs.push_back(*request.layer_image_path);
                        const std::string extension = request.format == watermark::WatermarkExportFormat::png
                            ? ".png" : ".pdf";
                        std::vector<watermark::WatermarkFileBatchInput> batch_inputs;
                        batch_inputs.reserve(request.sources.size());
                        for (std::size_t index = 0U; index < request.sources.size(); ++index) {
                            batch_inputs.push_back({"image-" + std::to_string(index + 1U),
                                                    request.sources[index]});
                        }
                        publish_progress(0.05, "Rendering the complete selected image batch locally...");
                        const auto rendered_batch = watermark::render_visible_watermark_file_batch(
                            batch_inputs, spec, request.format, {},
                            watermark::kWatermarkStudioMaximumBatchOutputBytes, token);
                        if (const auto* render_error = std::get_if<nudglet::OperationError>(&rendered_batch)) {
                            completion.cancelled = render_error->code == nudglet::OperationErrorCode::cancelled ||
                                thread_stop.stop_requested() || token.stop_requested();
                            completion.failed = completion.cancelled ? 0U : request.sources.size();
                            completion.message = safe_text(render_error->message) +
                                " No output files were created.";
                            for (std::size_t index = 0U; index < request.sources.size(); ++index) {
                                completion.export_entries.push_back({index, false, false, 0U,
                                    completion.cancelled ? "Not saved because rendering was cancelled."
                                                         : "Not saved because the batch could not be rendered."});
                            }
                        } else {
                            const auto& rendered_report = std::get<watermark::WatermarkBatchReport>(rendered_batch);
                            if (rendered_report.failed != 0U) {
                                completion.failed = rendered_report.failed;
                                completion.message = "No outputs were saved because at least one selected image failed to render. " +
                                    std::to_string(rendered_report.failed) + " render failure(s); " +
                                    std::to_string(rendered_report.items.size() - rendered_report.failed) +
                                    " other image(s) were not saved.";
                                for (std::size_t index = 0U; index < rendered_report.items.size(); ++index) {
                                    const auto& item = rendered_report.items[index];
                                    if (const auto* item_error = std::get_if<nudglet::OperationError>(&item.outcome)) {
                                        completion.export_entries.push_back({index, false, false, 0U,
                                            "Render failed: " + safe_text(item_error->message)});
                                    } else {
                                        completion.export_entries.push_back({index, false, false, 0U,
                                            "Not saved because another batch image failed to render."});
                                    }
                                }
                            } else {
                                std::vector<std::filesystem::path> output_paths;
                                std::vector<nudglet::watermark_studio_app::BatchExportFile> export_files;
                                output_paths.reserve(rendered_report.items.size());
                                export_files.reserve(rendered_report.items.size());
                                for (std::size_t index = 0U; index < rendered_report.items.size(); ++index) {
                                    const auto& artifact = std::get<watermark::WatermarkArtifact>(
                                        rendered_report.items[index].outcome);
                                    const std::string filename = "watermark-" +
                                        std::to_string(index + 1U) + extension;
                                    const auto output_path = *request.output_directory /
                                        std::filesystem::u8path(filename);
                                    output_paths.push_back(output_path);
                                    export_files.push_back({output_path, artifact.bytes});
                                }
                                publish_progress(0.75, "Writing and verifying the complete output batch...");
                                const auto persisted = nudglet::watermark_studio_app::write_batch_atomically(
                                    protected_inputs, export_files, token);
                                completion.cancelled = persisted.cancelled || thread_stop.stop_requested();
                                completion.bytes_written = persisted.bytes_written;
                                completion.message = safe_text(persisted.message);
                                if (persisted.committed) {
                                    completion.succeeded = rendered_report.items.size();
                                    completion.message = "All " + std::to_string(completion.succeeded) +
                                        " output(s) were saved and byte-for-byte verified as one batch. " +
                                        std::to_string(completion.bytes_written) +
                                        " bytes written; existing files were not overwritten. Animated inputs use the first decoded frame. Source metadata and PNG ancillary chunks, including C2PA, are not preserved; pixel edits may invalidate credentials.";
                                    for (std::size_t index = 0U; index < rendered_report.items.size(); ++index) {
                                        const auto& artifact = std::get<watermark::WatermarkArtifact>(
                                            rendered_report.items[index].outcome);
                                        completion.export_entries.push_back({index, true, false,
                                            artifact.bytes.size(), std::string("Saved new ") +
                                            (request.format == watermark::WatermarkExportFormat::png
                                                ? "PNG" : "raster PDF") +
                                            "; output bytes were read back and verified."});
                                    }
                                } else {
                                    completion.failed = rendered_report.items.size();
                                    std::vector<bool> residual_files(export_files.size(), false);
                                    std::string residual_names;
                                    for (const auto index : persisted.residual_file_indices) {
                                        if (index < residual_files.size()) residual_files[index] = true;
                                    }
                                    for (const auto& residual_path : persisted.residual_paths) {
                                        if (!residual_names.empty()) residual_names += ", ";
                                        residual_names += residual_path.filename().string();
                                    }
                                    if (!residual_names.empty()) {
                                        completion.message += " New output or hidden staging file(s) could not be removed and may remain: " +
                                            residual_names + ". Inspect those files.";
                                    } else if (completion.message.find("No new output files remain.") == std::string::npos) {
                                        completion.message += " No new output files remain.";
                                    }
                                    for (std::size_t index = 0U; index < rendered_report.items.size(); ++index) {
                                        const bool final_remains = std::find(persisted.residual_paths.begin(),
                                            persisted.residual_paths.end(), output_paths[index]) !=
                                            persisted.residual_paths.end();
                                        completion.export_entries.push_back({index, false, residual_files[index], 0U,
                                            residual_files[index]
                                                ? final_remains
                                                    ? "This final output may remain and needs inspection."
                                                    : "A hidden staging file may remain and needs inspection."
                                                : "Not saved because the batch export did not commit."});
                                    }
                                }
                            }
                        }
                        publish_progress(completion.cancelled ? 0.75 : 1.0,
                            completion.cancelled ? "Batch export cancelled or rolled back" : "Batch export complete");
                    }
                } catch (const std::exception&) {
                    completion.message = completion.succeeded == 0U
                        ? "Watermark processing stopped after an internal error."
                        : "Watermark processing stopped after an internal error after the batch committed; saved outputs remain in the selected folder.";
                    completion.failed += 1U;
                } catch (...) {
                    completion.message = completion.succeeded == 0U
                        ? "Watermark processing stopped after an internal error."
                        : "Watermark processing stopped after an internal error after the batch committed; saved outputs remain in the selected folder.";
                    completion.failed += 1U;
                }
                if ((thread_stop.stop_requested() || token.stop_requested()) && !completion.cancelled) {
                    completion.cancelled = true;
                    completion.message = "Cancellation was requested after processing finished. Any committed batch remains in the selected folder.";
                }
                {
                    std::lock_guard lock(result_mutex_);
                    completion_ = std::move(completion);
                }
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local watermark worker could not be started.");
            summary_->value("No image was changed and no output was written because a worker could not be started.");
            return;
        }
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string message) {
        std::lock_guard lock(result_mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_message_ = safe_text(message, 400U);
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
        apply_completion(std::move(*completed));
    }

    void apply_completion(Completion completion) {
        if (!completion.cancelled) progress_->value(100.0F);
        if (completion.preview) {
            if (!completion.preview_result) {
                set_status(completion.message.empty() ? "No preview was produced." : completion.message);
                summary_->value(safe_text(completion.message.empty() ? "Preview failed." : completion.message).c_str());
                return;
            }
            auto preview = std::move(*completion.preview_result);
            if (!preview_canvas_->set_preview(preview.width, preview.height, std::move(preview.rgba8))) {
                set_status("FLTK could not display the generated preview.");
                summary_->value("The render completed, but this preview could not be displayed. No file was written.");
                return;
            }
            summary_->value(safe_text(completion.message).c_str());
            set_status("Preview ready. Source files were not changed; choose Export selected batch to save outputs.");
            return;
        }

        results_browser_->clear();
        for (const auto& entry : completion.export_entries) {
            const std::string row = "Image " + std::to_string(entry.index + 1U) + " — " +
                (entry.succeeded ? "Saved (" + std::to_string(entry.bytes) + " bytes)"
                    : entry.partial ? "Partial failure: " + entry.message
                    : entry.message.starts_with("Not saved") ? entry.message
                    : "Failed: " + entry.message);
            results_browser_->add(safe_text(row, 500U).c_str());
        }
        summary_->value(safe_text(completion.message).c_str());
        set_status(completion.message.empty() ? "Watermark export finished." : completion.message);
    }

    void refresh_source_list() {
        sources_browser_->clear();
        for (std::size_t index = 0U; index < source_paths_.size(); ++index) {
            const std::string label = "Image " + std::to_string(index + 1U) + " — " + safe_filename(source_paths_[index]);
            sources_browser_->add(label.c_str());
        }
        if (!source_paths_.empty()) sources_browser_->value(1);
        source_status_->copy_label((std::to_string(source_paths_.size()) + " image(s) selected; paths hidden").c_str());
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_sources_button_{};
    Fl_Button* choose_output_button_{};
    Fl_Button* choose_layer_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* export_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Choice* layer_mode_{};
    Fl_Choice* placement_choice_{};
    Fl_Choice* format_choice_{};
    Fl_Input* text_input_{};
    Fl_Int_Input* red_input_{};
    Fl_Int_Input* green_input_{};
    Fl_Int_Input* blue_input_{};
    Fl_Float_Input* size_input_{};
    Fl_Float_Input* opacity_input_{};
    Fl_Float_Input* rotation_input_{};
    Fl_Float_Input* inset_input_{};
    Fl_Float_Input* custom_x_input_{};
    Fl_Float_Input* custom_y_input_{};
    Fl_Float_Input* tile_gap_input_{};
    Fl_Box* text_caption_{};
    Fl_Box* source_status_{};
    Fl_Box* output_status_{};
    Fl_Box* layer_status_{};
    Fl_Box* status_{};
    Fl_Progress* progress_{};
    Fl_Browser* sources_browser_{};
    Fl_Browser* results_browser_{};
    Fl_Multiline_Output* summary_{};
    PreviewCanvas* preview_canvas_{};
    std::array<ActionContext, 7U> action_contexts_{};
    std::vector<Fl_Widget*> editable_widgets_;
    std::vector<std::filesystem::path> source_paths_;
    std::optional<std::filesystem::path> layer_image_path_;
    std::optional<std::filesystem::path> output_directory_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_message_;
    bool busy_{};
};

WatermarkStudioWorkspace::WatermarkStudioWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

WatermarkStudioWorkspace::~WatermarkStudioWorkspace() = default;

} // namespace nudglet::desktop
