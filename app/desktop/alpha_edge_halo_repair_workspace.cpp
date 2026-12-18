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

#include "alpha_edge_halo_repair_workspace.h"

#include "nudglet/diagnostics/alpha_edge_halo_repair.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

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
#include <iomanip>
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

namespace alpha = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kIoChunkBytes = 64U << 10U;

enum class Action { choose_source, inspect, cancel, export_png };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Finding {
    std::string title;
    std::string detail;
};

struct WorkspaceResult {
    alpha::AlphaEdgeRepairReport report;
    std::array<alpha::AlphaEdgePreview, 3U> before_previews;
    std::array<alpha::AlphaEdgePreview, 3U> after_previews;
    std::uint32_t width{};
    std::uint32_t height{};
    double matte_removal_strength{};
    double alpha_smoothing_strength{};
    std::uint32_t color_bleed_radius{};
    std::vector<std::uint8_t> repaired_rgb24;
    std::vector<std::uint8_t> repaired_alpha8;
};

struct Completion {
    std::optional<WorkspaceResult> result;
    std::optional<nudglet::OperationError> error;
    bool export_operation{};
    bool export_succeeded{};
};

struct DisplayPixels {
    int width{};
    int height{};
    std::vector<std::uint8_t> rgb24;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_source_image(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local transparent image");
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
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_png_destination(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Save repaired image as a new PNG");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("PNG image\t*.png");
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
                error = "Use a .png output filename.";
                return std::nullopt;
            }
            extension_ascii.push_back(static_cast<char>(character));
        }
        std::transform(extension_ascii.begin(), extension_ascii.end(), extension_ascii.begin(),
                       [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
        if (extension_ascii != ".png") {
            error = "Choose a new destination whose filename ends in .png.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The destination path could not be represented as UTF-8.";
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

[[nodiscard]] bool parse_strength(const Fl_Input& input, double minimum, double maximum,
                                  double& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    double parsed{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                        std::chars_format::general);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        !std::isfinite(parsed) || parsed < minimum || parsed > maximum) return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::optional<alpha::AlphaEdgeMatteColor> parse_matte(const Fl_Choice& choice,
                                                                    const Fl_Input& custom) {
    if (choice.value() == 1) return alpha::AlphaEdgeMatteColor{255U, 255U, 255U};
    if (choice.value() == 2) return alpha::AlphaEdgeMatteColor{0U, 0U, 0U};
    if (choice.value() != 3) return std::nullopt;
    const char* raw = custom.value();
    if (raw == nullptr) return std::nullopt;
    const std::string_view text(raw);
    if (text.size() != 7U || text[0] != '#') return std::nullopt;
    std::array<std::uint8_t, 3U> channels{};
    for (std::size_t index = 0U; index < channels.size(); ++index) {
        unsigned parsed{};
        const auto* begin = text.data() + 1U + index * 2U;
        const auto parsed_result = std::from_chars(begin, begin + 2U, parsed, 16);
        if (parsed_result.ec != std::errc{} || parsed_result.ptr != begin + 2U || parsed > 255U)
            return std::nullopt;
        channels[index] = static_cast<std::uint8_t>(parsed);
    }
    return alpha::AlphaEdgeMatteColor{channels[0U], channels[1U], channels[2U]};
}

[[nodiscard]] bool valid_new_png_destination(const std::filesystem::path& path,
                                             std::string& error) {
    if (path.empty() || path.filename().empty() || is_windows_network_path(path)) {
        error = "Choose a filename on a local destination. Windows network locations are not used.";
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

[[nodiscard]] bool write_new_verified_png(const std::filesystem::path& path,
                                          std::span<const std::uint8_t> bytes,
                                          std::stop_token cancellation,
                                          std::string& error) {
    if (bytes.empty() || path.filename().empty() || is_windows_network_path(path)) {
        error = "Choose a local filename for the non-empty PNG output.";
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
            : "The new PNG file could not be created.";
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
            error = "The complete PNG could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Export was cancelled; the incomplete new file will be removed."
                                              : "The new PNG could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        error = "The new PNG could not be rewound for read-back verification.";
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
            error = "PNG read-back verification did not match the encoded output.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
                    GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(final_size.QuadPart) != bytes.size())) {
        error = "PNG read-back verification found an unexpected output size.";
        success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && success) {
        error = "The verified PNG file could not be closed cleanly.";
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
                                : "The new PNG file could not be created.";
        return false;
    }
    struct stat created{};
    bool success = ::fstat(file, &created) == 0 && S_ISREG(created.st_mode);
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
            error = "The complete PNG could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && cancellation.stop_requested()) {
        error = "Export was cancelled; the incomplete new file will be removed.";
        success = false;
    }
    if (success && ::fsync(file) != 0) {
        error = "The new PNG could not be flushed to disk.";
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
            error = "PNG read-back verification did not match the encoded output.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    struct stat verified{};
    std::uint8_t trailing{};
    const auto trailing_count = success ? ::pread(file, &trailing, 1U, static_cast<off_t>(bytes.size())) : -1;
    success = success && ::fstat(file, &verified) == 0 && S_ISREG(verified.st_mode) &&
        verified.st_dev == created.st_dev && verified.st_ino == created.st_ino && verified.st_size >= 0 &&
        static_cast<std::uint64_t>(verified.st_size) == bytes.size() && trailing_count == 0;
    if (!success) {
        if (error.empty()) error = "PNG read-back verification found an unexpected output size.";
        (void)::ftruncate(file, 0);
    }
    if (::close(file) != 0 && success) {
        error = "The verified PNG file could not be closed cleanly.";
        success = false;
    }
    if (!success) (void)::unlink(path.c_str());
    return success;
#endif
}

[[nodiscard]] std::string number(double value) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(3) << value;
    return output.str();
}

[[nodiscard]] std::string matte_hex(const alpha::AlphaEdgeMatteColor& matte) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << '#' << std::uppercase << std::hex << std::setfill('0')
           << std::setw(2) << static_cast<unsigned>(matte.red)
           << std::setw(2) << static_cast<unsigned>(matte.green)
           << std::setw(2) << static_cast<unsigned>(matte.blue);
    return output.str();
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected image or repair settings are outside the supported limits, or the image format is unsupported.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to the selected image was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "The selected image could not be read or decoded.";
    case nudglet::OperationErrorCode::cancelled:
        return "The operation was cancelled. No analysis or export result was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected file uses an unsupported image format or decoder feature.";
    case nudglet::OperationErrorCode::internal_error:
        return "The operation stopped after an internal processing error.";
    }
    return "The operation did not complete.";
}

[[nodiscard]] std::string safe_export_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The retained repair pixels or PNG output settings are outside the supported limits.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected destination folder or output path is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to the destination folder was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "The new PNG could not be created or read-back verified. Existing files were not replaced.";
    case nudglet::OperationErrorCode::cancelled:
        return "PNG export was cancelled. The source image was not changed.";
    case nudglet::OperationErrorCode::unsupported:
        return "The linked encoder cannot create the requested PNG output.";
    case nudglet::OperationErrorCode::internal_error:
        return "PNG export stopped after an internal processing error.";
    }
    return "PNG export did not complete.";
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

[[nodiscard]] DisplayPixels fit_preview(const alpha::AlphaEdgePreview& preview,
                                       int maximum_width, int maximum_height) {
    DisplayPixels output;
    if (preview.width == 0U || preview.height == 0U || preview.rgb24.empty() ||
        maximum_width <= 0 || maximum_height <= 0) return output;
    const double scale = std::min({1.0, static_cast<double>(maximum_width) / preview.width,
                                   static_cast<double>(maximum_height) / preview.height});
    output.width = std::max(1, static_cast<int>(std::floor(preview.width * scale)));
    output.height = std::max(1, static_cast<int>(std::floor(preview.height * scale)));
    const auto pixel_count = static_cast<std::size_t>(output.width) * output.height;
    output.rgb24.resize(pixel_count * 3U);
    for (int y = 0; y < output.height; ++y) {
        const auto source_y = std::min(preview.height - 1U,
            static_cast<std::uint32_t>(static_cast<std::uint64_t>(y) * preview.height /
                                       static_cast<std::uint32_t>(output.height)));
        for (int x = 0; x < output.width; ++x) {
            const auto source_x = std::min(preview.width - 1U,
                static_cast<std::uint32_t>(static_cast<std::uint64_t>(x) * preview.width /
                                           static_cast<std::uint32_t>(output.width)));
            const auto source = (static_cast<std::size_t>(source_y) * preview.width + source_x) * 3U;
            const auto destination = (static_cast<std::size_t>(y) * output.width + x) * 3U;
            std::copy_n(preview.rgb24.begin() + static_cast<std::ptrdiff_t>(source), 3U,
                        output.rgb24.begin() + static_cast<std::ptrdiff_t>(destination));
        }
    }
    return output;
}

} // namespace

class AlphaEdgeHaloRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        clear_preview(before_box_, before_image_, before_display_pixels_);
        clear_preview(after_box_, after_image_, after_display_pixels_);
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

    static void configuration_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->update_matte_controls();
        self->clear_analysis();
        self->set_status("Repair settings changed. Run a new analysis to refresh the review.");
    }

    static void background_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && self->result_) self->render_previews();
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_finding();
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
        page_ = new Fl_Group(x, y, width, height, "Alpha Edge & Halo Repair");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 14, full, 38,
            "Review transparent-image edge heuristics and opt-in repair candidates against light, dark, or checkerboard backgrounds. Source images stay unchanged unless you export a new PNG.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 59, 186, "Choose source image...", true);
        source_status_ = new Fl_Box(left + 198, y + 64, std::max(120, full - 198), 23,
            "No image selected. The file name and path stay hidden.");
        source_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_status_->labelsize(11);

        make_caption(left, y + 94, full, "Conservative repair controls (all image changes are opt-in)");
        const std::array<int, 6U> offsets{{0, 157, 315, 451, 572, 690}};
        const std::array<int, 6U> widths{{148, 148, 128, 112, 110, 105}};
        const std::array<const char*, 6U> labels{{"Alpha storage", "Prior matte", "Custom matte #RRGGBB",
                                                 "Matte strength", "Alpha smoothing", "Color bleed px"}};
        for (std::size_t index = 0U; index < labels.size(); ++index)
            make_caption(left + offsets[index], y + 115, widths[index], labels[index]);

        storage_choice_ = new Fl_Choice(left, y + 136, widths[0], 28);
        storage_choice_->add("Straight (default)");
        storage_choice_->add("Premultiplied");
        storage_choice_->value(0);
        storage_choice_->tooltip("Only choose Premultiplied when the decoded RGB samples are known to use premultiplied alpha; the detector cannot prove this convention.");
        matte_choice_ = new Fl_Choice(left + offsets[1], y + 136, widths[1], 28);
        matte_choice_->add("No matte");
        matte_choice_->add("White");
        matte_choice_->add("Black");
        matte_choice_->add("Custom RGB");
        matte_choice_->value(0);
        matte_color_input_ = new Fl_Input(left + offsets[2], y + 136, widths[2], 28);
        matte_color_input_->value("#FFFFFF");
        matte_color_input_->maximum_size(7);
        matte_strength_input_ = new Fl_Input(left + offsets[3], y + 136, widths[3], 28);
        matte_strength_input_->value("1");
        matte_strength_input_->maximum_size(16);
        smoothing_input_ = new Fl_Input(left + offsets[4], y + 136, widths[4], 28);
        smoothing_input_->value("0");
        smoothing_input_->maximum_size(16);
        bleed_choice_ = new Fl_Choice(left + offsets[5], y + 136, widths[5], 28);
        bleed_choice_->add("0 (off)");
        bleed_choice_->add("1");
        bleed_choice_->add("2");
        bleed_choice_->add("3");
        bleed_choice_->add("4");
        bleed_choice_->value(0);
        for (Fl_Widget* control : std::initializer_list<Fl_Widget*>{
                 storage_choice_, matte_choice_, matte_color_input_, matte_strength_input_, smoothing_input_,
                 bleed_choice_}) {
            control->callback(configuration_callback, this);
        }
        matte_color_input_->tooltip("For Custom RGB, enter exactly six hexadecimal digits after #.");
        matte_strength_input_->tooltip("Blend strength for the caller-specified matte removal estimate; range 0 through 1.");
        smoothing_input_->tooltip("Conservative edge-only alpha smoothing; range 0 through 0.5. Zero preserves alpha.");
        bleed_choice_->tooltip("Copy a nearby nontransparent color into fully transparent pixels within this radius. Zero disables it.");

        inspect_button_ = make_button(left, y + 176, 146, "Inspect and preview", true);
        cancel_button_ = make_button(left + 156, y + 176, 86, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 252, y + 176, 158, "Export repaired PNG...");
        export_button_->deactivate();
        make_caption(left + 422, y + 183, 84, "Preview matte");
        background_choice_ = new Fl_Choice(left + 506, y + 176, 166, 28);
        background_choice_->add("Light");
        background_choice_->add("Dark");
        background_choice_->add("Checkerboard");
        background_choice_->value(0);
        background_choice_->tooltip("Switch among the core's light, dark, and checkerboard composites to review edge fringes.");
        background_choice_->callback(background_callback, this);
        auto* privacy = new Fl_Box(left + 680, y + 176, std::max(100, full - 680), 34,
            "Local only; no image path is shown. POSIX network mounts follow OS configuration.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(10);

        status_ = new Fl_Box(left, y + 211, full, 24, "Choose a local image to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        summary_ = new Fl_Multiline_Output(left, y + 239, full, 58,
            "Findings are heuristic and need visual review. Previews are downscaled to at most 512 px. The raster pipeline does not preserve embedded ICC profiles or other source metadata.");
        summary_->readonly(true);
        summary_->textsize(10);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        const int half = (full - 14) / 2;
        make_caption(left, y + 304, half, "Before repair");
        make_caption(left + half + 14, y + 304, half, "After selected settings");
        const int preview_y = y + 326;
        const int preview_height = 250;
        before_box_ = new Fl_Box(left, preview_y, half, preview_height,
            "Original transparent pixels composited over the selected preview background.");
        before_box_->box(FL_DOWN_BOX);
        before_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        before_box_->color(fl_rgb_color(241U, 243U, 245U));
        after_box_ = new Fl_Box(left + half + 14, preview_y, half, preview_height,
            "Candidate preview. Nothing is changed or saved until export.");
        after_box_->box(FL_DOWN_BOX);
        after_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        after_box_->color(fl_rgb_color(241U, 243U, 245U));

        make_caption(left, y + 584, full, "Findings and limitations");
        const int findings_y = y + 605;
        const int findings_height = std::max(100, height - 650);
        const int browser_width = std::max(190, full / 3);
        findings_ = new Fl_Browser(left, findings_y, browser_width, findings_height);
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(10);
        findings_->callback(finding_callback, this);
        detail_ = new Fl_Multiline_Output(left + browser_width + 12, findings_y,
            std::max(100, full - browser_width - 12), findings_height,
            "Inspect findings and limitations here. Profile metadata is not available in the decoded raster and will not be preserved by PNG export.");
        detail_->readonly(true);
        detail_->textsize(10);
        detail_->color(fl_rgb_color(248U, 249U, 250U));

        bind(choose_button_, Action::choose_source, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_png, 3U);

        page_->end();
        parent_tabs_->end();
        update_matte_controls();
        update_enabled_controls();
    }

    void set_status(std::string_view text) {
        const std::string safe(text);
        status_->copy_label(safe.c_str());
    }

    void update_matte_controls() {
        if (matte_choice_ == nullptr) return;
        const bool matte_selected = matte_choice_->value() > 0;
        const bool custom_selected = matte_choice_->value() == 3;
        if (busy_) {
            matte_color_input_->deactivate();
            matte_strength_input_->deactivate();
            return;
        }
        if (custom_selected) matte_color_input_->activate();
        else matte_color_input_->deactivate();
        if (matte_selected) matte_strength_input_->activate();
        else matte_strength_input_->deactivate();
    }

    void update_enabled_controls() {
        if (busy_) {
            choose_button_->deactivate();
            inspect_button_->deactivate();
            storage_choice_->deactivate();
            matte_choice_->deactivate();
            matte_color_input_->deactivate();
            matte_strength_input_->deactivate();
            smoothing_input_->deactivate();
            bleed_choice_->deactivate();
            background_choice_->deactivate();
            export_button_->deactivate();
            cancel_button_->activate();
            return;
        }
        choose_button_->activate();
        if (source_path_) inspect_button_->activate();
        else inspect_button_->deactivate();
        storage_choice_->activate();
        matte_choice_->activate();
        smoothing_input_->activate();
        bleed_choice_->activate();
        background_choice_->activate();
        cancel_button_->deactivate();
        update_matte_controls();
        if (result_ && result_->report.repair_applied) export_button_->activate();
        else export_button_->deactivate();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_source: choose_source(); break;
        case Action::inspect: start_inspection(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The source image remains unchanged.");
            }
            break;
        case Action::export_png: choose_export_destination(); break;
        }
    }

    void clear_preview(Fl_Box* box, std::unique_ptr<Fl_RGB_Image>& image,
                       std::vector<std::uint8_t>& pixels) {
        if (box != nullptr) box->image(nullptr);
        image.reset();
        pixels.clear();
    }

    void clear_analysis() {
        clear_preview(before_box_, before_image_, before_display_pixels_);
        clear_preview(after_box_, after_image_, after_display_pixels_);
        before_box_->copy_label("Original transparency on the selected preview background.");
        after_box_->copy_label("Candidate preview appears here. Nothing is saved until export.");
        result_.reset();
        findings_data_.clear();
        findings_->clear();
        detail_->value("No current analysis. Choose an image and run inspection to generate a fresh report.");
        summary_->value("The decoder and PNG encoder do not preserve embedded ICC profiles or other source metadata.");
        update_enabled_controls();
    }

    void choose_source() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_source_image(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (!is_ordinary_local_file(*selected, error)) {
            set_status(error);
            return;
        }
        source_path_ = *selected;
        clear_analysis();
        source_status_->copy_label("Source selected (file name and path hidden).");
        set_status("The selected still image will be decoded locally when inspection starts.");
        update_enabled_controls();
    }

    [[nodiscard]] std::optional<alpha::AlphaEdgeRepairOptions> read_options(std::string& error) const {
        alpha::AlphaEdgeRepairOptions options;
        options.input_alpha_storage = storage_choice_->value() == 1
            ? alpha::AlphaEdgeStorage::premultiplied : alpha::AlphaEdgeStorage::straight;
        if (matte_choice_->value() > 0) {
            options.known_matte = parse_matte(*matte_choice_, *matte_color_input_);
            if (!options.known_matte) {
                error = "Enter a custom matte as #RRGGBB, or choose White or Black.";
                return std::nullopt;
            }
            if (!parse_strength(*matte_strength_input_, 0.0, 1.0, options.matte_removal_strength)) {
                error = "Matte strength must be a finite value from 0 through 1.";
                return std::nullopt;
            }
        }
        if (!parse_strength(*smoothing_input_, 0.0, 0.5, options.alpha_smoothing_strength)) {
            error = "Alpha smoothing must be a finite value from 0 through 0.5.";
            return std::nullopt;
        }
        const int bleed = bleed_choice_->value();
        if (bleed < 0 || static_cast<std::uint32_t>(bleed) > alpha::kAlphaEdgeRepairMaximumColorBleedRadius) {
            error = "Color bleed radius must be from 0 through 4 pixels.";
            return std::nullopt;
        }
        options.transparent_color_bleed_radius = static_cast<std::uint32_t>(bleed);
        return options;
    }

    [[nodiscard]] static bool changes_pixels(const alpha::AlphaEdgeRepairOptions& options) noexcept {
        return options.input_alpha_storage == alpha::AlphaEdgeStorage::premultiplied ||
            (options.known_matte && options.matte_removal_strength > 0.0) ||
            options.alpha_smoothing_strength > 0.0 || options.transparent_color_bleed_radius > 0U;
    }

    void start_inspection() {
        if (busy_) return;
        if (!source_path_) {
            set_status("Choose a source image first.");
            return;
        }
        std::string file_error;
        if (!is_ordinary_local_file(*source_path_, file_error)) {
            set_status(file_error);
            return;
        }
        std::string options_error;
        auto options = read_options(options_error);
        if (!options) {
            set_status(options_error);
            return;
        }
        const auto source = *source_path_;
        const auto repair_options = *options;
        const bool needs_before_pass = changes_pixels(repair_options);
        clear_analysis();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_enabled_controls();
        set_status("Decoding the bounded image and preparing review-only previews...");
        summary_->value("Analysis is local and cancellable. No source file is modified. Profile metadata is not preserved by the raster pipeline.");
        schedule_poll();

        try {
            worker_ = std::jthread([this, source, repair_options, needs_before_pass, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto decoded = alpha::decode_raster_image_file(source,
                        alpha::RasterImageDecodeOptions{.preserve_alpha = true}, token);
                    if (const auto* decode_error = std::get_if<nudglet::OperationError>(&decoded)) {
                        completion.error = *decode_error;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "Alpha-edge inspection was cancelled.");
                    } else {
                        auto& image = std::get<alpha::DecodedRasterImage>(decoded);
                        if (image.alpha8.empty())
                            image.alpha8.assign(static_cast<std::size_t>(image.width) * image.height, 255U);
                        const alpha::AlphaEdgeRasterView view{image.width, image.height, image.row_stride,
                                                              image.rgb24, image.alpha8};
                        std::optional<std::array<alpha::AlphaEdgePreview, 3U>> before;
                        if (needs_before_pass) {
                            auto original = alpha::inspect_and_repair_alpha_edges(view, {}, token);
                            if (const auto* original_error = std::get_if<nudglet::OperationError>(&original)) {
                                completion.error = *original_error;
                            } else {
                                auto original_result = std::get<alpha::AlphaEdgeRepairResult>(std::move(original));
                                before = std::move(original_result.previews);
                            }
                        }
                        if (!completion.error && !thread_stop.stop_requested() && !token.stop_requested()) {
                            auto repaired = alpha::inspect_and_repair_alpha_edges(view, repair_options, token);
                            if (const auto* repair_error = std::get_if<nudglet::OperationError>(&repaired)) {
                                completion.error = *repair_error;
                            } else {
                                auto repaired_result = std::get<alpha::AlphaEdgeRepairResult>(std::move(repaired));
                                WorkspaceResult workspace_result;
                                workspace_result.report = std::move(repaired_result.report);
                                workspace_result.after_previews = std::move(repaired_result.previews);
                                if (before) workspace_result.before_previews = std::move(*before);
                                else workspace_result.before_previews = workspace_result.after_previews;
                                workspace_result.width = image.width;
                                workspace_result.height = image.height;
                                workspace_result.matte_removal_strength = repair_options.matte_removal_strength;
                                workspace_result.alpha_smoothing_strength = repair_options.alpha_smoothing_strength;
                                workspace_result.color_bleed_radius = repair_options.transparent_color_bleed_radius;
                                workspace_result.repaired_rgb24 = std::move(repaired_result.rgb24);
                                workspace_result.repaired_alpha8 = std::move(repaired_result.alpha8);
                                completion.result = std::move(workspace_result);
                            }
                        } else if (!completion.error) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                          "Alpha-edge inspection was cancelled.");
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Alpha-edge inspection stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Alpha-edge inspection stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Alpha-edge inspection was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            busy_ = false;
            if (poll_scheduled_) {
                Fl::remove_timeout(poll_callback, this);
                poll_scheduled_ = false;
            }
            update_enabled_controls();
            set_status("The local image-analysis worker could not be started.");
        }
    }

    void choose_export_destination() {
        if (busy_ || !result_ || !result_->report.repair_applied) return;
        std::string error;
        const auto destination = choose_png_destination(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!destination) return;
        if (!valid_new_png_destination(*destination, error)) {
            set_status(error);
            return;
        }
        start_export(*destination);
    }

    void start_export(const std::filesystem::path& destination) {
        if (busy_ || !result_) return;
        const auto result = result_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_enabled_controls();
        set_status("Encoding and writing a new PNG; the source remains unchanged...");
        schedule_poll();
        try {
            worker_ = std::jthread([this, result, destination, token](std::stop_token thread_stop) {
                Completion completion;
                completion.export_operation = true;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "PNG export was cancelled.");
                    } else {
                        const auto pixels = static_cast<std::size_t>(result->width) * result->height;
                        if (result->width == 0U || result->height == 0U ||
                            result->repaired_rgb24.size() != pixels * 3U ||
                            result->repaired_alpha8.size() != pixels ||
                            pixels > alpha::kAlphaEdgeRepairMaximumOutputBytes / 4U) {
                            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                                          "The retained repair pixels are not a valid bounded raster.");
                        } else {
                            std::vector<std::uint8_t> rgba(pixels * 4U);
                            for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
                                if ((pixel & 4095U) == 0U && (thread_stop.stop_requested() || token.stop_requested())) {
                                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                                  "PNG export was cancelled.");
                                    break;
                                }
                                rgba[pixel * 4U] = result->repaired_rgb24[pixel * 3U];
                                rgba[pixel * 4U + 1U] = result->repaired_rgb24[pixel * 3U + 1U];
                                rgba[pixel * 4U + 2U] = result->repaired_rgb24[pixel * 3U + 2U];
                                rgba[pixel * 4U + 3U] = result->repaired_alpha8[pixel];
                            }
                            if (!completion.error) {
                                auto encoded = alpha::encode_raster_png(
                                    {result->width, result->height, static_cast<std::size_t>(result->width) * 4U, rgba},
                                    alpha::kRasterImageEncoderMaximumOutputBytes, token);
                                if (const auto* encode_error = std::get_if<nudglet::OperationError>(&encoded)) {
                                    completion.error = *encode_error;
                                } else if (thread_stop.stop_requested() || token.stop_requested()) {
                                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                                  "PNG export was cancelled.");
                                } else {
                                    std::string write_error;
                                    const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
                                    if (!write_new_verified_png(destination, bytes, token, write_error)) {
                                        completion.error = make_error(token.stop_requested()
                                                ? nudglet::OperationErrorCode::cancelled
                                                : nudglet::OperationErrorCode::io_error,
                                            write_error.empty() ? "The new PNG could not be safely written." :
                                                                  std::move(write_error));
                                    } else completion.export_succeeded = true;
                                }
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "PNG export stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "PNG export stopped after an internal processing error.");
                }
                if ((thread_stop.stop_requested() || token.stop_requested()) && !completion.export_succeeded) {
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "PNG export was cancelled.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            busy_ = false;
            if (poll_scheduled_) {
                Fl::remove_timeout(poll_callback, this);
                poll_scheduled_ = false;
            }
            update_enabled_controls();
            set_status("The local PNG export worker could not be started.");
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
        busy_ = false;
        if (completion->export_operation) {
            update_enabled_controls();
            if (completion->error) set_status(safe_export_error(completion->error->code));
            else set_status("A new PNG was written and read-back verified. The source image was not changed.");
            return;
        }
        if (completion->error || !completion->result) {
            update_enabled_controls();
            const auto message = completion->error ? safe_error(completion->error->code)
                                                   : "No complete alpha-edge report was returned.";
            set_status(message);
            summary_->value("No complete report was retained. The source path remains hidden and the source file was not changed.");
            findings_data_.clear();
            findings_data_.push_back({"Analysis did not complete", message});
            render_findings();
            return;
        }
        result_ = std::make_shared<WorkspaceResult>(std::move(*completion->result));
        build_findings(*result_);
        render_previews();
        update_enabled_controls();
        set_status(result_->report.repair_applied
            ? "Review the before/after previews. Export creates a verified new PNG and never replaces existing files."
            : "Review the findings. The selected settings produced no pixel changes, so export is disabled.");
    }

    void build_findings(const WorkspaceResult& result) {
        const auto& report = result.report;
        findings_data_.clear();
        findings_data_.push_back({"Image dimensions and alpha",
            std::to_string(report.width) + " × " + std::to_string(report.height) + " pixels; " +
            std::to_string(report.pixel_count) + " total. Partial-alpha pixels: " +
            std::to_string(report.partial_alpha_pixels) + "; detected edge pixels: " +
            std::to_string(report.edge_pixels) + "."});
        findings_data_.push_back({"Heuristic edge signals",
            "Possible white matte pixels: " + std::to_string(report.suspected_white_matte_pixels) +
            "; black matte: " + std::to_string(report.suspected_black_matte_pixels) +
            "; color fringe: " + std::to_string(report.suspected_color_fringe_pixels) +
            "; premultiplied-alpha candidates: " + std::to_string(report.suspected_premultiplied_pixels) +
            ". These are local heuristics, not proof of the source's alpha convention or matte."});
        findings_data_.push_back({"Alpha boundary shape",
            "Small boundary blocks: " + std::to_string(report.boundary_alpha_blocks) +
            "; diagonal blocks: " + std::to_string(report.diagonal_alpha_blocks) +
            "; jagged-edge indicator: " + number(report.jagged_edge_indicator) +
            ". This indicator is not a perceptual quality score."});
        for (const auto& finding : report.findings) {
            const std::string title = finding.code + " (" + std::to_string(finding.affected_pixels) + " px)";
            const std::string detail = finding.message + "\nAffected pixels: " +
                std::to_string(finding.affected_pixels) + "\nHeuristic confidence: " +
                number(finding.confidence) + ". Visual review is required.";
            findings_data_.push_back({title, detail});
        }
        std::string matte_setting = "off";
        if (report.known_matte) {
            matte_setting = "use " + matte_hex(*report.known_matte) + " at strength " +
                            number(result.matte_removal_strength);
        }
        findings_data_.push_back({"Selected repair settings",
            "Input alpha interpretation: " + std::string(alpha::to_string(report.input_alpha_storage)) +
            ". Pixel repair applied: " + (report.repair_applied ? "yes" : "no") +
            ". Matte removal: " + matte_setting + ". Alpha smoothing strength: " +
            number(result.alpha_smoothing_strength) + "; transparent color bleed radius: " +
            std::to_string(result.color_bleed_radius) + " px."});
        for (std::size_t index = 0U; index < report.limitations.size(); ++index) {
            findings_data_.push_back({"Limitation " + std::to_string(index + 1U), report.limitations[index]});
        }

        std::string summary = "Decoded raster: " + std::to_string(report.width) + " × " +
            std::to_string(report.height) + " px; partial alpha: " +
            std::to_string(report.partial_alpha_pixels) + "; suspected white/black matte: " +
            std::to_string(report.suspected_white_matte_pixels) + "/" +
            std::to_string(report.suspected_black_matte_pixels) + "; candidate color fringe: " +
            std::to_string(report.suspected_color_fringe_pixels) + ".\nRepair changed pixels: ";
        summary.append(report.repair_applied ? "yes." : "no.")
            .append(" Embedded profiles and other source metadata are not preserved by this decoded-raster pipeline. Matte detection and edge indicators are heuristic; inspect both previews.");
        summary_->value(summary.c_str());
    }

    [[nodiscard]] std::size_t selected_background_index() const noexcept {
        const int selected = background_choice_->value();
        return selected >= 0 && selected < 3 ? static_cast<std::size_t>(selected) : 0U;
    }

    void render_previews() {
        if (!result_) return;
        const auto index = selected_background_index();
        const auto& before = result_->before_previews[index];
        const auto& after = result_->after_previews[index];
        clear_preview(before_box_, before_image_, before_display_pixels_);
        clear_preview(after_box_, after_image_, after_display_pixels_);
        auto before_pixels = fit_preview(before, std::max(1, before_box_->w() - 20),
                                         std::max(1, before_box_->h() - 20));
        auto after_pixels = fit_preview(after, std::max(1, after_box_->w() - 20),
                                        std::max(1, after_box_->h() - 20));
        if (before_pixels.width > 0 && before_pixels.height > 0) {
            before_display_pixels_ = std::move(before_pixels.rgb24);
            before_image_ = std::make_unique<Fl_RGB_Image>(before_display_pixels_.data(),
                before_pixels.width, before_pixels.height, 3);
            if (!before_image_->fail()) {
                before_box_->copy_label("");
                before_box_->image(before_image_.get());
            }
            else clear_preview(before_box_, before_image_, before_display_pixels_);
        }
        if (after_pixels.width > 0 && after_pixels.height > 0) {
            after_display_pixels_ = std::move(after_pixels.rgb24);
            after_image_ = std::make_unique<Fl_RGB_Image>(after_display_pixels_.data(),
                after_pixels.width, after_pixels.height, 3);
            if (!after_image_->fail()) {
                after_box_->copy_label("");
                after_box_->image(after_image_.get());
            }
            else clear_preview(after_box_, after_image_, after_display_pixels_);
        }
        before_box_->redraw();
        after_box_->redraw();
    }

    void render_findings() {
        findings_->clear();
        for (const auto& finding : findings_data_) findings_->add(finding.title.c_str());
        if (findings_data_.empty()) {
            detail_->value("No findings are available. Choose an image and inspect it.");
            return;
        }
        findings_->value(1);
        render_selected_finding();
    }

    void render_selected_finding() {
        const int selected = findings_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > findings_data_.size()) {
            detail_->value("Select a finding to read its explanation.");
            return;
        }
        const auto& detail = findings_data_[static_cast<std::size_t>(selected - 1)].detail;
        detail_->value(detail.c_str());
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Choice* storage_choice_{};
    Fl_Choice* matte_choice_{};
    Fl_Input* matte_color_input_{};
    Fl_Input* matte_strength_input_{};
    Fl_Input* smoothing_input_{};
    Fl_Choice* bleed_choice_{};
    Fl_Choice* background_choice_{};
    Fl_Box* source_status_{};
    Fl_Box* status_{};
    Fl_Box* before_box_{};
    Fl_Box* after_box_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Output* detail_{};
    std::array<ActionContext, 4U> contexts_{};
    std::optional<std::filesystem::path> source_path_;
    std::shared_ptr<WorkspaceResult> result_;
    std::unique_ptr<Fl_RGB_Image> before_image_;
    std::unique_ptr<Fl_RGB_Image> after_image_;
    std::vector<std::uint8_t> before_display_pixels_;
    std::vector<std::uint8_t> after_display_pixels_;
    std::vector<Finding> findings_data_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

AlphaEdgeHaloRepairWorkspace::AlphaEdgeHaloRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AlphaEdgeHaloRepairWorkspace::~AlphaEdgeHaloRepairWorkspace() = default;

} // namespace nudglet::desktop
