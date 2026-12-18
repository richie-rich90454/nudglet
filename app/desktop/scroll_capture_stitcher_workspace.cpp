// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "scroll_capture_stitcher_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/scroll_capture_stitcher.h"
#include "nudglet/diagnostics/raster_pdf_encoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"
#include "nudglet/platform/scroll_capture_provider.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Float_Input.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <new>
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

namespace scroll = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumFrames = scroll::kScrollStitcherMaximumFrames;
constexpr std::size_t kMaximumTotalDecodedPixels = 32U << 20U;
constexpr std::size_t kMaximumPdfBytes = 256U << 20U;
constexpr std::size_t kPreviewMaximumWidth = 400U;
constexpr std::size_t kPreviewMaximumHeight = 420U;

enum class Action {
    add_captures,
    capture_screen,
    move_up,
    move_down,
    remove_capture,
    clear_captures,
    choose_output,
    rerender_preview,
    apply_seam,
    automatic_seam,
    export_result,
    cancel,
};

enum class ExportFormat { png, bmp, pdf };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Request {
    struct CaptureInput {
        std::filesystem::path path;
        std::shared_ptr<const scroll::DecodedRasterImage> memory_frame;
        bool screen_capture{};
    };
    std::vector<CaptureInput> captures;
    std::filesystem::path output_path;
    scroll::ScrollStitchOptions stitch_options;
    scroll::PdfRasterExportOptions pdf_options;
    ExportFormat format{ExportFormat::png};
    bool alignment_only{};
    bool preview_only{};
    std::shared_ptr<const std::vector<scroll::DecodedRasterImage>> retained_frames;
    std::optional<scroll::ScrollCaptureStitchReport> alignment;
    std::vector<std::uint32_t> seam_rows;
};

struct Completion {
    std::optional<scroll::ScrollCaptureStitchReport> report;
    std::optional<scroll::PdfRasterExportPlan> pdf_plan;
    std::optional<nudglet::OperationError> error;
    std::string summary;
    std::vector<std::uint8_t> preview_rgb;
    std::uint32_t preview_width{};
    std::uint32_t preview_height{};
    std::shared_ptr<std::vector<scroll::DecodedRasterImage>> decoded_frames;
    std::vector<std::uint32_t> rendered_seam_rows;
    std::filesystem::path output_path;
    ExportFormat format{ExportFormat::png};
    std::size_t output_bytes{};
    bool saved{};
    bool alignment_only{};
    bool preview_only{};
    bool screen_capture_request{};
    bool capture_session_finished{};
    std::shared_ptr<const scroll::DecodedRasterImage> captured_frame;
};

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, label);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 19, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view text) {
    return std::filesystem::u8path(text.begin(), text.end());
}

[[nodiscard]] bool is_windows_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool ordinary_local_file(const std::filesystem::path& path,
                                       std::uint64_t maximum_bytes,
                                       std::string& error) {
    std::error_code fs_error;
    const auto status = std::filesystem::symlink_status(path, fs_error);
    if (fs_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = "A selected capture is no longer an ordinary file. Symlinks and special files are not accepted.";
        return false;
    }
    if (is_windows_remote_path(path)) {
        error = "Windows network paths are not opened by this workspace. Choose local screenshot files.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, fs_error);
    if (fs_error || size == 0U || size > maximum_bytes) {
        error = "A selected capture is empty, unreadable, or exceeds the 64 MiB per-image limit.";
        return false;
    }
    return true;
}

[[nodiscard]] bool ordinary_local_directory(const std::filesystem::path& path,
                                            std::string& error) {
    std::error_code fs_error;
    const auto status = std::filesystem::symlink_status(path, fs_error);
    if (fs_error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
        error = "Choose an existing ordinary local output folder.";
        return false;
    }
    if (is_windows_remote_path(path)) {
        error = "Windows network folders are not written by this workspace. Choose a local output folder.";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_finite_double(const char* raw, double& value) {
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value,
                                        std::chars_format::general);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(value);
}

[[nodiscard]] std::string format_double(double value, int precision = 2) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(precision) << value;
    return output.str();
}

[[nodiscard]] std::string alignment_summary(const scroll::ScrollCaptureStitchReport& report) {
    std::ostringstream output;
    output << "Capture summary\n\n"
           << "Input captures: " << report.input_frame_count << "\n"
           << "Rendered captures: " << report.rendered_frame_count << "\n"
           << "Aligned joins: " << report.alignments.size() << "\n"
           << "Duplicate sections: ";
    const auto duplicates = static_cast<std::size_t>(std::count_if(
        report.alignments.begin(), report.alignments.end(),
        [](const scroll::ScrollFrameAlignment& alignment) { return alignment.duplicate_section; }));
    output << duplicates << "\n"
           << "Review required: " << (report.requires_review ? "yes" : "no") << "\n";
    if (report.capture_frame_limit_reached) {
        output << "Capture frame cap: reached; the core did not request another frame to determine whether more remained.\n";
    }
    if (report.image) {
        output << "Stitched image: " << report.image->width << " × " << report.image->height
               << " pixels\n"
               << "Image memory: " << report.image->rgba_pixels.size() << " bytes\n";
    } else {
        output << "Stitched image: unavailable because at least one join needs review.\n";
    }
    output << "\nAlignment values are pixel-match estimates. They do not prove semantic continuity. Review accepted joins and duplicate-section flags before sharing the result.";
    output << " Accepted seam rows can be adjusted manually and previewed. Low-confidence joins remain blocked. Guided screen capture uses the full selected display, stays on one display per session, and cannot interrupt an in-progress native capture call. Outputs are raster-only and omit source metadata and color profiles.";
    return output.str();
}

[[nodiscard]] std::vector<std::uint8_t> make_preview_rgb(const scroll::StitchedScrollImage& image,
                                                         std::uint32_t& preview_width,
                                                         std::uint32_t& preview_height,
                                                         std::stop_token cancellation) {
    if (image.width == 0U || image.height == 0U || image.rgba_pixels.empty()) return {};
    const auto scale = std::min({1.0,
        static_cast<double>(kPreviewMaximumWidth) / image.width,
        static_cast<double>(kPreviewMaximumHeight) / image.height});
    preview_width = std::max(1U, static_cast<std::uint32_t>(std::floor(image.width * scale)));
    preview_height = std::max(1U, static_cast<std::uint32_t>(std::floor(image.height * scale)));
    const auto bytes = static_cast<std::size_t>(preview_width) * preview_height * 3U;
    std::vector<std::uint8_t> preview(bytes, 255U);
    for (std::uint32_t y = 0U; y < preview_height; ++y) {
        if ((y & 0x1fU) == 0U && cancellation.stop_requested()) return {};
        const auto source_y = static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(y) * image.height) / preview_height);
        for (std::uint32_t x = 0U; x < preview_width; ++x) {
            const auto source_x = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(x) * image.width) / preview_width);
            const auto source_offset = static_cast<std::size_t>(source_y) * image.row_stride +
                                       static_cast<std::size_t>(source_x) * 4U;
            const auto preview_offset = (static_cast<std::size_t>(y) * preview_width + x) * 3U;
            const auto alpha = static_cast<std::uint32_t>(image.rgba_pixels[source_offset + 3U]);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const auto value = static_cast<std::uint32_t>(image.rgba_pixels[source_offset + channel]);
                preview[preview_offset + channel] = static_cast<std::uint8_t>(
                    (value * alpha + 255U * (255U - alpha) + 127U) / 255U);
            }
        }
    }
    return preview;
}

void append_little_endian(std::vector<std::uint8_t>& output, std::uint32_t value, unsigned byte_count) {
    for (unsigned index = 0U; index < byte_count; ++index) {
        output.push_back(static_cast<std::uint8_t>((value >> (index * 8U)) & 0xffU));
    }
}

[[nodiscard]] nudglet::OperationResult<std::vector<std::uint8_t>> encode_long_bmp(
    const scroll::StitchedScrollImage& image,
    std::size_t maximum_bytes,
    std::stop_token cancellation) {
    using Result = nudglet::OperationResult<std::vector<std::uint8_t>>;
    const auto failure = [](nudglet::OperationErrorCode code, std::string message) -> Result {
        return nudglet::OperationError{code, std::move(message)};
    };
    if (cancellation.stop_requested()) {
        return failure(nudglet::OperationErrorCode::cancelled, "Long-image encoding was cancelled.");
    }
    if (image.width == 0U || image.height == 0U ||
        image.width > scroll::kScrollStitcherMaximumOutputDimension ||
        image.height > scroll::kScrollStitcherMaximumOutputDimension ||
        image.rgba_pixels.empty() || maximum_bytes < 54U ||
        maximum_bytes > scroll::kScrollStitcherMaximumOutputBytes) {
        return failure(nudglet::OperationErrorCode::invalid_input,
                       "The stitched image or BMP output-size limit is invalid.");
    }
    const auto row_bytes = static_cast<std::uint64_t>(image.width) * 3U;
    const auto row_stride = (row_bytes + 3U) & ~std::uint64_t{3U};
    const auto pixel_bytes = row_stride * image.height;
    const auto file_bytes = pixel_bytes + 54U;
    if (file_bytes > maximum_bytes) {
        return failure(nudglet::OperationErrorCode::io_error,
                       "The BMP exceeds the 256 MiB workspace export limit; export a paginated PDF instead.");
    }
    if (file_bytes > std::numeric_limits<std::uint32_t>::max() ||
        row_stride > std::numeric_limits<std::uint32_t>::max() ||
        image.width > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) ||
        image.height > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
        return failure(nudglet::OperationErrorCode::io_error,
                       "The stitched image exceeds classic BMP's 4 GiB size limit; export a paginated PDF instead.");
    }

    std::vector<std::uint8_t> output;
    output.reserve(static_cast<std::size_t>(file_bytes));
    output.push_back('B'); output.push_back('M');
    append_little_endian(output, static_cast<std::uint32_t>(file_bytes), 4U);
    append_little_endian(output, 0U, 4U);
    append_little_endian(output, 54U, 4U);
    append_little_endian(output, 40U, 4U);
    append_little_endian(output, image.width, 4U);
    append_little_endian(output, image.height, 4U); // Positive height stores rows bottom-up.
    append_little_endian(output, 1U, 2U);
    append_little_endian(output, 24U, 2U);
    append_little_endian(output, 0U, 4U);
    append_little_endian(output, static_cast<std::uint32_t>(pixel_bytes), 4U);
    append_little_endian(output, 2'835U, 4U);
    append_little_endian(output, 2'835U, 4U);
    append_little_endian(output, 0U, 4U);
    append_little_endian(output, 0U, 4U);
    const auto padding_bytes = static_cast<std::size_t>(row_stride - row_bytes);
    for (std::uint32_t destination_row = 0U; destination_row < image.height; ++destination_row) {
        if ((destination_row & 0x1fU) == 0U && cancellation.stop_requested()) {
            return failure(nudglet::OperationErrorCode::cancelled, "Long-image encoding was cancelled.");
        }
        const auto source_y = image.height - 1U - destination_row;
        for (std::uint32_t x = 0U; x < image.width; ++x) {
            const auto source_offset = static_cast<std::size_t>(source_y) * image.row_stride +
                                       static_cast<std::size_t>(x) * 4U;
            const auto alpha = static_cast<std::uint32_t>(image.rgba_pixels[source_offset + 3U]);
            for (const std::size_t channel : {2U, 1U, 0U}) {
                const auto value = static_cast<std::uint32_t>(image.rgba_pixels[source_offset + channel]);
                output.push_back(static_cast<std::uint8_t>(
                    (value * alpha + 255U * (255U - alpha) + 127U) / 255U));
            }
        }
        output.insert(output.end(), padding_bytes, 0U);
    }
    return output;
}

[[nodiscard]] nudglet::OperationResult<std::vector<std::uint8_t>> encode_raster_pdf(
    const scroll::StitchedScrollImage& image,
    const scroll::PdfRasterExportPlan& plan,
    std::size_t maximum_bytes,
    std::stop_token cancellation) {
    using Result = nudglet::OperationResult<std::vector<std::uint8_t>>;
    const auto failure = [](nudglet::OperationErrorCode code, std::string message) -> Result {
        return nudglet::OperationError{code, std::move(message)};
    };
    if (cancellation.stop_requested()) {
        return failure(nudglet::OperationErrorCode::cancelled, "PDF encoding was cancelled.");
    }
    if (image.width == 0U || image.height == 0U || image.width != plan.image_width ||
        image.height != plan.image_height || image.rgba_pixels.empty() || plan.pages.empty() ||
        plan.pages.size() > scroll::kScrollStitcherMaximumPdfPages ||
        plan.pages.size() > nudglet::diagnostics::kRasterPdfEncoderMaximumPages ||
        maximum_bytes == 0U || maximum_bytes > nudglet::diagnostics::kRasterPdfEncoderMaximumOutputBytes) {
        return failure(nudglet::OperationErrorCode::invalid_input,
                       "The bounded PDF page plan or stitched pixels are invalid.");
    }

    std::vector<nudglet::diagnostics::RasterPdfPageView> pages;
    pages.reserve(plan.pages.size());
    const auto pixels = std::span<const std::uint8_t>(image.rgba_pixels.data(), image.rgba_pixels.size());
    for (std::size_t index = 0U; index < plan.pages.size(); ++index) {
        if (cancellation.stop_requested()) {
            return failure(nudglet::OperationErrorCode::cancelled, "PDF encoding was cancelled.");
        }
        const auto& slice = plan.pages[index];
        const auto source_right = static_cast<std::uint64_t>(slice.source_x) + slice.source_width;
        const auto source_bottom = static_cast<std::uint64_t>(slice.source_y) + slice.source_height;
        if (slice.page_index != index || slice.source_width == 0U || slice.source_height == 0U ||
            source_right > image.width || source_bottom > image.height) {
            return failure(nudglet::OperationErrorCode::invalid_input,
                           "The PDF page plan contains a slice outside the stitched image bounds.");
        }
        pages.push_back({pixels, image.width, image.height, image.row_stride,
                         slice.source_x, slice.source_y, slice.source_width, slice.source_height,
                         slice.page_width_points, slice.page_height_points,
                         slice.content_x_points,
                         slice.page_height_points - slice.content_y_points - slice.content_height_points,
                         slice.content_width_points, slice.content_height_points});
    }

    nudglet::diagnostics::RasterPdfEncoderOptions options;
    options.maximum_pages = plan.pages.size();
    options.maximum_output_bytes = maximum_bytes;
    return nudglet::diagnostics::encode_raster_pdf(pages, options, cancellation);
}
[[nodiscard]] std::variant<std::size_t, nudglet::OperationError> write_new_file_verified(
    const std::filesystem::path& path,
    std::span<const std::uint8_t> bytes,
    std::stop_token cancellation) {
    using Return = std::variant<std::size_t, nudglet::OperationError>;
    if (bytes.empty()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The encoded output is empty."};
    }
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Output writing was cancelled before creating a file."};
    }
    std::string directory_error;
    if (!ordinary_local_directory(path.parent_path(), directory_error)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, std::move(directory_error)};
    }
    bool success = true;
    std::string failure_message;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return nudglet::OperationError{code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? nudglet::OperationErrorCode::io_error : nudglet::OperationErrorCode::permission_denied,
            code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                ? "The selected output already exists. Existing files are never overwritten."
                : "Could not create the new output file in the selected local folder."};
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; failure_message = "Output writing was cancelled."; break; }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written{};
        if (!WriteFile(file, bytes.data() + offset, amount, &written, nullptr) || written != amount) {
            success = false; failure_message = "Could not write the complete output file."; break;
        }
        offset += written;
    }
    if (success && !FlushFileBuffers(file)) { success = false; failure_message = "Could not flush the output file to storage."; }
    if (success) {
        LARGE_INTEGER start{};
        if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) {
            success = false; failure_message = "Could not rewind the output for read-back verification.";
        }
    }
    offset = 0U;
    std::array<std::uint8_t, 64U << 10U> buffer{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; failure_message = "Output verification was cancelled."; break; }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), bytes.size() - offset));
        DWORD read{};
        if (!ReadFile(file, buffer.data(), amount, &read, nullptr) || read != amount ||
            std::memcmp(buffer.data(), bytes.data() + offset, amount) != 0) {
            success = false; failure_message = "The output failed byte-for-byte read-back verification."; break;
        }
        offset += read;
    }
    CloseHandle(file);
    if (!success) {
        DeleteFileW(path.c_str());
        return nudglet::OperationError{cancellation.stop_requested()
            ? nudglet::OperationErrorCode::cancelled : nudglet::OperationErrorCode::io_error,
            std::move(failure_message)};
    }
#else
    int flags = O_RDWR | O_CREAT | O_EXCL;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int file = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0) {
        return nudglet::OperationError{errno == EEXIST
            ? nudglet::OperationErrorCode::io_error : nudglet::OperationErrorCode::permission_denied,
            errno == EEXIST
                ? "The selected output already exists. Existing files are never overwritten."
                : "Could not create the new output file in the selected local folder."};
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; failure_message = "Output writing was cancelled."; break; }
        const auto amount = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto written = ::write(file, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { success = false; failure_message = "Could not write the complete output file."; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(file) != 0) { success = false; failure_message = "Could not flush the output file to storage."; }
    if (success && ::lseek(file, 0, SEEK_SET) < 0) {
        success = false; failure_message = "Could not rewind the output for read-back verification.";
    }
    offset = 0U;
    std::array<std::uint8_t, 64U << 10U> buffer{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; failure_message = "Output verification was cancelled."; break; }
        const auto amount = std::min<std::size_t>(buffer.size(), bytes.size() - offset);
        const auto count = ::read(file, buffer.data(), amount);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0 || static_cast<std::size_t>(count) != amount ||
            std::memcmp(buffer.data(), bytes.data() + offset, amount) != 0) {
            success = false; failure_message = "The output failed byte-for-byte read-back verification."; break;
        }
        offset += static_cast<std::size_t>(count);
    }
    const int close_result = ::close(file);
    if (success && close_result != 0) { success = false; failure_message = "Could not close the verified output file."; }
    if (!success) {
        (void)::unlink(path.c_str());
        return nudglet::OperationError{cancellation.stop_requested()
            ? nudglet::OperationErrorCode::cancelled : nudglet::OperationErrorCode::io_error,
            std::move(failure_message)};
    }
#endif
    return bytes.size();
}

[[nodiscard]] std::optional<std::vector<std::filesystem::path>> choose_capture_files(
    std::size_t maximum_remaining, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose ordered local viewport screenshots");
    chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
    chooser.options(0);
    chooser.filter("Supported screenshots\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local screenshot picker could not open.";
        return std::nullopt;
    }
    const int count = chooser.count();
    if (count <= 0) return std::vector<std::filesystem::path>{};
    if (static_cast<std::size_t>(count) > maximum_remaining) {
        error = "The selection exceeds the 32-capture limit.";
        return std::nullopt;
    }
    std::vector<std::filesystem::path> paths;
    paths.reserve(static_cast<std::size_t>(count));
    try {
        for (int index = 0; index < count; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr || raw[0] == '\0') continue;
            const std::string selected(raw);
            if (selected.size() > kMaximumPathBytes) {
                error = "A selected screenshot path exceeds the supported 16 KiB path limit.";
                return std::nullopt;
            }
            auto path = path_from_utf8(selected);
            if (path.empty() || path.filename().empty()) {
                error = "A selected screenshot path is not a valid local file path.";
                return std::nullopt;
            }
            paths.push_back(std::move(path));
        }
    } catch (const std::exception&) {
        error = "A selected screenshot path could not be represented as UTF-8.";
        return std::nullopt;
    }
    return paths;
}

[[nodiscard]] std::string_view export_format_name(ExportFormat format) {
    switch (format) {
    case ExportFormat::png: return "PNG";
    case ExportFormat::bmp: return "BMP";
    case ExportFormat::pdf: return "PDF";
    }
    return "image";
}

[[nodiscard]] std::string_view export_format_extension(ExportFormat format) {
    switch (format) {
    case ExportFormat::png: return ".png";
    case ExportFormat::bmp: return ".bmp";
    case ExportFormat::pdf: return ".pdf";
    }
    return {};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_output_path(ExportFormat format,
                                                                       std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(format == ExportFormat::pdf ? "Save new scrolling capture PDF" :
                  format == ExportFormat::bmp ? "Save new scrolling capture BMP" :
                                                "Save new scrolling capture PNG");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter(format == ExportFormat::pdf ? "PDF document\t*.pdf" :
                   format == ExportFormat::bmp ? "BMP image\t*.bmp" : "PNG image\t*.png");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local output picker could not open.";
        return std::nullopt;
    }
    const char* raw = chooser.filename();
    if (raw == nullptr || raw[0] == '\0') return std::nullopt;
    const std::string selected(raw);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected output path exceeds the supported 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(selected);
        if (path.empty() || path.filename().empty() || path.parent_path().empty()) {
            error = "Choose a complete output filename in an existing local folder.";
            return std::nullopt;
        }
        auto extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        const auto expected = export_format_extension(format);
        if (extension.empty()) path += std::string(expected);
        else if (extension != expected) {
            error = "The output filename must use the " + std::string(expected) + " extension.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The output path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

class CapturePromptBridge final : public nudglet::platform::ScrollCaptureUserInteraction {
    struct RequestState {
        std::size_t frame_index{};
        std::vector<nudglet::platform::ScrollCaptureDisplay> displays;
        std::optional<std::string> active_display_id;
        std::mutex mutex;
        std::condition_variable condition;
        bool completed{};
        std::optional<nudglet::platform::ScrollCaptureUserAction> action;
        std::optional<nudglet::OperationError> error;
    };

    struct UiSync {
        std::mutex mutex;
        std::condition_variable condition;
        bool completed{};
        std::optional<nudglet::OperationError> error;
    };

    struct State;
    struct ShowPayload {
        std::weak_ptr<State> state;
        std::shared_ptr<RequestState> request;
    };
    struct SyncPayload {
        std::weak_ptr<State> state;
        std::shared_ptr<UiSync> sync;
    };

    struct State final : std::enable_shared_from_this<State> {
        State() {
            window = new Fl_Window(470, 205, "Guided screen capture");
            window->begin();
            title = new Fl_Box(18, 13, 434, 25, "Capture a viewport from one display");
            title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            title->labelfont(FL_HELVETICA_BOLD);
            title->labelsize(14);
            instructions = new Fl_Box(18, 42, 434, 38,
                "Captures the full display, including notifications. Scroll the source app yourself; Nudglet never controls it.");
            instructions->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
            instructions->labelsize(11);
            display_choice = new Fl_Choice(18, 91, 434, 27, "Display");
            capture_button = new Fl_Button(18, 151, 152, 32, "Capture viewport");
            finish_button = new Fl_Button(178, 151, 128, 32, "Finish session");
            cancel_button = new Fl_Button(314, 151, 138, 32, "Cancel session");
            capture_button->callback(capture_callback, this);
            finish_button->callback(finish_callback, this);
            cancel_button->callback(cancel_callback, this);
            window->callback(window_close_callback, this);
            window->size_range(470, 205, 470, 205);
            window->set_non_modal();
            window->end();
        }

        ~State() {
            if (window != nullptr) delete window;
        }

        static void show_request_callback(void* data) {
            std::unique_ptr<ShowPayload> payload(static_cast<ShowPayload*>(data));
            if (payload == nullptr) return;
            if (auto state = payload->state.lock()) state->show_request(payload->request);
        }

        static void cancel_request_callback(void* data) {
            std::unique_ptr<ShowPayload> payload(static_cast<ShowPayload*>(data));
            if (payload == nullptr) return;
            if (auto state = payload->state.lock()) state->hide_request(payload->request);
        }

        static void begin_capture_callback(void* data) {
            std::unique_ptr<SyncPayload> payload(static_cast<SyncPayload*>(data));
            if (payload == nullptr) return;
            auto state = payload->state.lock();
            if (!state || state->shutting_down.load(std::memory_order_acquire)) {
                complete_sync(payload->sync, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "Screen capture was cancelled."});
                return;
            }
            state->hide_visible_windows();
            Fl::flush();
            auto* timer_payload = new SyncPayload{state, payload->sync};
            Fl::add_timeout(0.14, capture_hidden_callback, timer_payload);
        }

        static void capture_hidden_callback(void* data) {
            std::unique_ptr<SyncPayload> payload(static_cast<SyncPayload*>(data));
            if (payload == nullptr) return;
            auto state = payload->state.lock();
            if (!state) {
                complete_sync(payload->sync, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The desktop capture session closed."});
                return;
            }
            if (state->shutting_down.load(std::memory_order_acquire)) {
                state->restore_visible_windows();
                complete_sync(payload->sync, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The desktop capture session closed."});
                return;
            }
            complete_sync(payload->sync);
        }

        static void cancel_begin_capture_callback(void* data) {
            std::unique_ptr<SyncPayload> payload(static_cast<SyncPayload*>(data));
            if (payload == nullptr) return;
            if (auto state = payload->state.lock()) state->restore_visible_windows();
            complete_sync(payload->sync, nudglet::OperationError{
                nudglet::OperationErrorCode::cancelled, "Screen capture was cancelled."});
        }

        static void restore_capture_callback(void* data) {
            std::unique_ptr<SyncPayload> payload(static_cast<SyncPayload*>(data));
            if (payload == nullptr) return;
            if (auto state = payload->state.lock()) state->restore_visible_windows();
            complete_sync(payload->sync);
        }

        static void capture_callback(Fl_Widget*, void* data) {
            auto* state = static_cast<State*>(data);
            if (state != nullptr) state->complete_action(nudglet::platform::ScrollCaptureUserDecision::capture_frame);
        }

        static void finish_callback(Fl_Widget*, void* data) {
            auto* state = static_cast<State*>(data);
            if (state != nullptr) state->complete_action(nudglet::platform::ScrollCaptureUserDecision::finish);
        }

        static void cancel_callback(Fl_Widget*, void* data) {
            auto* state = static_cast<State*>(data);
            if (state != nullptr) state->complete_action(nudglet::platform::ScrollCaptureUserDecision::cancel);
        }

        static void window_close_callback(Fl_Widget*, void* data) {
            auto* state = static_cast<State*>(data);
            if (state != nullptr) state->complete_action(nudglet::platform::ScrollCaptureUserDecision::cancel);
        }

        static void complete_sync(const std::shared_ptr<UiSync>& sync,
                                  std::optional<nudglet::OperationError> error = std::nullopt) {
            if (sync == nullptr) return;
            {
                std::lock_guard lock(sync->mutex);
                if (sync->completed) return;
                sync->error = std::move(error);
                sync->completed = true;
            }
            sync->condition.notify_all();
        }

        static void complete_request(const std::shared_ptr<RequestState>& request,
                                     std::optional<nudglet::platform::ScrollCaptureUserAction> action,
                                     std::optional<nudglet::OperationError> error = std::nullopt) {
            if (request == nullptr) return;
            {
                std::lock_guard lock(request->mutex);
                if (request->completed) return;
                request->action = std::move(action);
                request->error = std::move(error);
                request->completed = true;
            }
            request->condition.notify_all();
        }

        void show_request(const std::shared_ptr<RequestState>& request) {
            if (shutting_down.load(std::memory_order_acquire)) {
                complete_request(request, std::nullopt, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The scrolling capture workspace is closing."});
                return;
            }
            {
                std::lock_guard lock(request->mutex);
                if (request->completed) return;
            }
            if (active_request != nullptr) {
                complete_request(request, std::nullopt, nudglet::OperationError{
                    nudglet::OperationErrorCode::internal_error, "A screen capture prompt is already open."});
                return;
            }
            active_request = request;
            display_choice->clear();
            display_choices.clear();
            int selected_index = 0;
            for (std::size_t index = 0U; index < request->displays.size(); ++index) {
                const auto& display = request->displays[index];
                const auto label = display.name + " — " + std::to_string(display.width) + " × " +
                                   std::to_string(display.height) + " px";
                display_choice->add(label.c_str());
                display_choices.push_back(display.id);
                if (request->active_display_id && display.id == *request->active_display_id) {
                    selected_index = static_cast<int>(index);
                } else if (!request->active_display_id && display.primary) {
                    selected_index = static_cast<int>(index);
                }
            }
            display_choice->value(selected_index);
            if (request->active_display_id) display_choice->deactivate();
            else display_choice->activate();
            if (request->frame_index == 0U) finish_button->deactivate();
            else finish_button->activate();
            title->copy_label(request->frame_index == 0U ? "Start a guided screen capture" :
                                                           "Capture the next viewport" );
            capture_button->copy_label(request->frame_index == 0U ? "Capture viewport" : "Capture next" );
            instructions->copy_label(request->active_display_id
                ? "The display stays fixed. Each action captures its full screen; scroll the source app yourself between captures."
                : "Choose one display. Each action captures its full screen, including notifications; Nudglet never controls the source app.");
            window->show();
            window->take_focus();
        }

        void hide_request(const std::shared_ptr<RequestState>& request) {
            if (active_request == request) {
                window->hide();
                active_request.reset();
            }
        }

        void complete_action(nudglet::platform::ScrollCaptureUserDecision decision) {
            if (active_request == nullptr) return;
            nudglet::platform::ScrollCaptureUserAction action;
            action.decision = decision;
            if (decision == nudglet::platform::ScrollCaptureUserDecision::capture_frame) {
                const int selected = display_choice->value();
                if (selected < 0 || static_cast<std::size_t>(selected) >= display_choices.size()) {
                    complete_request(active_request, std::nullopt, nudglet::OperationError{
                        nudglet::OperationErrorCode::invalid_input, "Choose an available display before capture."});
                    window->hide();
                    active_request.reset();
                    return;
                }
                action.display_id = display_choices[static_cast<std::size_t>(selected)];
            }
            auto request = active_request;
            window->hide();
            active_request.reset();
            complete_request(request, std::move(action));
        }

        void hide_visible_windows() {
            hidden_windows.clear();
            for (Fl_Window* current = Fl::first_window(); current != nullptr; current = Fl::next_window(current)) {
                if (current->visible()) {
                    hidden_windows.push_back(current);
                    current->hide();
                }
            }
        }

        void restore_visible_windows() {
            for (auto* hidden : hidden_windows) {
                if (hidden != nullptr) hidden->show();
            }
            hidden_windows.clear();
            Fl::flush();
        }

        [[nodiscard]] bool register_request(const std::shared_ptr<RequestState>& request) {
            std::lock_guard lock(registry_mutex);
            if (shutting_down.load(std::memory_order_acquire)) return false;
            requests.erase(std::remove_if(requests.begin(), requests.end(),
                [](const auto& weak) { return weak.expired(); }), requests.end());
            requests.push_back(request);
            return true;
        }

        [[nodiscard]] bool register_sync(const std::shared_ptr<UiSync>& sync) {
            std::lock_guard lock(registry_mutex);
            if (shutting_down.load(std::memory_order_acquire)) return false;
            syncs.erase(std::remove_if(syncs.begin(), syncs.end(),
                [](const auto& weak) { return weak.expired(); }), syncs.end());
            syncs.push_back(sync);
            return true;
        }

        void shutdown() {
            if (shutting_down.exchange(true, std::memory_order_acq_rel)) return;
            if (window != nullptr) window->hide();
            active_request.reset();
            restore_visible_windows();
            std::vector<std::shared_ptr<RequestState>> request_snapshot;
            std::vector<std::shared_ptr<UiSync>> sync_snapshot;
            {
                std::lock_guard lock(registry_mutex);
                for (const auto& weak : requests) if (auto request = weak.lock()) request_snapshot.push_back(request);
                for (const auto& weak : syncs) if (auto sync = weak.lock()) sync_snapshot.push_back(sync);
                requests.clear();
                syncs.clear();
            }
            for (const auto& request : request_snapshot) {
                complete_request(request, std::nullopt, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The scrolling capture workspace is closing."});
            }
            for (const auto& sync : sync_snapshot) {
                complete_sync(sync, nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The scrolling capture workspace is closing."});
            }
        }

        Fl_Window* window{};
        Fl_Box* title{};
        Fl_Box* instructions{};
        Fl_Choice* display_choice{};
        Fl_Button* capture_button{};
        Fl_Button* finish_button{};
        Fl_Button* cancel_button{};
        std::vector<std::string> display_choices;
        std::vector<Fl_Window*> hidden_windows;
        std::shared_ptr<RequestState> active_request;
        std::atomic<bool> shutting_down{};
        std::mutex registry_mutex;
        std::vector<std::weak_ptr<RequestState>> requests;
        std::vector<std::weak_ptr<UiSync>> syncs;
    };

public:
    CapturePromptBridge() : state_(std::make_shared<State>()) {}
    ~CapturePromptBridge() override = default;

    [[nodiscard]] OperationResult<nudglet::platform::ScrollCaptureUserAction>
    request_action(std::size_t frame_index,
                   std::span<const nudglet::platform::ScrollCaptureDisplay> displays,
                   std::optional<std::string_view> active_display_id,
                   std::stop_token cancellation) override {
        auto request = std::make_shared<RequestState>();
        request->frame_index = frame_index;
        request->displays.assign(displays.begin(), displays.end());
        if (active_display_id) request->active_display_id = std::string(*active_display_id);
        if (state_->shutting_down.load(std::memory_order_acquire)) {
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "The scrolling capture workspace is closing."};
        }
        if (!state_->register_request(request)) {
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "The scrolling capture workspace is closing."};
        }
        Fl::awake(State::show_request_callback,
                  new ShowPayload{state_, request});
        std::unique_lock lock(request->mutex);
        while (!request->completed && !cancellation.stop_requested()) {
            request->condition.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (!request->completed) {
            request->error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                                     "Screen capture was cancelled."};
            request->completed = true;
            lock.unlock();
            request->condition.notify_all();
            Fl::awake(State::cancel_request_callback,
                      new ShowPayload{state_, request});
            return *request->error;
        }
        if (request->error) return *request->error;
        if (!request->action) {
            return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                           "The screen capture prompt returned no action."};
        }
        return std::move(*request->action);
    }

    [[nodiscard]] OperationResult<std::monostate>
    before_capture(std::string_view, std::stop_token cancellation) override {
        if (cancellation.stop_requested()) return capture_cancelled();
        if (state_->shutting_down.load(std::memory_order_acquire)) return capture_cancelled();
        auto sync = std::make_shared<UiSync>();
        if (!state_->register_sync(sync)) return capture_cancelled();
        Fl::awake(State::begin_capture_callback, new SyncPayload{state_, sync});
        return wait_sync(sync, cancellation, true);
    }

    [[nodiscard]] OperationResult<std::monostate>
    after_capture(std::stop_token) override {
        if (state_->shutting_down.load(std::memory_order_acquire)) return std::monostate{};
        auto sync = std::make_shared<UiSync>();
        if (!state_->register_sync(sync)) return std::monostate{};
        Fl::awake(State::restore_capture_callback, new SyncPayload{state_, sync});
        std::unique_lock lock(sync->mutex);
        sync->condition.wait(lock, [&] { return sync->completed; });
        if (sync->error) return *sync->error;
        return std::monostate{};
    }

    void shutdown() { state_->shutdown(); }

private:
    static nudglet::OperationError capture_cancelled() {
        return {nudglet::OperationErrorCode::cancelled, "Screen capture was cancelled."};
    }

    OperationResult<std::monostate> wait_sync(const std::shared_ptr<UiSync>& sync,
                                               std::stop_token cancellation,
                                               bool restore_on_cancel) {
        std::unique_lock lock(sync->mutex);
        while (!sync->completed && !cancellation.stop_requested()) {
            sync->condition.wait_for(lock, std::chrono::milliseconds(40));
        }
        if (!sync->completed) {
            sync->error = capture_cancelled();
            sync->completed = true;
            lock.unlock();
            sync->condition.notify_all();
            if (restore_on_cancel) {
                Fl::awake(State::cancel_begin_capture_callback,
                          new SyncPayload{state_, sync});
            }
            return *sync->error;
        }
        if (sync->error) return *sync->error;
        return std::monostate{};
    }

    std::shared_ptr<State> state_;
};

} // namespace

class ScrollCaptureStitcherWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, ScrollCaptureStitcherWorkspaceCallbacks callbacks)
        : parent_tabs_(&parent_tabs), callbacks_(std::move(callbacks)), capture_interaction_() {
        build_page();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        capture_interaction_.shutdown();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        clear_preview();
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle(context->action);
    }

    static void browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) {
            self->show_selected_alignment();
            self->update_controls();
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_worker();
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

    void bind(Fl_Button* button, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        button->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 16;
        const int full = std::max(140, width - 32);
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Scrolling Capture Stitcher");
        page_->begin();

        auto* title = new Fl_Box(left, y + 7, full, 28, "Scrolling Capture Stitcher");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 35, full, 48,
            "Capture a chosen display on demand, scroll the source app yourself, then capture the next viewport. Nudglet never controls the source app; it hides its windows for each capture. Imported and captured frames can be reordered, reviewed, and removed. Keep 30–60% overlap. Limits: 32 frames per session; 64 MiB per-image imported source. PNG: 16,384 px / 16 MP / 64 MiB. BMP: 256 MiB cap. PDF: 256 pages. Outputs omit source metadata and color profiles.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        int button_x = left;
        add_button_ = make_button(button_x, y + 87, 145, "Add screenshots…", true); button_x += 151;
        screen_capture_button_ = make_button(button_x, y + 87, 126, "Capture screen…"); button_x += 132;
        move_up_button_ = make_button(button_x, y + 87, 76, "Move up"); button_x += 82;
        move_down_button_ = make_button(button_x, y + 87, 84, "Move down"); button_x += 90;
        remove_button_ = make_button(button_x, y + 87, 92, "Remove"); button_x += 98;
        clear_button_ = make_button(button_x, y + 87, 72, "Clear");

        const int option_y = y + 126;
        make_caption(left, option_y, 60, "Min overlap");
        minimum_overlap_input_ = new Fl_Float_Input(left + 63, option_y - 1, 58, 24);
        minimum_overlap_input_->value("0.15");
        make_caption(left + 126, option_y, 61, "Max overlap");
        maximum_overlap_input_ = new Fl_Float_Input(left + 190, option_y - 1, 58, 24);
        maximum_overlap_input_->value("0.85");
        make_caption(left + 255, option_y, 82, "Min confidence");
        minimum_confidence_input_ = new Fl_Float_Input(left + 339, option_y - 1, 56, 24);
        minimum_confidence_input_->value("0.20");
        make_caption(left + 402, option_y, 63, "PDF overlap");
        pdf_overlap_input_ = new Fl_Float_Input(left + 467, option_y - 1, 54, 24);
        pdf_overlap_input_->value("0");
        make_caption(left + 528, option_y, 45, "Format");
        format_choice_ = new Fl_Choice(left + 574, option_y - 1, 150, 25);
        format_choice_->add("PNG long image");
        format_choice_->add("BMP long image");
        format_choice_->add("PDF pages");
        format_choice_->value(0);
        format_choice_->callback([](Fl_Widget*, void* data) {
            auto* self = static_cast<Impl*>(data);
            if (self != nullptr) {
                if (self->output_path_) {
                    auto extension = self->output_path_->extension().string();
                    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
                        return static_cast<char>(std::tolower(value));
                    });
                    const auto format = self->selected_format();
                    if (extension != export_format_extension(format)) {
                        self->output_path_.reset();
                    }
                }
                self->update_output_label();
                self->update_controls();
            }
        }, this);
        minimum_overlap_input_->callback(alignment_setting_callback, this);
        maximum_overlap_input_->callback(alignment_setting_callback, this);
        minimum_confidence_input_->callback(alignment_setting_callback, this);
        const int action_y = y + 157;
        int action_right = left + full;
        cancel_button_ = make_button(action_right - 75, action_y, 75, "Cancel");
        action_right -= 82;
        export_button_ = make_button(action_right - 130, action_y, 130, "Export reviewed", true);
        action_right -= 137;
        rerender_button_ = make_button(action_right - 132, action_y, 132, "Re-render preview");
        action_right -= 139;
        output_button_ = make_button(action_right - 132, action_y, 132, "Choose output…");

        const int status_y = y + 194;
        status_ = new Fl_Box(left, status_y, full, 25, "Add at least two captures in reading order.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        progress_ = new Fl_Progress(left, status_y + 26, full, 12);
        progress_->minimum(0.0F);
        progress_->maximum(1.0F);
        progress_->value(0.0F);
        progress_->color(fl_rgb_color(235U, 238U, 241U));
        progress_->selection_color(fl_rgb_color(78U, 130U, 180U));

        const int results_y = status_y + 50;
        const int lower_height = std::max(90, height - (results_y - y + 16));
        const int list_width = std::max(220, std::min(330, full / 3));
        make_caption(left, results_y, list_width, "Capture sequence and join review");
        capture_browser_ = new Fl_Browser(left, results_y + 20, list_width, lower_height - 22);
        capture_browser_->type(FL_HOLD_BROWSER);
        capture_browser_->textsize(10);
        capture_browser_->callback(browser_callback, this);
        make_caption(left + list_width + 14, results_y, full - list_width - 14, "Stitch preview");
        const int preview_x = left + list_width + 14;
        const int preview_width = std::max(120, full - list_width - 14);
        const int preview_height = std::min(315, std::max(120, lower_height / 2));
        preview_box_ = new Fl_Box(preview_x, results_y + 20, preview_width, preview_height,
            "A downscaled preview will appear here after successful alignment.");
        preview_box_->box(FL_DOWN_BOX);
        preview_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        preview_box_->color(fl_rgb_color(245U, 246U, 248U));
        const int seam_controls_y = results_y + 25 + preview_height;
        make_caption(preview_x + 4, seam_controls_y + 3, 68, "Seam row");
        seam_input_ = new Fl_Int_Input(preview_x + 72, seam_controls_y, 76, 26);
        seam_input_->value("0");
        apply_seam_button_ = make_button(preview_x + 152, seam_controls_y - 2, 86, "Apply row");
        automatic_seam_button_ = make_button(preview_x + 242, seam_controls_y - 2, 116, "Use automatic");
        seam_range_label_ = new Fl_Box(preview_x + 364, seam_controls_y, std::max(80, preview_width - 368), 26,
            "Select an accepted join");
        seam_range_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        seam_range_label_->labelsize(10);
        details_ = new Fl_Multiline_Output(preview_x, results_y + 55 + preview_height,
            preview_width, std::max(44, lower_height - preview_height - 57),
            "Guided workflow: choose Capture screen to select one display and choose Capture next, Finish, or Cancel. Each accepted frame is captured only after your explicit action; Nudglet windows are hidden during pixel capture. Scroll and wait for motion to settle yourself. Captures include the full display, so review and remove unwanted frames before stitching. Imported screenshots and in-memory captures share one reorderable sequence.\n\nSelect Align & preview first. Then review each join: for each accepted join the detected seam row and overlap range are shown; enter a row within that range, then choose Apply row. Use automatic to restore the detected row. Re-render the preview to see edits; Export reviewed always rerenders from the current seam rows. Collapsed exact duplicate frames remain omitted. Low-confidence joins stay blocked.\n\nLimits: 32 captures; 64 MiB per imported source; 512 MiB combined input; 32 megapixels combined decoded input; 256 MiB stitched image; 100,000 px per output dimension. Screen frames are bounded to 16 MP / 64 MiB RGBA and converted to RGB24 in memory. PNG: 16,384 px, 16 megapixels, 64 MiB output. BMP: 256 MiB workspace cap and classic 4 GiB format ceiling. PDF: up to 256 raster pages and 256 MiB. Outputs omit source metadata and color profiles.");
        details_->readonly(true);
        details_->textsize(10);
        details_->color(fl_rgb_color(248U, 249U, 250U));

        bind(add_button_, Action::add_captures, 0U);
        bind(move_up_button_, Action::move_up, 1U);
        bind(move_down_button_, Action::move_down, 2U);
        bind(remove_button_, Action::remove_capture, 3U);
        bind(clear_button_, Action::clear_captures, 4U);
        bind(output_button_, Action::choose_output, 5U);
        bind(rerender_button_, Action::rerender_preview, 6U);
        bind(apply_seam_button_, Action::apply_seam, 7U);
        bind(automatic_seam_button_, Action::automatic_seam, 8U);
        bind(export_button_, Action::export_result, 9U);
        bind(cancel_button_, Action::cancel, 10U);
        bind(screen_capture_button_, Action::capture_screen, 11U);

        page_->end();
        parent_tabs_->end();
        update_capture_list();
        update_controls();
    }

    void set_status(std::string_view text) {
        const std::string copy(text);
        status_->copy_label(copy.c_str());
    }

    void update_output_label() {
        const auto label = std::string(export_format_name(selected_format()));
        if (output_path_) {
            output_button_->copy_label((label + " output selected").c_str());
        } else {
            output_button_->copy_label(("Choose " + label + " output…").c_str());
        }
    }

    [[nodiscard]] ExportFormat selected_format() const {
        switch (format_choice_->value()) {
        case 1: return ExportFormat::bmp;
        case 2: return ExportFormat::pdf;
        default: return ExportFormat::png;
        }
    }

    void update_capture_list() {
        result_rows_visible_ = false;
        capture_browser_->clear();
        for (std::size_t index = 0U; index < capture_inputs_.size(); ++index) {
            const auto label = "Capture " + std::to_string(index + 1U) +
                               (capture_inputs_[index].screen_capture ? " — screen capture (memory)" : " — local image");
            capture_browser_->add(label.c_str());
        }
        if (!capture_inputs_.empty()) capture_browser_->value(std::min(capture_browser_->value(),
            static_cast<int>(capture_inputs_.size())));
        update_controls();
    }

    [[nodiscard]] int selected_capture() const {
        const int selected = capture_browser_->value();
        if (selected < 1) return -1;
        if (result_rows_visible_) {
            if ((selected % 2) == 0) return -1;
            const auto index = static_cast<std::size_t>(selected / 2);
            if (index >= capture_inputs_.size()) return -1;
            return static_cast<int>(index);
        }
        if (static_cast<std::size_t>(selected) > capture_inputs_.size()) return -1;
        return selected - 1;
    }

    void update_controls() {
        const bool has_selection = selected_capture() >= 0;
        const bool has_captures = !capture_inputs_.empty();
        const bool has_reviewable_alignment = reviewable_alignment();
        if (busy_) {
            add_button_->deactivate(); screen_capture_button_->deactivate(); move_up_button_->deactivate(); move_down_button_->deactivate();
            remove_button_->deactivate(); clear_button_->deactivate(); output_button_->deactivate();
            rerender_button_->deactivate(); export_button_->deactivate(); format_choice_->deactivate(); capture_browser_->deactivate();
            minimum_overlap_input_->deactivate(); maximum_overlap_input_->deactivate();
            minimum_confidence_input_->deactivate(); pdf_overlap_input_->deactivate(); cancel_button_->activate();
            seam_input_->deactivate(); apply_seam_button_->deactivate(); automatic_seam_button_->deactivate();
            return;
        }
        add_button_->activate();
        if (capture_inputs_.size() < kMaximumFrames) screen_capture_button_->activate();
        else screen_capture_button_->deactivate();
        screen_capture_button_->copy_label(capture_session_active_ ? "Capture next…" : "Capture screen…");
        if (has_selection) remove_button_->activate(); else remove_button_->deactivate();
        if (has_selection && selected_capture() > 0) move_up_button_->activate(); else move_up_button_->deactivate();
        if (has_selection && static_cast<std::size_t>(selected_capture() + 1) < capture_inputs_.size()) move_down_button_->activate();
        else move_down_button_->deactivate();
        if (has_captures) clear_button_->activate(); else clear_button_->deactivate();
        output_button_->activate();
        format_choice_->activate();
        capture_browser_->activate();
        minimum_overlap_input_->activate(); maximum_overlap_input_->activate();
        minimum_confidence_input_->activate();
        if (selected_format() == ExportFormat::pdf) pdf_overlap_input_->activate();
        else pdf_overlap_input_->deactivate();
        cancel_button_->deactivate();
        export_button_->copy_label(has_reviewable_alignment ? "Export reviewed" : "Align & preview");
        if (has_reviewable_alignment && output_path_) export_button_->activate();
        else if (!has_reviewable_alignment && capture_inputs_.size() >= 2U) export_button_->activate();
        else export_button_->deactivate();
        if (has_reviewable_alignment) rerender_button_->activate(); else rerender_button_->deactivate();
        update_seam_editor();
    }

    [[nodiscard]] bool reviewable_alignment() const {
        return alignment_ready_ && last_report_.has_value() && !last_report_->requires_review &&
               decoded_frames_ != nullptr && !decoded_frames_->empty();
    }

    [[nodiscard]] std::optional<std::size_t> selected_alignment_index() const {
        const int selected = capture_browser_->value();
        if (!last_report_ || !result_rows_visible_ || selected < 2 || (selected % 2) != 0) return std::nullopt;
        const auto index = static_cast<std::size_t>(selected / 2 - 1);
        if (index >= last_report_->alignments.size() || index >= reviewed_seam_rows_.size()) return std::nullopt;
        return index;
    }

    [[nodiscard]] bool preview_matches_reviewed_seams() const {
        return preview_available_ && reviewable_alignment() && rendered_seam_rows_ == reviewed_seam_rows_;
    }

    void update_seam_editor() {
        const auto selected = selected_alignment_index();
        if (!selected || !reviewable_alignment()) {
            seam_input_->deactivate();
            apply_seam_button_->deactivate();
            automatic_seam_button_->deactivate();
            seam_range_label_->copy_label("Select an accepted join");
            return;
        }
        const auto& join = last_report_->alignments[*selected];
        if (join.collapsed_as_duplicate) {
            seam_input_->value("0");
            seam_input_->deactivate(); apply_seam_button_->deactivate(); automatic_seam_button_->deactivate();
            seam_range_label_->copy_label("Exact duplicate collapsed; seam fixed at 0");
            return;
        }
        if (join.requires_review || join.overlap_height == 0U) {
            seam_input_->deactivate(); apply_seam_button_->deactivate(); automatic_seam_button_->deactivate();
            seam_range_label_->copy_label("This join is not accepted for seam editing");
            return;
        }
        seam_input_->value(std::to_string(reviewed_seam_rows_[*selected]).c_str());
        seam_range_label_->copy_label(("Valid row: 0–" + std::to_string(join.overlap_height) + " px").c_str());
        seam_input_->activate(); apply_seam_button_->activate(); automatic_seam_button_->activate();
    }

    void invalidate_alignment(std::string_view status) {
        last_report_.reset(); decoded_frames_.reset(); alignment_ready_ = false; reviewed_seam_rows_.clear();
        rendered_seam_rows_.clear(); manual_seam_overrides_.clear();
        last_summary_.clear(); clear_preview();
        update_capture_list();
        set_status(status);
    }

    static void alignment_setting_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_ || !self->last_report_) return;
        self->invalidate_alignment("Alignment options changed. Align and preview again before editing seams or exporting.");
    }

    [[nodiscard]] std::optional<std::uint32_t> entered_seam_row() const {
        const char* raw = seam_input_->value();
        if (raw == nullptr || raw[0] == '\0') return std::nullopt;
        const std::string_view text(raw);
        std::uint32_t value{};
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return std::nullopt;
        return value;
    }

    void apply_selected_seam(bool automatic) {
        if (!reviewable_alignment()) return;
        const auto selected = selected_alignment_index();
        if (!selected) { set_status("Select a join row before changing its seam."); return; }
        const auto& join = last_report_->alignments[*selected];
        if (join.collapsed_as_duplicate || join.requires_review) {
            set_status(join.collapsed_as_duplicate
                ? "This exact duplicate frame is collapsed and has no editable seam."
                : "This uncertain join remains blocked by the alignment confidence gate.");
            return;
        }
        std::uint32_t row = join.seam_row_in_current_frame;
        if (!automatic) {
            const auto entered = entered_seam_row();
            if (!entered || *entered > join.overlap_height) {
                set_status("Enter a whole-pixel row from 0 through " + std::to_string(join.overlap_height) + ".");
                return;
            }
            row = *entered;
        }
        reviewed_seam_rows_[*selected] = row;
        manual_seam_overrides_[*selected] = !automatic && row != join.seam_row_in_current_frame;
        show_selected_alignment();
        update_seam_editor();
        if (preview_matches_reviewed_seams()) {
            set_status("The selected row matches the current preview; no rerender is needed.");
        } else {
            set_status(automatic
                ? "Automatic row restored. Re-render the preview or export to apply the reviewed rows."
                : "Seam row updated. Re-render the preview to review the visible join; export also rerenders these rows.");
        }
    }

    void clear_preview() {
        if (preview_box_ != nullptr) preview_box_->image(nullptr);
        preview_image_.reset();
        preview_pixels_.clear();
        preview_pixels_.shrink_to_fit();
        preview_available_ = false;
    }

    void render_preview(const Completion& completion) {
        clear_preview();
        if (completion.preview_rgb.empty() || completion.preview_width == 0U || completion.preview_height == 0U) {
            preview_box_->copy_label("No stitched preview is available. Review the join findings and status.");
            return;
        }
        preview_pixels_ = completion.preview_rgb;
        preview_image_ = std::make_unique<Fl_RGB_Image>(preview_pixels_.data(),
            static_cast<int>(completion.preview_width), static_cast<int>(completion.preview_height), 3);
        if (preview_image_->fail()) {
            clear_preview();
            preview_box_->copy_label("FLTK could not prepare the in-memory preview. Rerender or export again to retry.");
            return;
        }
        preview_image_->scale(preview_box_->w() - 16, preview_box_->h() - 16, 1, 1);
        preview_box_->label(nullptr);
        preview_box_->image(preview_image_.get());
        preview_box_->redraw();
        preview_available_ = true;
    }

    void show_selected_alignment() {
        const auto selected = selected_alignment_index();
        if (!selected || !last_report_) {
            details_->value(last_summary_.c_str());
            return;
        }
        const auto& item = last_report_->alignments[*selected];
        std::ostringstream detail;
        detail << "Join " << item.previous_frame_index + 1U << " → " << item.frame_index + 1U << "\n\n"
               << "Horizontal shift: " << item.horizontal_shift << " px\n"
               << "Vertical advance: " << item.vertical_advance << " px\n"
               << "Overlap: " << item.overlap_height << " px\n"
               << "Detected seam row in current capture: " << item.seam_row_in_current_frame << " px\n"
               << "Reviewed seam row: " << (item.collapsed_as_duplicate ? 0U : reviewed_seam_rows_[*selected]) << " px\n"
               << "Valid seam range: " << (item.collapsed_as_duplicate ? 0U : 0U) << "–"
               << (item.collapsed_as_duplicate ? 0U : item.overlap_height) << " px\n"
               << "Match confidence: " << format_double(item.alignment_confidence, 3) << " / 1\n"
               << "Mean luminance error: " << format_double(item.mean_absolute_luminance_error, 2) << " / 255\n"
               << "Duplicate-section flag: " << (item.duplicate_section ? "yes" : "no") << "\n"
               << "Exact duplicate collapsed: " << (item.collapsed_as_duplicate ? "yes; later frame omitted" : "no") << "\n"
               << "Review required: " << (item.requires_review ? "yes" : "no") << "\n";
        if (item.duplicate_of_frame) detail << "Similar to capture: " << *item.duplicate_of_frame + 1U << "\n";
        if (!item.collapsed_as_duplicate) {
            detail << "Seam mode: " << (manual_seam_overrides_[*selected] ? "manually adjusted" : "automatic") << "\n";
        }
        detail << "Preview status: " << (preview_matches_reviewed_seams() ? "shows current reviewed rows" : "stale; rerender to show current rows") << "\n\n"
               << "A seam row chooses where the current capture begins contributing pixels. It does not recognize text, UI controls, or semantic scene continuity.";
        const auto text = detail.str();
        details_->value(text.c_str());
    }

    void handle(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::add_captures: add_captures(); break;
        case Action::capture_screen: start_screen_capture(); break;
        case Action::move_up: move_capture(-1); break;
        case Action::move_down: move_capture(1); break;
        case Action::remove_capture: remove_capture(); break;
        case Action::clear_captures:
            capture_inputs_.clear(); screen_capture_provider_.reset(); capture_session_active_ = false;
            screen_capture_frame_index_ = 0U;
            last_report_.reset(); output_path_.reset(); decoded_frames_.reset(); alignment_ready_ = false;
            reviewed_seam_rows_.clear(); rendered_seam_rows_.clear(); manual_seam_overrides_.clear(); clear_preview();
            last_summary_.clear();
            update_capture_list(); update_output_label(); set_status("Capture sequence cleared. No source files were changed.");
            break;
        case Action::choose_output: choose_output(); break;
        case Action::rerender_preview: start_reviewed_operation(false); break;
        case Action::apply_seam: apply_selected_seam(false); break;
        case Action::automatic_seam: apply_selected_seam(true); break;
        case Action::export_result: start_export(); break;
        case Action::cancel:
            if (busy_) { cancellation_.request_stop(); set_status("Cancellation requested. The active local operation is stopping safely."); }
            break;
        }
    }

    void add_captures() {
        std::string error;
        auto selected = select_capture_files(kMaximumFrames - capture_inputs_.size(), error);
        if (!error.empty()) { set_status(error); return; }
        if (!selected || selected->empty()) return;
        std::size_t added = 0U;
        for (auto& path : *selected) {
            const bool duplicate = std::any_of(capture_inputs_.begin(), capture_inputs_.end(), [&](const auto& entry) {
                return !entry.screen_capture && entry.path == path;
            });
            if (!duplicate && capture_inputs_.size() < kMaximumFrames) {
                capture_inputs_.push_back({std::move(path), nullptr, false});
                ++added;
            }
        }
        last_report_.reset(); decoded_frames_.reset(); alignment_ready_ = false; reviewed_seam_rows_.clear();
        rendered_seam_rows_.clear(); manual_seam_overrides_.clear();
        last_summary_.clear(); clear_preview();
        const bool ended_full_capture_session = capture_inputs_.size() >= kMaximumFrames && capture_session_active_;
        if (ended_full_capture_session) {
            screen_capture_provider_.reset();
            capture_session_active_ = false;
            screen_capture_frame_index_ = 0U;
        }
        update_capture_list();
        set_status(ended_full_capture_session
            ? "Added " + std::to_string(added) + " local capture(s). The sequence reached 32 frames, so the screen capture session ended."
            : "Added " + std::to_string(added) + " local capture(s). Use Move up/down to correct order before stitching.");
    }

    [[nodiscard]] std::optional<std::vector<std::filesystem::path>> select_capture_files(
        std::size_t maximum_remaining, std::string& error) const {
        std::optional<std::vector<std::filesystem::path>> selected;
        try {
            selected = callbacks_.choose_capture_files
                ? callbacks_.choose_capture_files(maximum_remaining, error)
                : choose_capture_files(maximum_remaining, error);
        } catch (const std::bad_alloc&) {
            error = "The screenshot selection could not fit in memory.";
            return std::nullopt;
        } catch (const std::exception&) {
            error = "The local screenshot picker stopped unexpectedly.";
            return std::nullopt;
        } catch (...) {
            error = "The local screenshot picker stopped unexpectedly.";
            return std::nullopt;
        }
        if (!error.empty() || !selected) return selected;
        if (selected->size() > maximum_remaining) {
            error = "The selection exceeds the 32-capture limit.";
            return std::nullopt;
        }
        for (const auto& path : *selected) {
            try {
                if (path.empty() || path.filename().empty() || path.u8string().size() > kMaximumPathBytes) {
                    error = "A selected screenshot path is invalid or exceeds the supported 16 KiB path limit.";
                    return std::nullopt;
                }
            } catch (const std::exception&) {
                error = "A selected screenshot path could not be represented as UTF-8.";
                return std::nullopt;
            }
        }
        return selected;
    }

    [[nodiscard]] std::optional<std::filesystem::path> select_output_path(
        ExportFormat format, std::string& error) const {
        std::optional<std::filesystem::path> selected;
        try {
            selected = callbacks_.choose_output_path
                ? callbacks_.choose_output_path(export_format_extension(format), error)
                : choose_output_path(format, error);
        } catch (const std::bad_alloc&) {
            error = "The output path could not fit in memory.";
            return std::nullopt;
        } catch (const std::exception&) {
            error = "The local output picker stopped unexpectedly.";
            return std::nullopt;
        } catch (...) {
            error = "The local output picker stopped unexpectedly.";
            return std::nullopt;
        }
        if (!error.empty() || !selected) return selected;
        try {
            if (selected->empty() || selected->filename().empty() || selected->parent_path().empty() ||
                selected->u8string().size() > kMaximumPathBytes) {
                error = "Choose a complete output filename in an existing local folder using a path within the 16 KiB limit.";
                return std::nullopt;
            }
            auto extension = selected->extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
                return static_cast<char>(std::tolower(value));
            });
            const auto expected = export_format_extension(format);
            if (extension.empty()) *selected += std::string(expected);
            else if (extension != expected) {
                error = "The output filename must use the " + std::string(expected) + " extension.";
                return std::nullopt;
            }
        } catch (const std::exception&) {
            error = "The output path could not be represented as UTF-8.";
            return std::nullopt;
        }
        return selected;
    }

    void start_screen_capture() {
        if (busy_) return;
        if (capture_inputs_.size() >= kMaximumFrames) {
            set_status("The 32-frame limit is full. Remove a frame before capturing another.");
            return;
        }
        if (!screen_capture_provider_) {
            try {
                screen_capture_provider_ = callbacks_.make_capture_provider
                    ? callbacks_.make_capture_provider()
                    : nudglet::platform::make_native_scroll_capture_frame_provider(capture_interaction_);
            } catch (const std::bad_alloc&) {
                set_status("The native capture session could not be allocated. Existing sequence entries were preserved.");
                return;
            } catch (const std::exception&) {
                set_status("The native capture session could not be started. Existing sequence entries were preserved.");
                return;
            } catch (...) {
                set_status("The native capture session could not be started. Existing sequence entries were preserved.");
                return;
            }
            if (!screen_capture_provider_) {
                set_status("Native screen capture is unavailable on this platform. Import a screenshot captured with the operating system.");
                return;
            }
            screen_capture_frame_index_ = 0U;
            capture_session_active_ = true;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        completion_.reset();
        set_busy(true);
        set_status("Choose a display action. The OS capture starts only after you explicitly select Capture.");
        const auto token = cancellation_.get_token();
        const auto frame_index = screen_capture_frame_index_;
        worker_ = std::jthread([this, token, frame_index](std::stop_token) {
            Completion completion;
            completion.screen_capture_request = true;
            try {
                auto result = screen_capture_provider_->capture_next_frame(frame_index, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.error = *error;
                } else {
                    auto maybe_frame = std::get<std::optional<scroll::OwnedScrollCaptureFrame>>(std::move(result));
                    if (!maybe_frame) {
                        completion.capture_session_finished = true;
                    } else {
                        auto rgb_result = nudglet::platform::convert_screen_capture_frame_to_rgb24(*maybe_frame, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&rgb_result)) {
                            completion.error = *error;
                        } else {
                            auto rgb = std::get<scroll::OwnedScrollCaptureFrame>(std::move(rgb_result));
                            scroll::DecodedRasterImage frame;
                            frame.width = rgb.width;
                            frame.height = rgb.height;
                            frame.row_stride = rgb.row_stride;
                            frame.rgb24 = std::move(rgb.pixels);
                            completion.captured_frame = std::make_shared<scroll::DecodedRasterImage>(std::move(frame));
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The bounded screen frame could not fit in memory. Reduce display resolution before capturing."};
            } catch (const std::exception&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The guided screen capture stopped after an internal error. Existing sequence frames were preserved."};
            } catch (...) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The guided screen capture stopped unexpectedly. Existing sequence frames were preserved."};
            }
            std::lock_guard lock(result_mutex_);
            completion_ = std::move(completion);
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void move_capture(int delta) {
        const int selected = selected_capture();
        const int target = selected + delta;
        if (selected < 0 || target < 0 || static_cast<std::size_t>(target) >= capture_inputs_.size()) return;
        std::swap(capture_inputs_[static_cast<std::size_t>(selected)], capture_inputs_[static_cast<std::size_t>(target)]);
        last_report_.reset(); decoded_frames_.reset(); alignment_ready_ = false; reviewed_seam_rows_.clear();
        rendered_seam_rows_.clear(); manual_seam_overrides_.clear();
        last_summary_.clear(); clear_preview(); update_capture_list();
        capture_browser_->value(target + 1);
        update_controls();
        set_status("Capture order updated. Stitch again to recompute every join.");
    }

    void remove_capture() {
        const int selected = selected_capture();
        if (selected < 0) return;
        capture_inputs_.erase(capture_inputs_.begin() + selected);
        last_report_.reset(); decoded_frames_.reset(); alignment_ready_ = false; reviewed_seam_rows_.clear();
        rendered_seam_rows_.clear(); manual_seam_overrides_.clear();
        last_summary_.clear(); clear_preview(); update_capture_list();
        set_status("Capture removed from this sequence. The source file was not changed.");
    }

    void choose_output() {
        std::string error;
        const auto format = selected_format();
        auto path = select_output_path(format, error);
        if (!error.empty()) { set_status(error); return; }
        if (!path) return;
        std::string directory_error;
        if (!ordinary_local_directory(path->parent_path(), directory_error)) {
            set_status(directory_error);
            return;
        }
        output_path_ = std::move(*path);
        update_output_label(); update_controls();
        set_status("A new output path is selected. Existing files will never be overwritten; the full path stays hidden in this panel.");
    }

    [[nodiscard]] std::optional<Request> capture_request(std::string& error, bool require_output) const {
        if (capture_inputs_.size() < 2U) {
            error = "Add at least two viewport screenshots in top-to-bottom order.";
            return std::nullopt;
        }
        if (capture_inputs_.size() > kMaximumFrames) {
            error = "The sequence exceeds the 32-capture limit.";
            return std::nullopt;
        }
        if (require_output && !output_path_) {
            error = "Choose an explicit local output path first.";
            return std::nullopt;
        }
        Request request;
        request.captures = capture_inputs_;
        for (const auto& input : request.captures) {
            if ((input.screen_capture && (!input.path.empty() || input.memory_frame == nullptr)) ||
                (!input.screen_capture && (input.path.empty() || input.memory_frame != nullptr))) {
                error = "A capture entry no longer has a valid local file or retained screen frame.";
                return std::nullopt;
            }
        }
        if (output_path_) request.output_path = *output_path_;
        request.format = selected_format();
        double minimum_overlap{};
        double maximum_overlap{};
        double minimum_confidence{};
        double pdf_overlap{};
        if (!parse_finite_double(minimum_overlap_input_->value(), minimum_overlap) ||
            !parse_finite_double(maximum_overlap_input_->value(), maximum_overlap) ||
            !parse_finite_double(minimum_confidence_input_->value(), minimum_confidence) ||
            minimum_overlap < 0.05 || maximum_overlap > 0.95 || minimum_overlap >= maximum_overlap ||
            minimum_confidence < 0.0 || minimum_confidence > 1.0) {
            error = "Overlap bounds must be ordered within 0.05–0.95 and minimum confidence must be 0–1.";
            return std::nullopt;
        }
        if (request.format == ExportFormat::pdf &&
            (!parse_finite_double(pdf_overlap_input_->value(), pdf_overlap) ||
             pdf_overlap < 0.0 || pdf_overlap > 500.0)) {
            error = "PDF page overlap must be a finite value from 0 to 500 points.";
            return std::nullopt;
        }
        request.stitch_options.maximum_frames = request.captures.size();
        request.stitch_options.minimum_overlap_ratio = minimum_overlap;
        request.stitch_options.maximum_overlap_ratio = maximum_overlap;
        request.stitch_options.minimum_alignment_confidence = minimum_confidence;
        request.stitch_options.maximum_output_bytes = scroll::kScrollStitcherMaximumOutputBytes;
        request.pdf_options.overlap_points = pdf_overlap;
        if (require_output) {
            auto extension = request.output_path.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
                return static_cast<char>(std::tolower(value));
            });
            if (extension != export_format_extension(request.format)) {
                error = "The chosen output path must end in " + std::string(export_format_extension(request.format)) + ".";
                return std::nullopt;
            }
        }
        return request;
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy_) {
            progress_->value(0.0F);
            add_button_->deactivate(); move_up_button_->deactivate(); move_down_button_->deactivate();
            remove_button_->deactivate(); clear_button_->deactivate(); output_button_->deactivate();
            rerender_button_->deactivate(); export_button_->deactivate(); format_choice_->deactivate(); capture_browser_->deactivate();
            minimum_overlap_input_->deactivate(); maximum_overlap_input_->deactivate();
            minimum_confidence_input_->deactivate(); pdf_overlap_input_->deactivate(); cancel_button_->activate();
            seam_input_->deactivate(); apply_seam_button_->deactivate(); automatic_seam_button_->deactivate();
        } else {
            update_controls();
        }
    }

    void start_export() {
        if (busy_) return;
        if (reviewable_alignment()) {
            start_reviewed_operation(true);
            return;
        }
        start_alignment();
    }

    void start_alignment() {
        std::string error;
        auto request = capture_request(error, false);
        if (!request) { set_status(error); return; }
        request->alignment_only = true;
        last_report_.reset(); decoded_frames_.reset(); alignment_ready_ = false;
        reviewed_seam_rows_.clear(); rendered_seam_rows_.clear(); manual_seam_overrides_.clear();
        update_capture_list();
        run_operation(std::move(*request), "Reading bounded local screenshots and aligning their overlaps for review…");
    }

    void start_reviewed_operation(bool save_output) {
        if (busy_) return;
        if (!reviewable_alignment() || !last_report_) {
            set_status("Align captures successfully before editing seams or rendering a reviewed preview.");
            return;
        }
        std::string error;
        auto request = capture_request(error, save_output);
        if (!request) { set_status(error); return; }
        if (save_output) {
            std::string directory_error;
            if (!ordinary_local_directory(request->output_path.parent_path(), directory_error)) {
                set_status(directory_error); return;
            }
            std::error_code fs_error;
            const auto existing_status = std::filesystem::symlink_status(request->output_path, fs_error);
            if (!fs_error && std::filesystem::exists(existing_status)) {
                set_status("The selected output already exists. Choose a new name; existing files are never overwritten.");
                return;
            }
        }
        request->retained_frames = decoded_frames_;
        request->preview_only = !save_output;
        request->seam_rows = reviewed_seam_rows_;
        scroll::ScrollCaptureStitchReport alignment;
        alignment.input_frame_count = last_report_->input_frame_count;
        alignment.rendered_frame_count = last_report_->rendered_frame_count;
        alignment.capture_frame_limit_reached = last_report_->capture_frame_limit_reached;
        alignment.requires_review = last_report_->requires_review;
        alignment.alignments = last_report_->alignments;
        request->alignment = std::move(alignment);
        run_operation(std::move(*request), save_output
            ? "Re-rendering with the reviewed seam rows, encoding, and saving a new verified output…"
            : "Re-rendering the preview with the currently reviewed seam rows…");
    }

    void run_operation(Request request, std::string_view operation_status) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        completion_.reset();
        last_summary_.clear();
        clear_preview();
        set_busy(true);
        set_status(operation_status);
        progress_value_.store(0.0F, std::memory_order_relaxed);
        const auto token = cancellation_.get_token();
        worker_ = std::jthread([this, request = std::move(request), token](std::stop_token thread_stop) mutable {
            Completion completion;
            completion.alignment_only = request.alignment_only;
            completion.preview_only = request.preview_only;
            completion.output_path = request.output_path;
            completion.format = request.format;
            const auto cancelled = [&]() { return token.stop_requested() || thread_stop.stop_requested(); };
            const auto save_encoded = [&](auto encoded) {
                if (const auto* encode_error = std::get_if<nudglet::OperationError>(&encoded)) {
                    completion.error = *encode_error;
                    return;
                }
                if (cancelled()) {
                    completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                        std::string(export_format_name(request.format)) + " export was cancelled before writing. No output file was created."};
                    return;
                }
                auto bytes = std::get<std::vector<std::uint8_t>>(std::move(encoded));
                progress_value_.store(0.85F, std::memory_order_relaxed);
                auto write_result = write_new_file_verified(request.output_path, bytes, token);
                if (const auto* write_error = std::get_if<nudglet::OperationError>(&write_result)) {
                    completion.error = *write_error;
                } else {
                    completion.saved = true;
                    completion.output_bytes = std::get<std::size_t>(write_result);
                }
            };
            try {
                std::vector<scroll::DecodedRasterImage> decoded;
                const std::vector<scroll::DecodedRasterImage>* frames = nullptr;
                if (request.alignment_only) {
                    decoded.reserve(request.captures.size());
                    std::uint64_t total_input_bytes = 0U;
                    std::size_t total_pixels = 0U;
                    for (std::size_t index = 0U; index < request.captures.size(); ++index) {
                        if (cancelled()) {
                            completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                "Screenshot loading was cancelled. No output file was created."};
                            break;
                        }
                        scroll::DecodedRasterImage frame;
                        const auto& input = request.captures[index];
                        if (input.screen_capture) {
                            if (input.memory_frame == nullptr || !input.path.empty()) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "An in-memory screen capture is missing or has an unexpected file path."};
                                break;
                            }
                            frame = *input.memory_frame;
                            if (frame.width == 0U || frame.height == 0U ||
                                frame.width > scroll::kScrollStitcherMaximumFrameDimension ||
                                frame.height > scroll::kScrollStitcherMaximumFrameDimension ||
                                static_cast<std::uint64_t>(frame.width) * frame.height > scroll::kScrollStitcherMaximumFramePixels ||
                                frame.width > std::numeric_limits<std::size_t>::max() / 3U) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "The retained screen capture exceeds the bounded RGB frame limits."};
                                break;
                            }
                            const auto expected_stride = static_cast<std::size_t>(frame.width) * 3U;
                            if (frame.row_stride != expected_stride ||
                                frame.height > std::numeric_limits<std::size_t>::max() / expected_stride ||
                                frame.rgb24.size() != expected_stride * static_cast<std::size_t>(frame.height) ||
                                !frame.alpha8.empty()) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "The retained screen capture has an invalid RGB24 memory layout."};
                                break;
                            }
                            if (frame.rgb24.size() > scroll::kScrollStitcherMaximumInputBytes - total_input_bytes) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "Combined screenshot files and in-memory captures exceed the 512 MiB input limit."};
                                break;
                            }
                            total_input_bytes += frame.rgb24.size();
                        } else {
                            if (input.memory_frame != nullptr || input.path.empty()) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "A local screenshot entry has an invalid source representation."};
                                break;
                            }
                            std::string file_error;
                            if (!ordinary_local_file(input.path, scroll::kRasterImageDecoderMaximumInputBytes, file_error)) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                                           std::move(file_error)};
                                break;
                            }
                            std::error_code fs_error;
                            const auto input_size = std::filesystem::file_size(input.path, fs_error);
                            if (fs_error || input_size > scroll::kScrollStitcherMaximumInputBytes - total_input_bytes) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                    "Combined compressed screenshots and in-memory captures exceed the 512 MiB input limit."};
                                break;
                            }
                            total_input_bytes += input_size;
                            scroll::RasterImageDecodeOptions decode_options;
                            decode_options.maximum_input_bytes = scroll::kRasterImageDecoderMaximumInputBytes;
                            decode_options.maximum_pixels = scroll::kScrollStitcherMaximumFramePixels;
                            decode_options.maximum_dimension = scroll::kScrollStitcherMaximumFrameDimension;
                            decode_options.maximum_output_bytes = scroll::kRasterImageDecoderMaximumOutputBytes;
                            decode_options.preserve_alpha = false;
                            auto decoded_result = scroll::decode_raster_image_file(input.path, decode_options, token);
                            if (const auto* decode_error = std::get_if<nudglet::OperationError>(&decoded_result)) {
                                completion.error = *decode_error;
                                break;
                            }
                            frame = std::get<scroll::DecodedRasterImage>(std::move(decoded_result));
                        }
                        const auto frame_pixels = static_cast<std::size_t>(frame.width) * frame.height;
                        if (frame_pixels > kMaximumTotalDecodedPixels - total_pixels) {
                            completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                "Combined decoded screenshots exceed the workspace's 32-megapixel working-memory limit."};
                            break;
                        }
                        total_pixels += frame_pixels;
                        if (frame.width > std::numeric_limits<std::size_t>::max() / 3U ||
                            frame.row_stride != static_cast<std::size_t>(frame.width) * 3U ||
                            frame.rgb24.size() != frame.row_stride * static_cast<std::size_t>(frame.height)) {
                            completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                "A screenshot decoder returned an invalid RGB24 frame layout."};
                            break;
                        }
                        if (!decoded.empty() && (frame.width != decoded.front().width || frame.height != decoded.front().height)) {
                            completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                "All viewport screenshots must have the same pixel dimensions. Capture the same window region each time."};
                            break;
                        }
                        decoded.push_back(std::move(frame));
                        progress_value_.store(0.05F + 0.12F * static_cast<float>(index + 1U) /
                            static_cast<float>(request.captures.size()), std::memory_order_relaxed);
                    }
                    if (!completion.error && !cancelled()) frames = &decoded;
                } else if (request.retained_frames && request.alignment) {
                    frames = request.retained_frames.get();
                } else {
                    completion.error = nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                        "The decoded captures or accepted alignment are no longer available. Align the screenshots again."};
                }

                if (!completion.error && !cancelled() && frames != nullptr) {
                    std::vector<scroll::ScrollCaptureFrameView> views;
                    views.reserve(frames->size());
                    for (const auto& frame : *frames) {
                        views.push_back({std::span<const std::uint8_t>(frame.rgb24.data(), frame.rgb24.size()),
                            frame.width, frame.height, frame.row_stride, scroll::ScrollCapturePixelFormat::rgb24});
                    }
                    progress_value_.store(request.alignment_only ? 0.22F : 0.12F, std::memory_order_relaxed);
                    std::optional<scroll::ScrollCaptureStitchReport> report;
                    if (request.alignment_only) {
                        auto stitched = scroll::stitch_scroll_capture_frames(views, request.stitch_options, token);
                        if (const auto* stitch_error = std::get_if<nudglet::OperationError>(&stitched)) {
                            completion.error = *stitch_error;
                        } else {
                            report = std::get<scroll::ScrollCaptureStitchReport>(std::move(stitched));
                        }
                    } else {
                        auto rerendered = scroll::rerender_scroll_capture_with_seams(views, *request.alignment,
                            request.seam_rows, request.stitch_options.maximum_output_bytes, token);
                        if (const auto* render_error = std::get_if<nudglet::OperationError>(&rerendered)) {
                            completion.error = *render_error;
                        } else {
                            report = std::move(*request.alignment);
                            report->image = std::get<scroll::StitchedScrollImage>(std::move(rerendered));
                        }
                    }
                    if (report) {
                        completion.summary = alignment_summary(*report);
                        progress_value_.store(0.62F, std::memory_order_relaxed);
                        if (report->image && !cancelled()) {
                            completion.preview_rgb = make_preview_rgb(*report->image,
                                completion.preview_width, completion.preview_height, token);
                            if (cancelled()) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                    "The preview operation was cancelled. No output file was created."};
                            } else if (completion.preview_rgb.empty()) {
                                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                    "A bounded preview could not be prepared from the rendered image."};
                            } else if (request.alignment_only) {
                                completion.rendered_seam_rows.reserve(report->alignments.size());
                                for (const auto& join : report->alignments) {
                                    completion.rendered_seam_rows.push_back(join.collapsed_as_duplicate
                                        ? 0U : join.seam_row_in_current_frame);
                                }
                                completion.decoded_frames = std::make_shared<std::vector<scroll::DecodedRasterImage>>(
                                    std::move(decoded));
                            } else {
                                completion.rendered_seam_rows = request.seam_rows;
                            }

                            if (!request.alignment_only && !request.preview_only && !completion.error) {
                                if (request.format == ExportFormat::pdf) {
                                    auto plan_result = scroll::make_scroll_pdf_export_plan(*report->image,
                                        request.pdf_options, token);
                                    if (const auto* plan_error = std::get_if<nudglet::OperationError>(&plan_result)) {
                                        completion.error = *plan_error;
                                    } else {
                                        auto plan = std::get<scroll::PdfRasterExportPlan>(std::move(plan_result));
                                        completion.pdf_plan = plan;
                                        auto encoded = encode_raster_pdf(*report->image, plan, kMaximumPdfBytes, token);
                                        save_encoded(std::move(encoded));
                                    }
                                } else if (request.format == ExportFormat::bmp) {
                                    auto encoded = encode_long_bmp(*report->image,
                                        scroll::kScrollStitcherMaximumOutputBytes, token);
                                    save_encoded(std::move(encoded));
                                } else {
                                    scroll::RgbaRasterView raster{report->image->width, report->image->height,
                                        report->image->row_stride,
                                        std::span<const std::uint8_t>(report->image->rgba_pixels.data(), report->image->rgba_pixels.size())};
                                    auto encoded = scroll::encode_raster_png(raster,
                                        scroll::kRasterImageEncoderMaximumOutputBytes, token);
                                    save_encoded(std::move(encoded));
                                }
                            }
                        } else if (report->image && cancelled()) {
                            completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                "Stitching was cancelled before export. No output file was created."};
                        }
                        report->image.reset();
                        completion.report = std::move(report);
                    }
                } else if (!completion.error) {
                    completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                        "Screenshot processing was cancelled. No output file was created."};
                }
            } catch (const std::bad_alloc&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The bounded operation could not allocate its image buffers. Reduce the number or dimensions of captures."};
            } catch (const std::filesystem::filesystem_error&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                    "A local screenshot or output folder could not be accessed."};
            } catch (const std::exception&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The scrolling capture operation stopped after an internal error."};
            } catch (...) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The scrolling capture operation stopped after an unknown error."};
            }
            if (completion.saved) progress_value_.store(1.0F, std::memory_order_relaxed);
            std::lock_guard lock(result_mutex_);
            completion_ = std::move(completion);
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }
    void poll_worker() {
        progress_->value(progress_value_.load(std::memory_order_relaxed));
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        progress_->value(completed->saved ? 1.0F : progress_value_.load(std::memory_order_relaxed));
        if (completed->screen_capture_request) {
            if (completed->captured_frame) {
                if (capture_inputs_.size() >= kMaximumFrames) {
                    screen_capture_provider_.reset();
                    capture_session_active_ = false;
                    screen_capture_frame_index_ = 0U;
                    set_status("The sequence reached its 32-frame limit before the new screen frame could be added.");
                    update_controls();
                    return;
                }
                capture_inputs_.push_back({{}, std::move(completed->captured_frame), true});
                ++screen_capture_frame_index_;
                invalidate_alignment("The new screen frame was added to the ordered sequence. Review, reorder, or remove it, then capture again or finish the session.");
                capture_browser_->value(static_cast<int>(capture_inputs_.size()));
                if (screen_capture_frame_index_ >= kMaximumFrames) {
                    screen_capture_provider_.reset();
                    capture_session_active_ = false;
                    screen_capture_frame_index_ = 0U;
                    set_status("Captured the 32nd frame. The session reached its limit; review and reorder the complete sequence.");
                }
                update_controls();
                return;
            }
            if (completed->capture_session_finished) {
                screen_capture_provider_.reset();
                capture_session_active_ = false;
                screen_capture_frame_index_ = 0U;
                update_controls();
                set_status("Screen capture session finished. Captured frames remain in the sequence for review and reordering.");
                return;
            }
            if (completed->error) {
                screen_capture_provider_.reset();
                capture_session_active_ = false;
                screen_capture_frame_index_ = 0U;
                update_controls();
                auto message = completed->error->message;
                if (completed->error->code == nudglet::OperationErrorCode::cancelled) {
                    message += " Previously captured frames remain in the sequence.";
                }
                set_status(message);
                return;
            }
            screen_capture_provider_.reset();
            capture_session_active_ = false;
            screen_capture_frame_index_ = 0U;
            update_controls();
            set_status("The screen capture ended without a frame. Existing sequence entries remain unchanged.");
            return;
        }
        if (completed->report) {
            last_report_ = std::move(*completed->report);
            last_summary_ = completed->summary;
            if (completed->alignment_only) {
                decoded_frames_ = std::move(completed->decoded_frames);
                alignment_ready_ = decoded_frames_ != nullptr && !decoded_frames_->empty() &&
                                   !last_report_->requires_review;
                reviewed_seam_rows_.clear();
                manual_seam_overrides_.clear();
                for (const auto& join : last_report_->alignments) {
                    reviewed_seam_rows_.push_back(join.collapsed_as_duplicate ? 0U : join.seam_row_in_current_frame);
                    manual_seam_overrides_.push_back(false);
                }
                rendered_seam_rows_ = completed->rendered_seam_rows;
            } else if (!completed->rendered_seam_rows.empty()) {
                rendered_seam_rows_ = completed->rendered_seam_rows;
            }
            if (completed->saved) {
                last_summary_ += "\n\nVerified new output: ";
                last_summary_ += std::string(export_format_name(completed->format));
                last_summary_ += " (" + std::to_string(completed->output_bytes) + " bytes). The output path stays hidden.";
                if (completed->format == ExportFormat::pdf && completed->pdf_plan) {
                    last_summary_ += " Pages: " + std::to_string(completed->pdf_plan->pages.size()) +
                                     ". Raster PDF is not searchable or vector content; maximum 256 pages and 256 MiB.";
                } else if (completed->format == ExportFormat::bmp) {
                    last_summary_ += " BMP is uncompressed 24-bit; workspace export cap is 256 MiB.";
                } else {
                    last_summary_ += " PNG encoder limits are 16,384 px, 16 megapixels, and 64 MiB.";
                }
            }
            result_rows_visible_ = true;
            capture_browser_->clear();
            for (std::size_t index = 0U; index < capture_inputs_.size(); ++index) {
                const auto capture_label = "Capture " + std::to_string(index + 1U) +
                    (capture_inputs_[index].screen_capture ? " — screen capture (memory)" : " — local image");
                capture_browser_->add(capture_label.c_str());
                if (index < last_report_->alignments.size()) {
                    const auto& join = last_report_->alignments[index];
                    const auto seam = index < reviewed_seam_rows_.size() ? reviewed_seam_rows_[index] : join.seam_row_in_current_frame;
                    const auto label = "Join " + std::to_string(index + 1U) + " → " +
                        std::to_string(index + 2U) + " | overlap " + std::to_string(join.overlap_height) +
                        " px | seam " + std::to_string(seam) + "/" +
                        std::to_string(join.seam_row_in_current_frame) + " px" +
                        (join.collapsed_as_duplicate ? " | collapsed duplicate" : "") +
                        (join.duplicate_section && !join.collapsed_as_duplicate ? " | similar section" : "") +
                        (join.requires_review ? " | review required" : "");
                    capture_browser_->add(label.c_str());
                }
            }
            capture_browser_->value(0);
            details_->value(last_summary_.c_str());
            render_preview(*completed);
            update_controls();
        }
        if (completed->error) {
            set_status(completed->error->message);
            if (completed->report && !alignment_ready_) details_->value(last_summary_.c_str());
            return;
        }
        if (!completed->report) {
            set_status("The operation finished without an alignment report.");
            return;
        }
        if (!alignment_ready_) {
            set_status("Some joins did not meet the confidence threshold. Review the findings; seam edits and export remain blocked.");
            return;
        }
        if (completed->alignment_only) {
            set_status("Alignment complete. Review each join's detected seam and overlap range before export.");
            return;
        }
        if (completed->preview_only) {
            set_status("The preview now reflects the reviewed seam rows. Export will rerender these rows before writing.");
            return;
        }
        if (!completed->saved) {
            set_status("The reviewed stitch was rendered, but no output was saved. Review the error and retry with a new output path.");
            return;
        }
        std::string message = std::string("Stitch complete. New ") + std::string(export_format_name(completed->format)) +
            " saved and read-back verified (" + std::to_string(completed->output_bytes) + " bytes). The preview is downscaled; output path hidden.";
        if (completed->report->requires_review) message += " Some joins are flagged for visual review.";
        set_status(message);
    }
    Fl_Tabs* parent_tabs_{};
    ScrollCaptureStitcherWorkspaceCallbacks callbacks_;
    Fl_Group* page_{};
    Fl_Button* add_button_{};
    Fl_Button* screen_capture_button_{};
    Fl_Button* move_up_button_{};
    Fl_Button* move_down_button_{};
    Fl_Button* remove_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* output_button_{};
    Fl_Button* rerender_button_{};
    Fl_Button* apply_seam_button_{};
    Fl_Button* automatic_seam_button_{};
    Fl_Button* export_button_{};
    Fl_Button* cancel_button_{};
    Fl_Box* status_{};
    Fl_Box* preview_box_{};
    Fl_Box* seam_range_label_{};
    Fl_Browser* capture_browser_{};
    Fl_Multiline_Output* details_{};
    Fl_Int_Input* seam_input_{};
    Fl_Progress* progress_{};
    Fl_Float_Input* minimum_overlap_input_{};
    Fl_Float_Input* maximum_overlap_input_{};
    Fl_Float_Input* minimum_confidence_input_{};
    Fl_Float_Input* pdf_overlap_input_{};
    Fl_Choice* format_choice_{};
    std::array<ActionContext, 12U> contexts_{};
    std::vector<Request::CaptureInput> capture_inputs_;
    CapturePromptBridge capture_interaction_;
    std::unique_ptr<scroll::ScrollCaptureFrameProvider> screen_capture_provider_;
    std::size_t screen_capture_frame_index_{};
    bool capture_session_active_{};
    std::optional<std::filesystem::path> output_path_;
    std::optional<scroll::ScrollCaptureStitchReport> last_report_;
    std::shared_ptr<const std::vector<scroll::DecodedRasterImage>> decoded_frames_;
    std::vector<std::uint32_t> reviewed_seam_rows_;
    std::vector<std::uint32_t> rendered_seam_rows_;
    std::vector<bool> manual_seam_overrides_;
    std::string last_summary_;
    std::vector<std::uint8_t> preview_pixels_;
    std::unique_ptr<Fl_RGB_Image> preview_image_;
    bool busy_{};
    bool alignment_ready_{};
    bool preview_available_{};
    bool result_rows_visible_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::atomic<float> progress_value_{};
};

ScrollCaptureStitcherWorkspace::ScrollCaptureStitcherWorkspace(
    Fl_Tabs& parent_tabs, ScrollCaptureStitcherWorkspaceCallbacks callbacks)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(callbacks))) {}

ScrollCaptureStitcherWorkspace::~ScrollCaptureStitcherWorkspace() = default;

} // namespace nudglet::desktop
