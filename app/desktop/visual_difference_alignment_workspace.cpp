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

#include "visual_difference_alignment_workspace.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/visual_difference_alignment.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/workers/pdfium_worker_client.h"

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
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <locale>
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

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace visual = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumReportBytes = 1U << 20U;
constexpr std::size_t kMaximumTextEvidenceFileBytes = 1U << 20U;
constexpr std::size_t kMetricRowsPerPage = 20U;
constexpr std::uint32_t kDefaultPdfRenderDpi = 144U;

void wipe_sensitive_text(std::string& text) noexcept {
    volatile char* bytes = text.data();
    for (std::size_t index = 0U; index < text.size(); ++index) bytes[index] = '\0';
}

void wipe_sensitive_lines(std::vector<std::string>& lines) noexcept {
    for (auto& line : lines) wipe_sensitive_text(line);
}

struct SensitiveTextWiper {
    std::string& text;
    ~SensitiveTextWiper() { wipe_sensitive_text(text); }
};

struct SensitiveLinesWiper {
    std::vector<std::string>& lines;
    ~SensitiveLinesWiper() { wipe_sensitive_lines(lines); }
};

enum class Action { choose_reference, choose_comparison, choose_reference_text, choose_comparison_text,
                    choose_reference_pdf, choose_comparison_pdf, compare, cancel, clear,
                    previous_page, next_page, export_report, export_preview };

enum class ResultView { findings, regions };

[[nodiscard]] bool windows_path_is_remote_or_unknown(const std::filesystem::path& path);

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Finding {
    std::string title;
    std::string detail;
};

enum class TextEvidenceSource { none, caller_supplied, embedded_pdf };

struct SourceCoverage {
    bool pdf_source{};
    std::uint32_t page_number{};
    std::uint32_t page_count{};
    std::uint32_t render_dpi{};
    double page_width_points{};
    double page_height_points{};
    std::uint32_t raster_width{};
    std::uint32_t raster_height{};
    std::size_t input_bytes{};
    bool pdf_text_extraction_attempted{};
    bool pdf_text_extraction_available{};
    bool pdf_text_extraction_truncated{};
    std::size_t pdf_text_line_count{};
};

struct LoadedSource {
    LoadedSource() = default;
    LoadedSource(LoadedSource&&) noexcept = default;
    LoadedSource& operator=(LoadedSource&&) noexcept = default;
    LoadedSource(const LoadedSource&) = delete;
    LoadedSource& operator=(const LoadedSource&) = delete;

    ~LoadedSource() {
        volatile std::uint8_t* pixel_bytes = rgb24.data();
        for (std::size_t index = 0U; index < rgb24.size(); ++index) pixel_bytes[index] = 0U;
        wipe_sensitive_lines(pdf_text_lines);
    }

    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::vector<std::uint8_t> rgb24;
    std::vector<std::string> pdf_text_lines;
    SourceCoverage coverage;
};

struct RunResult {
    visual::VisualDifferenceReport report;
    visual::VisualDifferenceOptions options;
    std::string preview_label;
    SourceCoverage reference_source;
    SourceCoverage comparison_source;
    TextEvidenceSource text_evidence_source{TextEvidenceSource::none};
};

struct Completion {
    std::optional<RunResult> result;
    std::optional<nudglet::OperationError> error;
    std::optional<visual::VisualDifferencePreviewExportResult> preview_export;
    bool is_preview_export{};
    bool has_pdf_source{};
    std::string safe_summary;
};

struct AffineFields {
    Fl_Input* xx{};
    Fl_Input* xy{};
    Fl_Input* x_offset{};
    Fl_Input* yx{};
    Fl_Input* yy{};
    Fl_Input* y_offset{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_image(std::string& error,
                                                                 bool reference) {
    Fl_Native_File_Chooser chooser;
    chooser.title(reference ? "Choose a local reference image" : "Choose a local comparison image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Raster images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,PNG,JPG,JPEG,BMP,TIF,TIFF,WEBP}\nAll files\t*");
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
            error = "Choose an image path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_pdf(std::string& error,
                                                               bool reference) {
    Fl_Native_File_Chooser chooser;
    chooser.title(reference ? "Choose a local reference PDF" : "Choose a local comparison PDF");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("PDF documents\t*.{pdf,PDF}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local PDF picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected PDF path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a PDF path with a filename.";
            return std::nullopt;
        }
        std::error_code filesystem_error;
        path = std::filesystem::absolute(path, filesystem_error).lexically_normal();
        if (filesystem_error || path.empty()) {
            error = "The selected PDF path could not be resolved locally.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected PDF path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_text_evidence(std::string& error,
                                                                         bool reference) {
    Fl_Native_File_Chooser chooser;
    chooser.title(reference ? "Choose local reference text evidence" : "Choose local comparison text evidence");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("UTF-8 text evidence\t*.{txt,TXT}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local text-evidence picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The text-evidence path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a text-evidence path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The text-evidence path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_preview_path(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export comparison preview as a new PPM image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("Portable pixmap image\t*.ppm");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local preview save dialog could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The preview destination exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a preview destination with a filename.";
            return std::nullopt;
        }
        if (path.extension().empty()) path += ".ppm";
        return path;
    } catch (const std::exception&) {
        error = "The preview destination could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool read_local_text_evidence(const std::filesystem::path& path,
                                           std::vector<std::string>& lines,
                                           std::string& error) {
    if (windows_path_is_remote_or_unknown(path)) {
        error = "Windows network, unknown, and non-local text-evidence locations are not accepted.";
        return false;
    }
    std::string contents;
    [[maybe_unused]] SensitiveTextWiper contents_wiper{contents};
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "A selected text-evidence file could not be opened.";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER file_size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(file, &before) != 0 &&
        (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        GetFileSizeEx(file, &file_size) != 0 && file_size.QuadPart >= 0 &&
        static_cast<unsigned long long>(file_size.QuadPart) <= kMaximumTextEvidenceFileBytes;
    if (!ordinary) {
        CloseHandle(file);
        error = "Each text-evidence file must be an ordinary local file no larger than 1 MiB.";
        return false;
    }
    contents.resize(static_cast<std::size_t>(file_size.QuadPart));
    std::size_t offset = 0U;
    bool read_ok = true;
    while (offset < contents.size()) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, MAXDWORD));
        DWORD read{};
        if (!ReadFile(file, contents.data() + offset, chunk, &read, nullptr) || read == 0U) {
            read_ok = false;
            break;
        }
        offset += read;
    }
    BY_HANDLE_FILE_INFORMATION after{};
    read_ok = read_ok && GetFileInformationByHandle(file, &after) != 0 &&
        before.nFileSizeHigh == after.nFileSizeHigh && before.nFileSizeLow == after.nFileSizeLow &&
        before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    CloseHandle(file);
    if (!read_ok) {
        error = "The selected text-evidence file changed or could not be read completely.";
        return false;
    }
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        error = "A selected text-evidence file could not be opened without following symbolic links.";
        return false;
    }
    struct stat before{};
    const bool ordinary = ::fstat(file, &before) == 0 && S_ISREG(before.st_mode) && before.st_size >= 0 &&
        static_cast<unsigned long long>(before.st_size) <= kMaximumTextEvidenceFileBytes;
    if (!ordinary) {
        ::close(file);
        error = "Each text-evidence file must be an ordinary local file no larger than 1 MiB.";
        return false;
    }
    contents.resize(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    bool read_ok = true;
    while (offset < contents.size()) {
        const auto count = ::read(file, contents.data() + offset, contents.size() - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            read_ok = false;
            break;
        }
        if (count == 0) { read_ok = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    struct stat after{};
    read_ok = read_ok && ::fstat(file, &after) == 0 && before.st_size == after.st_size &&
        before.st_mtime == after.st_mtime && before.st_ino == after.st_ino && before.st_dev == after.st_dev;
    ::close(file);
    if (!read_ok) {
        error = "The selected text-evidence file changed or could not be read completely.";
        return false;
    }
#endif
    if (contents.size() >= 3U && static_cast<unsigned char>(contents[0]) == 0xEFU &&
        static_cast<unsigned char>(contents[1]) == 0xBBU && static_cast<unsigned char>(contents[2]) == 0xBFU) {
        contents.erase(0U, 3U);
    }
    lines.clear();
    std::size_t start = 0U;
    while (start < contents.size()) {
        const auto end = contents.find_first_of("\r\n", start);
        auto line = contents.substr(start, end == std::string::npos ? std::string::npos : end - start);
        lines.push_back(std::move(line));
        if (end == std::string::npos) break;
        start = end + 1U;
        if (contents[end] == '\r' && start < contents.size() && contents[start] == '\n') ++start;
    }
    if (lines.size() > visual::kVisualDifferenceMaximumTextLines) {
        wipe_sensitive_lines(lines);
        lines.clear();
        error = "Text evidence exceeds the 4,096-line comparison limit.";
        return false;
    }
    return true;
}

[[nodiscard]] bool valid_utf8_text(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<std::uint8_t>(text[index]);
        if (first <= 0x7FU) {
            if (first == 0U) return false;
            ++index;
            continue;
        }
        std::size_t continuation_count{};
        std::uint32_t codepoint{};
        if ((first & 0xE0U) == 0xC0U) { continuation_count = 1U; codepoint = first & 0x1FU; }
        else if ((first & 0xF0U) == 0xE0U) { continuation_count = 2U; codepoint = first & 0x0FU; }
        else if ((first & 0xF8U) == 0xF0U) { continuation_count = 3U; codepoint = first & 0x07U; }
        else return false;
        if (continuation_count > text.size() - index - 1U) return false;
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto next = static_cast<std::uint8_t>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) return false;
            codepoint = (codepoint << 6U) | (next & 0x3FU);
        }
        if ((continuation_count == 1U && codepoint < 0x80U) ||
            (continuation_count == 2U && codepoint < 0x800U) ||
            (continuation_count == 3U && codepoint < 0x10000U) ||
            codepoint > 0x10FFFFU || (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) return false;
        index += continuation_count + 1U;
    }
    return true;
}

[[nodiscard]] bool split_pdf_text(std::string& text, std::vector<std::string>& lines) {
    if (text.size() > nudglet::workers::kPdfiumWorkerMaximumTextBytes || !valid_utf8_text(text)) return false;
    lines.clear();
    std::size_t start = 0U;
    while (start < text.size()) {
        const auto end = text.find_first_of("\r\n", start);
        lines.emplace_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (lines.size() > visual::kVisualDifferenceMaximumTextLines) {
            wipe_sensitive_lines(lines);
            lines.clear();
            return false;
        }
        if (end == std::string::npos) break;
        start = end + 1U;
        if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;
    }
    return true;
}

[[nodiscard]] bool windows_path_is_remote_or_unknown(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE &&
           type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_ordinary_local_image(const std::filesystem::path& path,
                                            std::string& error) {
    if (windows_path_is_remote_or_unknown(path)) {
        error = "Windows network, unknown, and non-local drive locations are not accepted. Choose an image on a local drive.";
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
    if (filesystem_error || size == 0U || size > visual::kRasterImageDecoderMaximumInputBytes) {
        error = "Each selected image must be non-empty and no larger than the decoder's 64 MiB input limit.";
        return false;
    }
    return true;
}

[[nodiscard]] bool is_ordinary_local_pdf(const std::filesystem::path& path,
                                          std::size_t& input_bytes,
                                          std::string& error) {
    if (windows_path_is_remote_or_unknown(path)) {
        error = "Windows network, unknown, and non-local drive locations are not accepted. Choose a PDF on a local drive.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary PDF file. Links and special files are not accepted.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size > nudglet::workers::kPdfiumWorkerMaximumInputBytes) {
        error = "Each selected PDF must be non-empty and no larger than 128 MiB.";
        return false;
    }
    input_bytes = static_cast<std::size_t>(size);
    return true;
}

[[nodiscard]] nudglet::OperationResult<LoadedSource> load_pdf_page(
    nudglet::workers::PdfiumWorkerClient& worker,
    nudglet::platform::PrivateTemporaryWorkspace& workspace,
    const std::filesystem::path& path,
    std::uint32_t page_number,
    std::uint32_t dpi,
    std::size_t expected_input_bytes,
    bool extract_embedded_text,
    std::string_view request_id,
    std::stop_token cancellation) {
    using Result = nudglet::OperationResult<LoadedSource>;
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "PDF page rendering was cancelled.");
    }
    const auto inspected = worker.inspect_document(path, std::string(request_id) + "-inspect", cancellation);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&inspected)) return *failure;
    const auto& document = std::get<nudglet::workers::PdfiumDocumentInfo>(inspected);
    if (document.page_count == 0U || document.pages.size() != document.page_count ||
        document.input_bytes == 0U || document.input_bytes > nudglet::workers::kPdfiumWorkerMaximumInputBytes ||
        document.input_bytes != expected_input_bytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected PDF changed or the worker returned incomplete document coverage.");
    }
    if (page_number == 0U || page_number > document.page_count) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Selected PDF page outside available range 1 through " +
                              std::to_string(document.page_count) + ".");
    }
    const auto page_index = page_number - 1U;
    const auto& geometry = document.pages[page_index];
    if (geometry.page_index != page_index || !std::isfinite(geometry.width_points) ||
        !std::isfinite(geometry.height_points) || geometry.width_points <= 0.0 ||
        geometry.height_points <= 0.0) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The PDF worker returned incomplete selected-page geometry.");
    }
    std::vector<std::string> extracted_text_lines;
    [[maybe_unused]] SensitiveLinesWiper extracted_text_wiper{extracted_text_lines};
    bool embedded_text_available = false;
    bool embedded_text_truncated = false;
    if (extract_embedded_text) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "PDF text extraction was cancelled.");
        }
        auto extracted = worker.extract_page_text(path, page_index,
            std::string(request_id) + "-text", cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&extracted)) {
            if (failure->code == nudglet::OperationErrorCode::cancelled) return *failure;
        } else {
            auto& text = std::get<nudglet::workers::PdfiumPageText>(extracted);
            [[maybe_unused]] SensitiveTextWiper text_wiper{text.text_utf8};
            embedded_text_truncated = text.truncated;
            const bool text_response_matches_page = text.page_index == page_index &&
                text.page_count == document.page_count && text.input_bytes == document.input_bytes &&
                text.text_utf8.size() <= nudglet::workers::kPdfiumWorkerMaximumTextBytes;
            if (text_response_matches_page && !text.truncated &&
                split_pdf_text(text.text_utf8, extracted_text_lines)) {
                embedded_text_available = true;
            } else {
                wipe_sensitive_lines(extracted_text_lines);
                extracted_text_lines.clear();
                embedded_text_truncated = true;
            }
        }
    }
    const auto artifact_result = workspace.allocate_file_path(
        nudglet::platform::TemporaryArtifactKind::opaque);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&artifact_result)) return *failure;
    const auto artifact = std::get<std::filesystem::path>(artifact_result);
    const auto rendered = worker.render_page_rgb24(path, page_index, dpi, artifact,
                                                   std::string(request_id) + "-render", cancellation);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&rendered)) return *failure;
    const auto& page = std::get<nudglet::workers::PdfiumRenderedPage>(rendered);
    if (page.page_index != page_index || page.page_count != document.page_count || page.dpi != dpi ||
        page.width_pixels == 0U || page.height_pixels == 0U ||
        page.width_pixels > visual::kVisualDifferenceMaximumDimension ||
        page.height_pixels > visual::kVisualDifferenceMaximumDimension ||
        static_cast<std::size_t>(page.width_pixels) * page.height_pixels >
            visual::kVisualDifferenceMaximumPixelsPerImage ||
        static_cast<std::size_t>(page.width_pixels) > std::numeric_limits<std::size_t>::max() / 3U ||
        page.row_stride_bytes != static_cast<std::size_t>(page.width_pixels) * 3U ||
        page.height_pixels > std::numeric_limits<std::size_t>::max() / page.row_stride_bytes ||
        page.byte_count != page.row_stride_bytes * page.height_pixels ||
        page.byte_count > visual::kVisualDifferenceMaximumOutputBytes || page.artifact_path != artifact) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The PDF worker returned incomplete or out-of-bounds RGB page data.");
    }
    std::error_code filesystem_error;
    const auto artifact_status = std::filesystem::symlink_status(artifact, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(artifact_status) ||
        !std::filesystem::is_regular_file(artifact_status) ||
        std::filesystem::file_size(artifact, filesystem_error) != page.byte_count || filesystem_error) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The bounded PDF page render is incomplete.");
    }
    LoadedSource loaded;
    loaded.width = page.width_pixels;
    loaded.height = page.height_pixels;
    loaded.row_stride = page.row_stride_bytes;
    loaded.rgb24.resize(page.byte_count);
    std::ifstream input(artifact, std::ios::binary);
    if (!input || page.byte_count > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The bounded PDF page render could not be read completely.");
    }
    std::size_t offset = 0U;
    bool complete_read = true;
    while (offset < loaded.rgb24.size()) {
        if (cancellation.stop_requested()) { complete_read = false; break; }
        const auto chunk = std::min<std::size_t>(loaded.rgb24.size() - offset, 1U << 20U);
        input.read(reinterpret_cast<char*>(loaded.rgb24.data() + offset),
                   static_cast<std::streamsize>(chunk));
        const auto read_count = input.gcount();
        if (read_count <= 0 || static_cast<std::size_t>(read_count) != chunk) {
            complete_read = false;
            break;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    complete_read = complete_read && !input.bad() && input.peek() == std::char_traits<char>::eof();
    if (!complete_read || cancellation.stop_requested()) {
        std::fill(loaded.rgb24.begin(), loaded.rgb24.end(), 0U);
        return make_error(cancellation.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                        : nudglet::OperationErrorCode::io_error,
                          cancellation.stop_requested() ? "PDF page rendering was cancelled."
                                                        : "The bounded PDF page render could not be read completely.");
    }
    loaded.coverage = {true, page_number, document.page_count, dpi,
                       geometry.width_points, geometry.height_points,
                       page.width_pixels, page.height_pixels, document.input_bytes};
    loaded.coverage.pdf_text_extraction_attempted = extract_embedded_text;
    loaded.coverage.pdf_text_extraction_available = embedded_text_available;
    loaded.coverage.pdf_text_extraction_truncated = embedded_text_truncated;
    loaded.coverage.pdf_text_line_count = extracted_text_lines.size();
    loaded.pdf_text_lines = std::move(extracted_text_lines);
    return Result{std::move(loaded)};
}

[[nodiscard]] std::string pdf_safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::unsupported:
        return "The isolated PDFium worker is unavailable or does not support this PDF operation.";
    case nudglet::OperationErrorCode::invalid_input:
        return "The PDF page selection or returned page data is outside the supported limits, or the selected page is incomplete.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected local PDF is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "A selected local PDF or private render location could not be accessed.";
    case nudglet::OperationErrorCode::io_error:
        return "A selected PDF page could not be completely rendered or read back.";
    case nudglet::OperationErrorCode::cancelled:
        return "PDF rendering and comparison were cancelled. Incomplete private render files are removed during workspace cleanup.";
    case nudglet::OperationErrorCode::internal_error:
        return "The isolated PDF page comparison stopped after an internal processing error.";
    }
    return "PDF page comparison did not complete.";
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The images, comparison settings, or explicit text evidence are outside the supported limits.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "A selected image could not be read because access was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A selected image could not be read or decoded.";
    case nudglet::OperationErrorCode::cancelled:
        return "Comparison was cancelled. The source images were not changed.";
    case nudglet::OperationErrorCode::unsupported:
        return "An image format or decoder feature is unsupported.";
    case nudglet::OperationErrorCode::internal_error:
        return "Comparison stopped after an internal processing error.";
    }
    return "Comparison did not complete.";
}

[[nodiscard]] bool parse_number(const Fl_Input& input, double& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value,
                                        std::chars_format::general);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(value);
}

template <typename Integer>
[[nodiscard]] bool parse_integer(const Fl_Input& input, Integer& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] std::string format_number(double value, int precision = 4) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::fixed << std::setprecision(precision) << value;
    return output.str();
}

[[nodiscard]] std::string dimensions(std::uint32_t width, std::uint32_t height) {
    return std::to_string(width) + " × " + std::to_string(height) + " px";
}

[[nodiscard]] std::string describe_source(const SourceCoverage& source) {
    if (source.pdf_source) {
        std::string description = "PDF page " + std::to_string(source.page_number) + " of " +
            std::to_string(source.page_count) + ", rendered at " +
            std::to_string(source.render_dpi) + " DPI from " +
            format_number(source.page_width_points, 2) + " × " +
            format_number(source.page_height_points, 2) + " pt to " +
            dimensions(source.raster_width, source.raster_height) +
            "; local PDF size " + std::to_string(source.input_bytes) + " bytes. Only the selected page raster and optional selected-page text evidence were compared; annotations and attachments were not examined.";
        if (source.pdf_text_extraction_attempted) {
            description.append(" Embedded text extraction: ")
                .append(source.pdf_text_extraction_available ? "complete" : "unavailable/incomplete")
                .append(" (").append(std::to_string(source.pdf_text_line_count)).append(" lines");
            if (source.pdf_text_extraction_truncated) description.append(", truncated or outside text bounds");
            description.append(").");
            if (source.pdf_text_extraction_available)
                description.append(" Embedded text may include invisible or out-of-crop content; it is not OCR.");
        } else {
            description.append(" Embedded text was not extracted for this source.");
        }
        return description;
    }
    return "Local raster image " + dimensions(source.raster_width, source.raster_height) +
        "; source size " + std::to_string(source.input_bytes) +
        " bytes. Animated input is represented by the decoder's first frame.";
}

[[nodiscard]] std::string region_label(const visual::VisualDifferenceRegionMetric& region) {
    return "Row " + std::to_string(region.row + 1U) + ", column " +
        std::to_string(region.column + 1U) + " — " +
        format_number(region.differing_pixel_fraction * 100.0, 1) + "% above threshold";
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 18, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(10);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, text);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Input* make_input(int x, int y, int width, const char* initial,
                                   int maximum_size = 24) {
    auto* input = new Fl_Input(x, y, width, 25);
    input->value(initial);
    input->maximum_size(maximum_size);
    input->textsize(11);
    return input;
}

[[nodiscard]] Fl_Choice* make_choice(int x, int y, int width,
                                     std::initializer_list<const char*> labels) {
    auto* choice = new Fl_Choice(x, y, width, 25);
    for (const auto* label : labels) choice->add(label);
    choice->value(0);
    choice->textsize(11);
    return choice;
}

[[nodiscard]] bool same_existing_file(const std::filesystem::path& first,
                                      const std::filesystem::path& second) {
    std::error_code error;
    return std::filesystem::equivalent(first, second, error) && !error;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_report_path(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export reviewed pixel-comparison report");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("Text report\t*.txt");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local save dialog could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The report destination exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a report path with a filename.";
            return std::nullopt;
        }
        if (path.extension().empty()) path += ".txt";
        return path;
    } catch (const std::exception&) {
        error = "The report destination could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string make_report_text(const RunResult& result) {
    const auto& report = result.report;
    const auto& metadata = report.metadata;
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << "Nudglet Visual Difference & Alignment\n"
           << "Schema version: 4\n"
           << "Review required: " << (metadata.review_recommended ? "yes" : "no") << "\n"
           << "Reference dimensions: " << metadata.reference_width << 'x' << metadata.reference_height << " px\n"
           << "Comparison dimensions: " << metadata.comparison_width << 'x' << metadata.comparison_height << " px\n"
           << "Reference source coverage: " << describe_source(result.reference_source) << "\n"
           << "Comparison source coverage: " << describe_source(result.comparison_source) << "\n"
           << "Alignment mode: " << visual::to_string(metadata.alignment_mode) << "\n"
           << "Applied transform (xx, xy, x-offset, yx, yy, y-offset): "
           << format_number(metadata.applied_alignment.xx, 6) << ", "
           << format_number(metadata.applied_alignment.xy, 6) << ", "
           << format_number(metadata.applied_alignment.x_offset, 6) << ", "
           << format_number(metadata.applied_alignment.yx, 6) << ", "
           << format_number(metadata.applied_alignment.yy, 6) << ", "
           << format_number(metadata.applied_alignment.y_offset, 6) << "\n";
    if (metadata.estimated_translation_x && metadata.estimated_translation_y)
        output << "Estimated translation: " << *metadata.estimated_translation_x << ", "
               << *metadata.estimated_translation_y << " px\n";
    if (metadata.alignment_confidence)
        output << "Alignment confidence: " << format_number(*metadata.alignment_confidence, 5) << "\n";
    output << "Alignment applied: " << (metadata.alignment_applied ? "yes" : "no") << "\n"
           << "Alignment review required: " << (metadata.alignment_review_required ? "yes" : "no") << "\n"
           << "Compared pixels: " << metadata.compared_pixels << " / " << metadata.total_reference_pixels << "\n"
           << "Uncovered reference pixels: " << metadata.uncovered_pixels << "\n"
           << "Comparison coverage: " << format_number(metadata.comparison_coverage_fraction * 100.0, 4) << "%\n"
           << "Mean absolute RGB channel difference: " << format_number(metadata.mean_absolute_difference, 4) << " / 255\n"
           << "Pixels above configured threshold: " << format_number(metadata.differing_pixel_fraction * 100.0, 4) << "%\n"
           << "Maximum absolute RGB channel difference: " << static_cast<unsigned>(metadata.maximum_absolute_difference) << " / 255\n"
           << "Luminance SSIM-style local similarity: " << format_number(metadata.luminance_ssim_similarity, 5) << " / 1\n"
           << "Luminance SSIM-style local difference: " << format_number(metadata.luminance_ssim_difference, 5) << " / 1\n"
           << "Preview: " << result.preview_label << " (not exported)\n"
           << "Pixel threshold: " << static_cast<unsigned>(result.options.pixel_difference_threshold) << " / 255\n"
           << "Translation search bound: " << result.options.maximum_translation_pixels << " px\n"
           << "Minimum alignment confidence: " << format_number(result.options.minimum_alignment_confidence, 5) << "\n"
           << "Region grid: " << result.options.region_columns << " columns x " << result.options.region_rows << " rows\n"
           << "Overlay comparison opacity: " << format_number(result.options.overlay_comparison_opacity, 5) << "\n"
           << "Foreground structure comparison performed: " << (metadata.structural_comparison_performed ? "yes" : "no") << "\n"
           << "Structural samples: " << metadata.structural_compared_pixels << "\n"
           << "Foreground thresholds (reference, comparison): "
           << static_cast<unsigned>(metadata.reference_foreground_threshold) << ", "
           << static_cast<unsigned>(metadata.comparison_foreground_threshold) << " / 255\n"
           << "Foreground fractions (reference, comparison): "
           << format_number(metadata.reference_foreground_fraction, 5) << ", "
           << format_number(metadata.comparison_foreground_fraction, 5) << "\n"
           << "16x16 foreground occupancy similarity: " << format_number(metadata.occupancy_grid_similarity, 5) << "\n"
           << "Row and column projection similarity: " << format_number(metadata.row_projection_similarity, 5)
           << ", " << format_number(metadata.column_projection_similarity, 5) << "\n"
           << "Text evidence source: "
           << (result.text_evidence_source == TextEvidenceSource::caller_supplied ? "caller-supplied UTF-8 files" :
               result.text_evidence_source == TextEvidenceSource::embedded_pdf ? "selected-page embedded PDF text" : "none")
           << "\n"
           << "Text evidence available on both sides: " << (metadata.text_metrics.evidence_available ? "yes" : "no") << "\n"
           << "Exact normalized text-line sequence match: " << (metadata.text_metrics.exact_text_match ? "yes" : "no") << "\n"
           << "Text lines (reference, comparison, matched, removed, added): "
           << metadata.text_metrics.reference_line_count << ", " << metadata.text_metrics.comparison_line_count << ", "
           << metadata.text_metrics.matched_line_count << ", " << metadata.text_metrics.removed_line_count << ", "
           << metadata.text_metrics.added_line_count << "\n"
           << "Semantic comparison performed: no\n\n"
           << "Region metrics (row, column, compared pixels, mean difference, fraction above threshold, maximum difference):\n";
    for (const auto& region : report.regions) {
        output << region.row + 1U << ", " << region.column + 1U << ", " << region.compared_pixels << ", "
               << format_number(region.mean_absolute_difference, 4) << ", "
               << format_number(region.differing_pixel_fraction * 100.0, 4) << "%, "
               << static_cast<unsigned>(region.maximum_absolute_difference) << "\n";
    }
    output << "\nThe luminance SSIM-style value averages 8x8 spatial windows using local luminance means, variances, and covariance; it is a bounded image metric, not a validated human-perception score. Foreground structure means Otsu-thresholded ink occupancy over a 16x16 grid and 64-bin row/column projections; it does not identify document objects or prove layout equivalence. Text evidence is compared line by line after trimming and collapsing ASCII horizontal whitespace; selected-page PDF text may include invisible or out-of-crop content, and no OCR, Unicode canonicalization, or semantic interpretation is performed. Pixel and structural metrics are review evidence only. Source paths, text contents, and source pixels are not included.\n";
    auto text = output.str();
    if (text.size() > kMaximumReportBytes) text.resize(kMaximumReportBytes);
    return text;
}

[[nodiscard]] bool write_new_report(const std::filesystem::path& destination,
                                    std::string_view contents,
                                    std::string& error) {
    if (contents.empty() || contents.size() > kMaximumReportBytes) {
        error = "The report exceeds the supported export limit.";
        return false;
    }
#if defined(_WIN32)
    if (windows_path_is_remote_or_unknown(destination)) {
        error = "Windows network, unknown, and non-local report destinations are not accepted.";
        return false;
    }
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "The report destination already exists. Choose a new file name; existing files are never replaced."
            : "The report could not be created on the selected local destination.";
        return false;
    }
    bool success = false;
    DWORD written{};
    if (contents.size() <= static_cast<std::size_t>(MAXDWORD) &&
        WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr) &&
        written == contents.size() && FlushFileBuffers(file) &&
           SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN)) {
        std::string verification(contents.size(), '\0');
        DWORD read{};
        success = ReadFile(file, verification.data(), static_cast<DWORD>(verification.size()), &read, nullptr) &&
                  read == verification.size() && verification == contents;
    }
    CloseHandle(file);
    if (!success) {
        const bool removed = DeleteFileW(destination.c_str()) != 0;
        error = removed ? "The report could not be fully written and verified; the incomplete file was removed."
                        : "The report could not be verified and cleanup of the incomplete file failed.";
        return false;
    }
    return true;
#else
    std::error_code path_error;
    const auto parent = std::filesystem::canonical(destination.parent_path().empty()
        ? std::filesystem::current_path(path_error) : destination.parent_path(), path_error);
    if (path_error || parent.empty()) {
        error = "The report directory could not be resolved as an existing local directory.";
        return false;
    }
    const auto resolved = parent / destination.filename();
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (directory < 0) {
        error = "The report directory could not be opened without following symbolic links.";
        return false;
    }
    const auto filename = resolved.filename().string();
    if (filename.empty() || filename == "." || filename == "..") {
        ::close(directory);
        error = "Choose a report file name.";
        return false;
    }
    const int file = ::openat(directory, filename.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) {
        ::close(directory);
        error = errno == EEXIST
            ? "The report destination already exists. Choose a new file name; existing files are never replaced."
            : "The report could not be created on the selected local destination.";
        return false;
    }
    std::size_t offset = 0U;
    bool success = true;
    while (offset < contents.size()) {
        const auto count = ::write(file, contents.data() + offset, contents.size() - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            success = false;
            break;
        }
        if (count == 0) { success = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    if (success && ::fsync(file) != 0) success = false;
    if (success && ::lseek(file, 0, SEEK_SET) < 0) success = false;
    std::string verification;
    if (success) {
        verification.resize(contents.size());
        offset = 0U;
        while (offset < verification.size()) {
            const auto count = ::read(file, verification.data() + offset, verification.size() - offset);
            if (count < 0) {
                if (errno == EINTR) continue;
                success = false;
                break;
            }
            if (count == 0) { success = false; break; }
            offset += static_cast<std::size_t>(count);
        }
        success = success && verification == contents;
    }
    ::close(file);
    if (!success) {
        const bool removed = ::unlinkat(directory, filename.c_str(), 0) == 0;
        ::close(directory);
        error = removed ? "The report could not be fully written and verified; the incomplete file was removed."
                        : "The report could not be verified and cleanup of the incomplete file failed.";
        return false;
    }
    ::close(directory);
    return true;
#endif
}

} // namespace

class VisualDifferenceAlignmentWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        preview_box_->image(nullptr);
        preview_image_.reset();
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

    static void input_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_report();
    }

    static void view_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || !self->result_) return;
        self->page_number_ = 0U;
        self->render_rows();
    }

    static void row_selected(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_row();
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
        const int left = x + 20;
        const int full = std::max(240, width - 40);
        const int gap = 7;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Visual Difference & Alignment");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 15, full, 40,
            "Compare local images or selected local PDF pages using bounded RGB values, alignment, foreground layout profiles, and optional text evidence. When both sources are PDFs, selected-page embedded text is compared when available; this is not OCR or semantic analysis.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        const int picker_width = std::max(150, (full - 3 * gap) / 2);
        reference_button_ = make_button(left, y + 59, picker_width, "Choose reference image...", true);
        reference_status_ = new Fl_Box(left + picker_width + gap, y + 64, std::max(30, (full - 3 * gap) / 2), 20,
            "No reference selected");
        reference_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        reference_status_->labelsize(10);
        comparison_button_ = make_button(left + picker_width + 2 * gap + std::max(30, (full - 3 * gap) / 2),
                                         y + 59, picker_width, "Choose comparison image...", true);
        comparison_status_ = new Fl_Box(left + 2 * (picker_width + gap) + 5, y + 64,
            std::max(30, full - 2 * (picker_width + gap) - 5), 20, "No comparison selected");
        comparison_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        comparison_status_->labelsize(10);

        reference_button_ = reference_button_;
        const int chooser_half = (full - gap) / 2;
        reference_button_->resize(left, y + 59, chooser_half, 30);
        comparison_button_->resize(left + chooser_half + gap, y + 59, chooser_half, 30);
        reference_status_->resize(left, y + 90, chooser_half, 18);
        comparison_status_->resize(left + chooser_half + gap, y + 90, chooser_half, 18);

        const int pdf_half = (full - gap) / 2;
        const int pdf_caption_y = y + 111;
        const int pdf_controls_y = y + 130;
        const int reference_pdf_page_x = left + pdf_half - 72;
        const int comparison_pdf_x = left + pdf_half + gap;
        const int comparison_pdf_page_x = comparison_pdf_x + pdf_half - 72;
        make_caption(left, pdf_caption_y, pdf_half, "Reference PDF page");
        make_caption(comparison_pdf_x, pdf_caption_y, pdf_half, "Comparison PDF page");
        reference_pdf_button_ = make_button(left, pdf_controls_y, pdf_half - 80,
                                            "Choose reference PDF...", true);
        reference_pdf_page_ = make_input(reference_pdf_page_x, pdf_controls_y, 65, "1", 6);
        reference_pdf_page_->tooltip("One-based page number; used when a reference PDF is selected.");
        reference_pdf_page_->callback(input_changed, this);
        comparison_pdf_button_ = make_button(comparison_pdf_x, pdf_controls_y, pdf_half - 80,
                                             "Choose comparison PDF...", true);
        comparison_pdf_page_ = make_input(comparison_pdf_page_x, pdf_controls_y, 65, "1", 6);
        comparison_pdf_page_->tooltip("One-based page number; used when a comparison PDF is selected.");
        comparison_pdf_page_->callback(input_changed, this);
        make_caption(left, y + 162, 86, "PDF render DPI");
        pdf_dpi_ = make_input(left + 89, y + 162, 62, "144", 4);
        pdf_dpi_->tooltip("PDF page rendering is limited to 36–600 DPI, 8,192 pixels per axis, and 16 million pixels.");
        pdf_dpi_->callback(input_changed, this);
        auto* pdf_note = new Fl_Box(left + 160, y + 162, std::max(160, full - 160), 25,
            "PDFs render through the separately installed isolated PDFium worker, which may also extract selected-page text. Unsupported or incomplete pages are refused. Embedded text can include invisible or out-of-crop content.");
        pdf_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        pdf_note->labelsize(9);

        const int row1_y = y + 197;
        const std::array<int, 5U> widths{{150, 150, 76, 76, 90}};
        std::array<int, 5U> positions{};
        int cursor = left;
        for (std::size_t index = 0U; index < widths.size(); ++index) {
            positions[index] = cursor;
            cursor += widths[index] + gap;
        }
        make_caption(positions[0], row1_y, widths[0], "Alignment");
        alignment_choice_ = make_choice(positions[0], row1_y + 18, widths[0],
            {"Identity", "Estimate translation", "Supplied affine"});
        alignment_choice_->tooltip("Identity compares the same coordinates. Translation estimation is bounded. Supplied affine maps reference coordinates into the comparison image.");
        alignment_choice_->callback(input_changed, this);
        make_caption(positions[1], row1_y, widths[1], "Preview");
        preview_choice_ = make_choice(positions[1], row1_y + 18, widths[1],
            {"Difference heatmap", "Overlay", "Aligned comparison"});
        preview_choice_->tooltip("Aligned comparison uses the core's sampled comparison preview with full comparison opacity; it does not persist an aligned image.");
        preview_choice_->callback(input_changed, this);
        make_caption(positions[2], row1_y, widths[2], "Max shift px");
        maximum_shift_ = make_input(positions[2], row1_y + 18, widths[2], "128", 5);
        maximum_shift_->callback(input_changed, this);
        make_caption(positions[3], row1_y, widths[3], "Pixel threshold");
        threshold_ = make_input(positions[3], row1_y + 18, widths[3], "20", 3);
        threshold_->callback(input_changed, this);
        make_caption(positions[4], row1_y, widths[4], "Min confidence");
        confidence_ = make_input(positions[4], row1_y + 18, widths[4], "0.65", 8);
        confidence_->callback(input_changed, this);

        const int row2_y = row1_y + 49;
        const int small_width = 72;
        make_caption(left, row2_y, small_width, "Grid columns");
        columns_ = make_input(left, row2_y + 18, small_width, "8", 2);
        columns_->callback(input_changed, this);
        make_caption(left + small_width + gap, row2_y, small_width, "Grid rows");
        rows_ = make_input(left + small_width + gap, row2_y + 18, small_width, "8", 2);
        rows_->callback(input_changed, this);
        make_caption(left + 2 * (small_width + gap), row2_y, small_width + 20, "Overlay opacity");
        opacity_ = make_input(left + 2 * (small_width + gap), row2_y + 18, small_width + 20, "0.50", 8);
        opacity_->callback(input_changed, this);

        const int affine_start = left + 3 * (small_width + gap) + 22;
        const int affine_gap = 5;
        const int affine_width = std::max(54, (left + full - affine_start - 5 * affine_gap) / 6);
        const std::array<const char*, 6U> affine_labels{{"xx", "xy", "x offset", "yx", "yy", "y offset"}};
        const std::array<const char*, 6U> affine_defaults{{"1", "0", "0", "0", "1", "0"}};
        std::array<Fl_Input**, 6U> affine_inputs{{&affine_.xx, &affine_.xy, &affine_.x_offset,
            &affine_.yx, &affine_.yy, &affine_.y_offset}};
        for (std::size_t index = 0U; index < affine_inputs.size(); ++index) {
            const int field_x = affine_start + static_cast<int>(index) * (affine_width + affine_gap);
            make_caption(field_x, row2_y, affine_width, affine_labels[index]);
            *affine_inputs[index] = make_input(field_x, row2_y + 18, affine_width, affine_defaults[index], 24);
            (*affine_inputs[index])->callback(input_changed, this);
        }

        const int actions_y = row2_y + 51;
        compare_button_ = make_button(left, actions_y, 160, "Compare sources", true);
        cancel_button_ = make_button(left + 168, actions_y, 82, "Cancel");
        cancel_button_->deactivate();
        clear_button_ = make_button(left + 258, actions_y, 76, "Clear");
        export_button_ = make_button(left + 342, actions_y, 118, "Export report...");
        export_button_->deactivate();
        reference_text_button_ = make_button(left + 470, actions_y, 150, "Reference text...");
        comparison_text_button_ = make_button(left + 627, actions_y, 150, "Comparison text...");
        export_preview_button_ = make_button(left + 784, actions_y, 137, "Export preview...");
        export_preview_button_->deactivate();
        auto* limits = new Fl_Box(left + 928, actions_y - 3, std::max(100, full - 928), 35,
            "PPM preview and text report exports create new files only. No uploads or source edits.");
        limits->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        limits->labelsize(9);

        const int status_y = actions_y + 35;
        status_ = new Fl_Box(left, status_y, full, 23, "Choose two local images or PDF pages to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int work_y = status_y + 26;
        const int footer_y = y + height - 42;
        const int work_height = std::max(150, footer_y - work_y - 4);
        const int preview_width = std::max(180, full * 2 / 5);
        preview_box_ = new Fl_Box(left, work_y, preview_width, work_height / 2, "Preview appears after comparison");
        preview_box_->box(FL_DOWN_BOX);
        preview_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        preview_box_->labelsize(11);
        summary_ = new Fl_Multiline_Output(left + preview_width + gap, work_y,
            std::max(120, full - preview_width - gap), work_height / 2,
            "No comparison has been run. Preview and findings are created in memory only until you explicitly export a text report.");
        summary_->readonly(true);
        summary_->textsize(10);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        const int result_y = work_y + work_height / 2 + 8;
        const int result_height = std::max(70, footer_y - result_y - 30);
        view_choice_ = make_choice(left, result_y - 22, 150, {"Findings", "Region metrics"});
        view_choice_->callback(view_changed, this);
        rows_browser_ = new Fl_Browser(left, result_y, std::max(180, full / 3), result_height);
        rows_browser_->type(FL_HOLD_BROWSER);
        rows_browser_->textsize(10);
        rows_browser_->callback(row_selected, this);
        detail_ = new Fl_Multiline_Output(left + std::max(180, full / 3) + gap, result_y,
            std::max(120, full - std::max(180, full / 3) - gap), result_height,
            "Choose Findings or Region metrics after comparing images.");
        detail_->readonly(true);
        detail_->textsize(10);
        detail_->color(fl_rgb_color(248U, 249U, 250U));

        previous_page_ = make_button(left, footer_y - 26, 84, "Previous");
        page_label_ = new Fl_Box(left + 91, footer_y - 26, 120, 26, "Page 0 of 0");
        page_label_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        page_label_->labelsize(10);
        next_page_ = make_button(left + 218, footer_y - 26, 84, "Next");
        previous_page_->deactivate();
        next_page_->deactivate();

        bind(reference_button_, Action::choose_reference, 0U);
        bind(comparison_button_, Action::choose_comparison, 1U);
        bind(compare_button_, Action::compare, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(clear_button_, Action::clear, 4U);
        bind(previous_page_, Action::previous_page, 5U);
        bind(next_page_, Action::next_page, 6U);
        bind(export_button_, Action::export_report, 7U);
        bind(reference_text_button_, Action::choose_reference_text, 8U);
        bind(comparison_text_button_, Action::choose_comparison_text, 9U);
        bind(export_preview_button_, Action::export_preview, 10U);
        bind(reference_pdf_button_, Action::choose_reference_pdf, 11U);
        bind(comparison_pdf_button_, Action::choose_comparison_pdf, 12U);

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view message) {
        const std::string bounded(message.substr(0U, 1024U));
        status_->copy_label(bounded.c_str());
    }

    void set_busy(bool value) {
        busy_ = value;
        if (busy_) {
            reference_button_->deactivate();
            comparison_button_->deactivate();
            reference_pdf_button_->deactivate();
            comparison_pdf_button_->deactivate();
            reference_pdf_page_->deactivate();
            comparison_pdf_page_->deactivate();
            pdf_dpi_->deactivate();
            reference_text_button_->deactivate();
            comparison_text_button_->deactivate();
            compare_button_->deactivate();
            clear_button_->deactivate();
            export_button_->deactivate();
            export_preview_button_->deactivate();
            cancel_button_->activate();
        } else {
            reference_button_->activate();
            comparison_button_->activate();
            reference_pdf_button_->activate();
            comparison_pdf_button_->activate();
            reference_pdf_page_->activate();
            comparison_pdf_page_->activate();
            pdf_dpi_->activate();
            reference_text_button_->activate();
            comparison_text_button_->activate();
            compare_button_->activate();
            clear_button_->activate();
            cancel_button_->deactivate();
            if (result_) {
                export_button_->activate();
                export_preview_button_->activate();
            }
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_reference: choose_image_for(true); break;
        case Action::choose_comparison: choose_image_for(false); break;
        case Action::choose_reference_text: choose_text_for(true); break;
        case Action::choose_comparison_text: choose_text_for(false); break;
        case Action::choose_reference_pdf: choose_pdf_for(true); break;
        case Action::choose_comparison_pdf: choose_pdf_for(false); break;
        case Action::compare: start_comparison(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The source images remain unchanged.");
            }
            break;
        case Action::clear:
            clear_result();
            reference_path_.reset();
            comparison_path_.reset();
            reference_is_pdf_ = false;
            comparison_is_pdf_ = false;
            reference_text_path_.reset();
            comparison_text_path_.reset();
            reference_pdf_page_->value("1");
            comparison_pdf_page_->value("1");
            pdf_dpi_->value("144");
            reference_status_->copy_label("No reference selected");
            comparison_status_->copy_label("No comparison selected");
            reference_pdf_button_->copy_label("Choose reference PDF...");
            comparison_pdf_button_->copy_label("Choose comparison PDF...");
            reference_text_button_->copy_label("Reference text...");
            comparison_text_button_->copy_label("Comparison text...");
            set_status("Selections and results cleared. No source files were changed.");
            break;
        case Action::previous_page:
            if (page_number_ > 0U) { --page_number_; render_rows(); }
            break;
        case Action::next_page:
            if (page_number_ + 1U < page_count()) { ++page_number_; render_rows(); }
            break;
        case Action::export_report: export_report(); break;
        case Action::export_preview: export_preview(); break;
        }
    }

    void choose_image_for(bool reference) {
        if (busy_) return;
        std::string error;
        const auto selected = choose_image(error, reference);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        if (!is_ordinary_local_image(*selected, error)) { set_status(error); return; }
        if (reference) {
            reference_path_ = *selected;
            reference_is_pdf_ = false;
            reference_status_->copy_label("Reference selected: local raster image (name/path hidden)");
            reference_pdf_button_->copy_label("Choose reference PDF...");
        } else {
            comparison_path_ = *selected;
            comparison_is_pdf_ = false;
            comparison_status_->copy_label("Comparison selected: local raster image (name/path hidden)");
            comparison_pdf_button_->copy_label("Choose comparison PDF...");
        }
        clear_result();
        set_status("The selected ordinary image will be read locally when comparison starts.");
    }

    void choose_pdf_for(bool reference) {
        if (busy_) return;
        std::string error;
        const auto selected = choose_pdf(error, reference);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        std::size_t input_bytes{};
        if (!is_ordinary_local_pdf(*selected, input_bytes, error)) { set_status(error); return; }
        (void)input_bytes;
        if (reference) {
            reference_path_ = *selected;
            reference_is_pdf_ = true;
            reference_status_->copy_label("Reference selected: local PDF (name/path hidden)");
            reference_pdf_button_->copy_label("Reference PDF selected");
        } else {
            comparison_path_ = *selected;
            comparison_is_pdf_ = true;
            comparison_status_->copy_label("Comparison selected: local PDF (name/path hidden)");
            comparison_pdf_button_->copy_label("Comparison PDF selected");
        }
        clear_result();
        set_status("The selected local PDF page will be rendered by the isolated PDFium worker.");
    }

    void choose_text_for(bool reference) {
        if (busy_) return;
        std::string error;
        const auto selected = choose_text_evidence(error, reference);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        std::vector<std::string> lines;
        [[maybe_unused]] SensitiveLinesWiper lines_wiper{lines};
        if (!read_local_text_evidence(*selected, lines, error)) { set_status(error); return; }
        if (reference) {
            reference_text_path_ = *selected;
            reference_text_button_->copy_label("Reference text selected");
        } else {
            comparison_text_path_ = *selected;
            comparison_text_button_->copy_label("Comparison text selected");
        }
        clear_result();
        set_status("Explicit local text evidence selected. File names and text contents stay hidden.");
    }

    void invalidate_report() {
        if (!result_) return;
        clear_result();
        set_status("Options changed. Run comparison again to refresh the preview and measurements.");
    }

    void clear_result() {
        preview_box_->image(nullptr);
        preview_image_.reset();
        result_.reset();
        findings_.clear();
        page_number_ = 0U;
        rows_browser_->clear();
        summary_->value("No current report. Previews stay in memory until you export a new PPM file. Selected source files remain unchanged.");
        detail_->value("Run a new comparison, then select a finding or region metric.");
        view_choice_->value(0);
        export_button_->deactivate();
        export_preview_button_->deactivate();
        update_page_controls();
        preview_box_->label("Preview appears after comparison");
        preview_box_->redraw();
    }

    [[nodiscard]] bool collect_options(visual::VisualDifferenceOptions& options,
                                       visual::VisualDifferencePreviewMode& requested_preview,
                                       std::string& error) const {
        int max_shift{};
        unsigned threshold{};
        std::size_t columns{};
        std::size_t rows{};
        double confidence{};
        double opacity{};
        if (!parse_integer(*maximum_shift_, max_shift) || max_shift < 0 ||
            max_shift > visual::kVisualDifferenceMaximumTranslation) {
            error = "Maximum translation must be a whole number from 0 through 512 pixels.";
            return false;
        }
        if (!parse_integer(*threshold_, threshold) || threshold > 255U) {
            error = "Pixel threshold must be a whole number from 0 through 255.";
            return false;
        }
        if (!parse_integer(*columns_, columns) || columns == 0U || columns > visual::kVisualDifferenceMaximumRegionAxis ||
            !parse_integer(*rows_, rows) || rows == 0U || rows > visual::kVisualDifferenceMaximumRegionAxis) {
            error = "Region grid rows and columns must each be whole numbers from 1 through 32.";
            return false;
        }
        if (!parse_number(*confidence_, confidence) || confidence < 0.0 || confidence > 1.0) {
            error = "Minimum alignment confidence must be a number from 0 through 1.";
            return false;
        }
        if (!parse_number(*opacity_, opacity) || opacity < 0.0 || opacity > 1.0) {
            error = "Overlay opacity must be a number from 0 through 1.";
            return false;
        }
        options.maximum_translation_pixels = max_shift;
        options.pixel_difference_threshold = static_cast<std::uint8_t>(threshold);
        options.region_columns = columns;
        options.region_rows = rows;
        options.minimum_alignment_confidence = confidence;
        options.overlay_comparison_opacity = opacity;

        switch (alignment_choice_->value()) {
        case 1: options.alignment_mode = visual::VisualDifferenceAlignmentMode::estimate_translation; break;
        case 2: {
            options.alignment_mode = visual::VisualDifferenceAlignmentMode::supplied_affine;
            std::array<double, 6U> values{};
            const std::array<const Fl_Input*, 6U> inputs{{affine_.xx, affine_.xy, affine_.x_offset,
                affine_.yx, affine_.yy, affine_.y_offset}};
            for (std::size_t i = 0U; i < inputs.size(); ++i) {
                if (inputs[i] == nullptr || !parse_number(*inputs[i], values[i])) {
                    error = "Enter finite numeric values for all six supplied affine transform fields.";
                    return false;
                }
            }
            options.supplied_alignment = {values[0], values[1], values[2], values[3], values[4], values[5]};
            break;
        }
        default: options.alignment_mode = visual::VisualDifferenceAlignmentMode::identity; break;
        }
        switch (preview_choice_->value()) {
        case 1:
            requested_preview = visual::VisualDifferencePreviewMode::overlay;
            options.preview_mode = visual::VisualDifferencePreviewMode::overlay;
            break;
        case 2:
            requested_preview = visual::VisualDifferencePreviewMode::overlay;
            options.preview_mode = visual::VisualDifferencePreviewMode::overlay;
            options.overlay_comparison_opacity = 1.0;
            break;
        default:
            requested_preview = visual::VisualDifferencePreviewMode::difference_heatmap;
            options.preview_mode = visual::VisualDifferencePreviewMode::difference_heatmap;
            break;
        }
        return true;
    }

    void start_comparison() {
        if (busy_) return;
        if (!reference_path_ || !comparison_path_) {
            set_status("Choose both a local image or PDF source for comparison.");
            return;
        }
        std::string error;
        std::size_t reference_input_bytes{};
        std::size_t comparison_input_bytes{};
        const bool reference_valid = reference_is_pdf_
            ? is_ordinary_local_pdf(*reference_path_, reference_input_bytes, error)
            : is_ordinary_local_image(*reference_path_, error);
        if (reference_valid && !reference_is_pdf_) {
            std::error_code filesystem_error;
            const auto size = std::filesystem::file_size(*reference_path_, filesystem_error);
            if (filesystem_error) {
                error = "The selected local reference image is no longer available.";
            } else {
                reference_input_bytes = static_cast<std::size_t>(size);
            }
        }
        const bool comparison_valid = error.empty() && (comparison_is_pdf_
            ? is_ordinary_local_pdf(*comparison_path_, comparison_input_bytes, error)
            : is_ordinary_local_image(*comparison_path_, error));
        if (comparison_valid && !comparison_is_pdf_) {
            std::error_code filesystem_error;
            const auto size = std::filesystem::file_size(*comparison_path_, filesystem_error);
            if (filesystem_error) {
                error = "The selected local comparison image is no longer available.";
            } else {
                comparison_input_bytes = static_cast<std::size_t>(size);
            }
        }
        if (!reference_valid || !comparison_valid || !error.empty()) {
            set_status(error);
            return;
        }
        if (reference_input_bytes > visual::kVisualDifferenceMaximumInputBytes ||
            comparison_input_bytes > visual::kVisualDifferenceMaximumInputBytes - reference_input_bytes) {
            set_status("The combined selected local source files exceed the 128 MiB input limit.");
            return;
        }
        std::uint32_t reference_page_number = 1U;
        std::uint32_t comparison_page_number = 1U;
        std::uint32_t render_dpi = kDefaultPdfRenderDpi;
        if (reference_is_pdf_ &&
            (!parse_integer(*reference_pdf_page_, reference_page_number) || reference_page_number == 0U ||
             reference_page_number > nudglet::workers::kPdfiumWorkerMaximumPages)) {
            set_status("Enter a one-based reference PDF page from 1 through 1,000.");
            return;
        }
        if (comparison_is_pdf_ &&
            (!parse_integer(*comparison_pdf_page_, comparison_page_number) || comparison_page_number == 0U ||
             comparison_page_number > nudglet::workers::kPdfiumWorkerMaximumPages)) {
            set_status("Enter a one-based comparison PDF page from 1 through 1,000.");
            return;
        }
        if ((reference_is_pdf_ || comparison_is_pdf_) &&
            (!parse_integer(*pdf_dpi_, render_dpi) || render_dpi < nudglet::workers::kPdfiumWorkerMinimumDpi ||
             render_dpi > nudglet::workers::kPdfiumWorkerMaximumDpi)) {
            set_status("Enter a PDF render resolution from 36 through 600 DPI.");
            return;
        }
        visual::VisualDifferenceOptions options;
        visual::VisualDifferencePreviewMode preview_mode{};
        if (!collect_options(options, preview_mode, error)) { set_status(error); return; }

        const bool has_reference_text = reference_text_path_.has_value();
        const bool has_comparison_text = comparison_text_path_.has_value();
        if (has_reference_text != has_comparison_text) {
            set_status("Choose both local text-evidence files or clear both before comparing.");
            return;
        }
        std::vector<std::string> reference_text_lines;
        std::vector<std::string> comparison_text_lines;
        [[maybe_unused]] SensitiveLinesWiper reference_text_wiper{reference_text_lines};
        [[maybe_unused]] SensitiveLinesWiper comparison_text_wiper{comparison_text_lines};
        if (has_reference_text) {
            if (same_existing_file(*reference_text_path_, *reference_path_) ||
                same_existing_file(*reference_text_path_, *comparison_path_) ||
                same_existing_file(*comparison_text_path_, *reference_path_) ||
                same_existing_file(*comparison_text_path_, *comparison_path_)) {
                set_status("Text evidence must use separate local text files, not either selected image.");
                return;
            }
            if (!read_local_text_evidence(*reference_text_path_, reference_text_lines, error) ||
                !read_local_text_evidence(*comparison_text_path_, comparison_text_lines, error)) {
                set_status(error);
                return;
            }
        }

        const auto reference_path = *reference_path_;
        const auto comparison_path = *comparison_path_;
        const bool reference_is_pdf = reference_is_pdf_;
        const bool comparison_is_pdf = comparison_is_pdf_;
        const bool has_pdf_source = reference_is_pdf || comparison_is_pdf;
        const bool extract_embedded_pdf_text = !has_reference_text && reference_is_pdf && comparison_is_pdf;
        const auto preview_label = preview_choice_->value() == 1 ? std::string("overlay") :
            preview_choice_->value() == 2 ? std::string("aligned comparison") : std::string("difference heatmap");
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        clear_result();
        set_busy(true);
        set_status(extract_embedded_pdf_text
            ? "Rendering selected PDF pages and extracting bounded embedded text in the isolated worker, then comparing pixels and structure."
            : has_pdf_source
                ? "Rendering the selected PDF pages in the isolated worker, then comparing bounded RGB pixels and structure."
                : "Decoding two bounded local raster images and comparing pixels and foreground structure.");
        summary_->value("Comparison is in progress. PDF pages are rendered into a private temporary workspace. Optional text evidence is read locally and never included in exports.");
        detail_->value("You can cancel while PDFium renders, the bounded decoders run, or the comparison core works.");
        schedule_poll();

        try {
            worker_ = std::jthread([this, reference_path, comparison_path, options, preview_mode, preview_label,
                                    reference_is_pdf, comparison_is_pdf, reference_page_number,
                                    comparison_page_number, render_dpi, reference_input_bytes,
                                    comparison_input_bytes, has_pdf_source,
                                    extract_embedded_pdf_text,
                                    reference_text_lines = std::move(reference_text_lines),
                                    comparison_text_lines = std::move(comparison_text_lines),
                                    text_evidence_selected = has_reference_text, token]
                                   (std::stop_token thread_stop) mutable {
                Completion completion;
                completion.has_pdf_source = has_pdf_source;
                [[maybe_unused]] SensitiveLinesWiper reference_text_wiper{reference_text_lines};
                [[maybe_unused]] SensitiveLinesWiper comparison_text_wiper{comparison_text_lines};
                try {
                    visual::RasterImageDecodeOptions decode_options;
                    decode_options.maximum_dimension = visual::kVisualDifferenceMaximumDimension;
                    decode_options.maximum_pixels = visual::kVisualDifferenceMaximumPixelsPerImage;
                    decode_options.maximum_input_bytes = visual::kRasterImageDecoderMaximumInputBytes;
                    decode_options.maximum_output_bytes = visual::kRasterImageDecoderMaximumOutputBytes;
                    std::optional<nudglet::platform::PrivateTemporaryWorkspace> workspace;
                    std::unique_ptr<nudglet::workers::PdfiumWorkerClient> pdfium;
                    if (has_pdf_source) {
                        const auto cache = nudglet::platform::ensure_user_application_directory(
                            nudglet::platform::ApplicationDirectoryKind::cache);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&cache)) {
                            completion.error = *failure;
                        } else {
                            auto created = nudglet::platform::PrivateTemporaryWorkspace::create(
                                std::get<std::filesystem::path>(cache));
                            if (const auto* failure = std::get_if<nudglet::OperationError>(&created)) {
                                completion.error = *failure;
                            } else {
                                workspace.emplace(std::get<nudglet::platform::PrivateTemporaryWorkspace>(
                                    std::move(created)));
                                nudglet::workers::PdfiumWorkerClientOptions worker_options;
                                worker_options.maximum_input_bytes = nudglet::workers::kPdfiumWorkerMaximumInputBytes;
                                worker_options.maximum_pages = nudglet::workers::kPdfiumWorkerMaximumPages;
                                worker_options.maximum_render_dimension = visual::kVisualDifferenceMaximumDimension;
                                worker_options.maximum_render_pixels = visual::kVisualDifferenceMaximumPixelsPerImage;
                                pdfium = std::make_unique<nudglet::workers::PdfiumWorkerClient>(
                                    std::move(worker_options));
                            }
                        }
                    }
                    const auto load_source = [&](const std::filesystem::path& path, bool pdf_source,
                                                 std::uint32_t page_number, std::size_t input_bytes,
                                                 bool extract_embedded_text,
                                                 std::string_view request_id)
                        -> nudglet::OperationResult<LoadedSource> {
                        if (thread_stop.stop_requested() || token.stop_requested()) {
                            return make_error(nudglet::OperationErrorCode::cancelled,
                                              "Comparison was cancelled.");
                        }
                        if (pdf_source) {
                            if (!pdfium || !workspace) {
                                return make_error(nudglet::OperationErrorCode::internal_error,
                                                  "The private PDF render workspace is unavailable.");
                            }
                            return load_pdf_page(*pdfium, *workspace, path, page_number, render_dpi,
                                                 input_bytes, extract_embedded_text, request_id, token);
                        }
                        auto decoded = visual::decode_raster_image_file(path, decode_options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&decoded)) return *failure;
                        auto image = std::get<visual::DecodedRasterImage>(std::move(decoded));
                        LoadedSource loaded;
                        loaded.width = image.width;
                        loaded.height = image.height;
                        loaded.row_stride = image.row_stride;
                        loaded.rgb24 = std::move(image.rgb24);
                        loaded.coverage = {false, 0U, 0U, 0U, 0.0, 0.0,
                                           image.width, image.height, input_bytes};
                        return nudglet::OperationResult<LoadedSource>{std::move(loaded)};
                    };

                    std::optional<LoadedSource> reference_image;
                    std::optional<LoadedSource> comparison_image;
                    if (!completion.error) {
                        auto loaded = load_source(reference_path, reference_is_pdf, reference_page_number,
                                                  reference_input_bytes, extract_embedded_pdf_text,
                                                  "visual-difference-reference");
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&loaded)) {
                            completion.error = *failure;
                            if (reference_is_pdf &&
                                failure->message.starts_with("Selected PDF page outside available range"))
                                completion.safe_summary = failure->message;
                        } else {
                            reference_image.emplace(std::get<LoadedSource>(std::move(loaded)));
                        }
                    }
                    if (!completion.error && !thread_stop.stop_requested() && !token.stop_requested()) {
                        auto loaded = load_source(comparison_path, comparison_is_pdf, comparison_page_number,
                                                  comparison_input_bytes, extract_embedded_pdf_text,
                                                  "visual-difference-comparison");
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&loaded)) {
                            completion.error = *failure;
                            if (comparison_is_pdf &&
                                failure->message.starts_with("Selected PDF page outside available range"))
                                completion.safe_summary = failure->message;
                        } else {
                            comparison_image.emplace(std::get<LoadedSource>(std::move(loaded)));
                        }
                    }
                    if (!completion.error && (thread_stop.stop_requested() || token.stop_requested())) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "Comparison was cancelled.");
                    }
                    if (!completion.error && reference_image && comparison_image) {
                        const auto& reference_evidence_lines = text_evidence_selected
                            ? reference_text_lines : reference_image->pdf_text_lines;
                        const auto& comparison_evidence_lines = text_evidence_selected
                            ? comparison_text_lines : comparison_image->pdf_text_lines;
                        std::vector<std::string_view> reference_line_views;
                        std::vector<std::string_view> comparison_line_views;
                        reference_line_views.reserve(reference_evidence_lines.size());
                        comparison_line_views.reserve(comparison_evidence_lines.size());
                        for (const auto& line : reference_evidence_lines) reference_line_views.emplace_back(line);
                        for (const auto& line : comparison_evidence_lines) comparison_line_views.emplace_back(line);
                        auto comparison_options = options;
                        comparison_options.text_evidence = {
                            text_evidence_selected || (extract_embedded_pdf_text &&
                                reference_image->coverage.pdf_text_extraction_available),
                            text_evidence_selected || (extract_embedded_pdf_text &&
                                comparison_image->coverage.pdf_text_extraction_available),
                            reference_line_views, comparison_line_views};
                        const auto compared = visual::compare_visual_difference(
                            {reference_image->rgb24, reference_image->width, reference_image->height,
                             reference_image->row_stride},
                            {comparison_image->rgb24, comparison_image->width, comparison_image->height,
                             comparison_image->row_stride}, comparison_options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&compared)) {
                            completion.error = *failure;
                        } else if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                          "Comparison was cancelled.");
                        } else {
                            RunResult result;
                            result.report = std::get<visual::VisualDifferenceReport>(std::move(compared));
                            result.options = comparison_options;
                            result.options.text_evidence = {};
                            result.options.preview_mode = preview_mode;
                            result.preview_label = preview_label;
                            result.reference_source = reference_image->coverage;
                            result.comparison_source = comparison_image->coverage;
                            result.text_evidence_source = text_evidence_selected
                                ? TextEvidenceSource::caller_supplied
                                : extract_embedded_pdf_text ? TextEvidenceSource::embedded_pdf
                                                            : TextEvidenceSource::none;
                            completion.result = std::move(result);
                        }
                    }
                    if (reference_image) std::fill(reference_image->rgb24.begin(), reference_image->rgb24.end(), 0U);
                    if (comparison_image) std::fill(comparison_image->rgb24.begin(), comparison_image->rgb24.end(), 0U);
                    if (workspace) {
                        const auto cleaned = workspace->cleanup();
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&cleaned)) {
                            if (!completion.error) completion.error = *failure;
                            completion.result.reset();
                            completion.safe_summary = "The private PDF render workspace could not be fully cleaned up.";
                        }
                    }
                    if (completion.error && has_pdf_source && completion.safe_summary.empty()) {
                        completion.safe_summary = pdf_safe_error(completion.error->code);
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Comparison stopped after an internal processing error.");
                    if (has_pdf_source) completion.safe_summary = pdf_safe_error(completion.error->code);
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Comparison stopped after an internal processing error.");
                    if (has_pdf_source) completion.safe_summary = pdf_safe_error(completion.error->code);
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.has_pdf_source = has_pdf_source;
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Comparison was cancelled.");
                    if (has_pdf_source) completion.safe_summary = pdf_safe_error(completion.error->code);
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
            set_status("The local comparison worker could not be started.");
            summary_->value("No report was produced. Both selected sources remain unchanged.");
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
        if (completion->is_preview_export) {
            if (completion->error) {
                const auto message = completion->error->code == nudglet::OperationErrorCode::cancelled
                    ? "Preview export was cancelled. Any incomplete new file was removed."
                    : completion->error->code == nudglet::OperationErrorCode::invalid_input
                        ? "Choose a new preview file name and keep the output within the supported size limit."
                        : completion->error->code == nudglet::OperationErrorCode::unsupported
                            ? "Preview export requires an ordinary local destination."
                            : "The preview could not be written and read-back verified.";
                set_status(message);
                summary_->value("The comparison remains available. No existing file was replaced.");
                detail_->value(message);
                return;
            }
            if (completion->preview_export && completion->preview_export->readback_verified) {
                set_status("A new PPM preview was written and read-back verified.");
                summary_->value("The preview export contains only the in-memory comparison visualization. Selected images, PDFs, and text files remain unchanged.");
                detail_->value("Output is binary PPM (P6). Existing files are never replaced; the complete new file was read back and matched before success was reported.");
            } else {
                set_status("Preview export returned no verified output.");
            }
            return;
        }
        if (completion->error) {
            const auto message = completion->has_pdf_source
                ? (completion->safe_summary.empty() ? pdf_safe_error(completion->error->code)
                                                    : completion->safe_summary)
                : safe_error(completion->error->code);
            set_status(message);
            summary_->value("No complete comparison was retained. Source images were not changed or copied to an output file.");
            detail_->value(message.c_str());
            rows_browser_->clear();
            return;
        }
        if (!completion->result) {
            set_status("Comparison returned no report.");
            return;
        }
        result_ = std::move(completion->result);
        build_findings();
        render_preview();
        render_rows();
        export_button_->activate();
        export_preview_button_->activate();
        set_status(result_->text_evidence_source == TextEvidenceSource::embedded_pdf
            ? "Selected PDF pages and available embedded text were compared. Review text coverage, page rendering, and measurements."
            : completion->has_pdf_source
                ? "Selected PDF page render and pixel/structure comparison completed. Review page coverage and measurements."
                : "Pixel and foreground-structure comparison completed. Review text evidence and measurements.");
    }

    void render_preview() {
        preview_box_->image(nullptr);
        preview_image_.reset();
        if (!result_) return;
        const auto& preview = result_->report.preview;
        preview_image_ = std::make_unique<Fl_RGB_Image>(preview.rgb24.data(),
            static_cast<int>(preview.width), static_cast<int>(preview.height), 3,
            static_cast<int>(preview.row_stride));
        preview_image_->scale(std::max(64, preview_box_->w() - 16),
                              std::max(64, preview_box_->h() - 16), 1, 1);
        preview_box_->image(preview_image_.get());
        preview_box_->label("");
        preview_box_->redraw();
    }

    void build_findings() {
        findings_.clear();
        if (!result_) return;
        const auto& metadata = result_->report.metadata;
        findings_.push_back({"Selected source coverage",
            "Reference: " + describe_source(result_->reference_source) +
            "\nComparison: " + describe_source(result_->comparison_source)});
        if (metadata.alignment_mode == visual::VisualDifferenceAlignmentMode::identity) {
            findings_.push_back({"Identity alignment",
                "The core compared the same reference and comparison coordinates. No automatic alignment or geometric transform was applied."});
        } else if (metadata.alignment_mode == visual::VisualDifferenceAlignmentMode::estimate_translation) {
            std::string detail = "A bounded luminance correlation search estimated translation only. This is not feature matching, rotation, perspective, or document-layout alignment.";
            if (metadata.estimated_translation_x && metadata.estimated_translation_y) {
                detail.append("\nEstimated offset: ").append(std::to_string(*metadata.estimated_translation_x))
                    .append(", ").append(std::to_string(*metadata.estimated_translation_y)).append(" px.");
            }
            if (metadata.alignment_confidence)
                detail.append("\nConfidence: ").append(format_number(*metadata.alignment_confidence, 5)).append(".");
            detail.append(metadata.alignment_applied
                ? "\nThe estimated translation met the confidence threshold and was applied; review the result."
                : "\nThe estimate was not applied because confidence/ambiguity checks did not pass. The preview uses identity mapping.");
            if (metadata.alignment_review_required) detail.append(" Alignment review is specifically required.");
            findings_.push_back({"Estimated translation alignment", std::move(detail)});
        } else {
            const auto& transform = metadata.applied_alignment;
            findings_.push_back({"Caller-supplied affine mapping",
                "The supplied mapping from reference to comparison coordinates is applied and always requires review.\n"
                "x2 = " + format_number(transform.xx, 5) + " x1 + " + format_number(transform.xy, 5) +
                " y1 + " + format_number(transform.x_offset, 5) + "\n"
                "y2 = " + format_number(transform.yx, 5) + " x1 + " + format_number(transform.yy, 5) +
                " y1 + " + format_number(transform.y_offset, 5)});
        }
        findings_.push_back({"Comparison coverage",
            std::to_string(metadata.compared_pixels) + " of " + std::to_string(metadata.total_reference_pixels) +
            " reference pixels have comparison samples (" + format_number(metadata.comparison_coverage_fraction * 100.0, 3) +
            "%). Uncovered locations are colored blue in core previews."});
        findings_.push_back({"RGB pixel difference metrics",
            "Mean absolute difference: " + format_number(metadata.mean_absolute_difference, 4) +
            " on a 0–255 RGB channel scale. Pixels above the selected per-channel threshold: " +
            format_number(metadata.differing_pixel_fraction * 100.0, 3) + "% of compared pixels. Maximum: " +
            std::to_string(static_cast<unsigned>(metadata.maximum_absolute_difference)) + ". This is pixel arithmetic, not perceptual similarity."});
        findings_.push_back({"Luminance SSIM-style similarity",
            "Window-averaged local luminance similarity: " + format_number(metadata.luminance_ssim_similarity, 5) +
            " / 1; difference: " + format_number(metadata.luminance_ssim_difference, 5) +
            " / 1. The bounded 8x8 window metric uses local means, variances, and covariance. It is a practical image comparison signal, not a validated human-perception score."});
        findings_.push_back({"Comparison settings",
            "Pixel threshold: " + std::to_string(static_cast<unsigned>(result_->options.pixel_difference_threshold)) +
            " / 255. Maximum translation search: " + std::to_string(result_->options.maximum_translation_pixels) +
            " px. Minimum alignment confidence: " + format_number(result_->options.minimum_alignment_confidence, 5) +
            ". Region grid: " + std::to_string(result_->options.region_columns) + " columns by " +
            std::to_string(result_->options.region_rows) + " rows. Overlay opacity: " +
            format_number(result_->options.overlay_comparison_opacity, 5) + "."});
        findings_.push_back({"Foreground structure profiles",
            "Structural samples: " + std::to_string(metadata.structural_compared_pixels) + ". Foreground fractions: reference " +
            format_number(metadata.reference_foreground_fraction * 100.0, 3) + "%, comparison " +
            format_number(metadata.comparison_foreground_fraction * 100.0, 3) + "%. Similarity: 16x16 occupancy " +
            format_number(metadata.occupancy_grid_similarity * 100.0, 2) + "%, row projection " +
            format_number(metadata.row_projection_similarity * 100.0, 2) + "%, column projection " +
            format_number(metadata.column_projection_similarity * 100.0, 2) + "%. Otsu thresholds are " +
            std::to_string(static_cast<unsigned>(metadata.reference_foreground_threshold)) + " and " +
            std::to_string(static_cast<unsigned>(metadata.comparison_foreground_threshold)) +
            ". These image-derived occupancy measures do not identify objects or prove document-layout equivalence."});
        if (result_->text_evidence_source == TextEvidenceSource::caller_supplied) {
            if (metadata.text_metrics.evidence_available) {
                findings_.push_back({"Caller-supplied text evidence",
                    "Exact normalized line sequence: " + std::string(metadata.text_metrics.exact_text_match ? "match" : "different") +
                    ". Matched lines: " + std::to_string(metadata.text_metrics.matched_line_count) + " of " +
                    std::to_string(std::max(metadata.text_metrics.reference_line_count, metadata.text_metrics.comparison_line_count)) +
                    "; removed: " + std::to_string(metadata.text_metrics.removed_line_count) +
                    "; added: " + std::to_string(metadata.text_metrics.added_line_count) +
                    ". The user supplied local UTF-8 text files; this tool did not run OCR, normalize Unicode composition, or infer meaning."});
            } else {
                findings_.push_back({"Caller-supplied text evidence unavailable",
                    "Both explicit local text files were selected, but complete line comparison was unavailable."});
            }
        } else if (result_->text_evidence_source == TextEvidenceSource::embedded_pdf) {
            const auto state_for = [](const SourceCoverage& source) {
                if (!source.pdf_text_extraction_attempted) return std::string("not attempted");
                if (source.pdf_text_extraction_available)
                    return "available (" + std::to_string(source.pdf_text_line_count) + " lines)";
                return source.pdf_text_extraction_truncated ? std::string("incomplete or truncated")
                                                           : std::string("unavailable");
            };
            std::string detail = "Reference selected-page text: " + state_for(result_->reference_source) +
                ". Comparison selected-page text: " + state_for(result_->comparison_source) + ". ";
            if (metadata.text_metrics.evidence_available) {
                detail.append("Exact normalized line sequence: ")
                    .append(metadata.text_metrics.exact_text_match ? "match" : "different")
                    .append(". Matched lines: ").append(std::to_string(metadata.text_metrics.matched_line_count))
                    .append(" of ").append(std::to_string(std::max(metadata.text_metrics.reference_line_count,
                                                                     metadata.text_metrics.comparison_line_count)))
                    .append("; removed: ").append(std::to_string(metadata.text_metrics.removed_line_count))
                    .append("; added: ").append(std::to_string(metadata.text_metrics.added_line_count)).append(". ");
            }
            detail.append("Only the selected pages' embedded text was extracted; it may include invisible or out-of-crop text. This is not OCR, Unicode canonicalization, or semantic comparison.");
            findings_.push_back({metadata.text_metrics.evidence_available
                ? "Embedded PDF text evidence" : "Embedded PDF text coverage incomplete", std::move(detail)});
        } else {
            findings_.push_back({"Text evidence not supplied",
                "Choose a local UTF-8 text file for each source to compare line sequences. When both sources are PDFs, selected-page embedded text is compared automatically when available. No OCR or semantic interpretation is performed."});
        }
        findings_.push_back({"Semantic comparison unavailable",
            "No semantic image understanding or document-equivalence claim is produced. Pixel, structure, and supplied-text measures are separate review evidence."});
        findings_.push_back({"Preview and source preservation",
            "The selected raster images, PDFs, and text files remain read-only. PDF renders use a private temporary workspace that is cleaned before success. Export preview writes a new binary PPM image with exclusive creation and full read-back verification. Export report creates a separate no-overwrite text file without source paths, text contents, or source pixels."});

        std::string summary = "Reference " + dimensions(metadata.reference_width, metadata.reference_height) +
            "; comparison " + dimensions(metadata.comparison_width, metadata.comparison_height) + ".\n";
        summary.append("Reference source: ").append(describe_source(result_->reference_source));
        summary.append("\nComparison source: ").append(describe_source(result_->comparison_source)).append("\n");
        summary.append("Alignment: ").append(visual::to_string(metadata.alignment_mode));
        summary.append(metadata.alignment_applied ? " (applied)" : " (not applied)");
        if (metadata.alignment_review_required || metadata.review_recommended)
            summary.append(" — review recommended");
        summary.append(". Coverage ").append(format_number(metadata.comparison_coverage_fraction * 100.0, 2)).append("%.\n");
        summary.append("Mean RGB difference ").append(format_number(metadata.mean_absolute_difference, 3));
        summary.append("/255; above threshold ").append(format_number(metadata.differing_pixel_fraction * 100.0, 2));
        summary.append("%; maximum ").append(std::to_string(static_cast<unsigned>(metadata.maximum_absolute_difference))).append("/255.\n");
        summary.append("Luminance SSIM-style similarity ").append(format_number(metadata.luminance_ssim_similarity, 4));
        summary.append("/1; difference ").append(format_number(metadata.luminance_ssim_difference, 4)).append("/1.\n");
        summary.append("Foreground occupancy similarity ").append(format_number(metadata.occupancy_grid_similarity * 100.0, 2));
        summary.append("%; row/column ").append(format_number(metadata.row_projection_similarity * 100.0, 1));
        summary.append("%/").append(format_number(metadata.column_projection_similarity * 100.0, 1)).append("%.");
        if (metadata.text_metrics.evidence_available) {
            summary.append(" Text evidence: ").append(metadata.text_metrics.exact_text_match ? "exact line match" : "line differences");
            summary.append(" (").append(std::to_string(metadata.text_metrics.matched_line_count)).append(" matched).");
        } else if (result_->text_evidence_source == TextEvidenceSource::embedded_pdf) {
            summary.append(" Selected-page PDF text evidence is unavailable or incomplete.");
        } else if (result_->text_evidence_source == TextEvidenceSource::caller_supplied) {
            summary.append(" Caller-supplied text evidence is unavailable or incomplete.");
        } else {
            summary.append(" Text evidence not supplied.");
        }
        summary.append("\nPreview mode: ");
        summary.append(result_->preview_label);
        summary.append(". Image preview can be exported as PPM. Structural metrics summarize foreground occupancy only; there is no OCR or semantic inference.");
        summary_->value(summary.c_str());
    }

    [[nodiscard]] std::size_t visible_count() const {
        if (!result_) return 0U;
        return view_choice_->value() == 1 ? result_->report.regions.size() : findings_.size();
    }

    [[nodiscard]] std::size_t page_count() const {
        const auto count = visible_count();
        return count == 0U ? 0U : (count + kMetricRowsPerPage - 1U) / kMetricRowsPerPage;
    }

    void update_page_controls() {
        const auto count = page_count();
        page_label_->copy_label(("Page " + std::to_string(count == 0U ? 0U : page_number_ + 1U) +
                                 " of " + std::to_string(count)).c_str());
        if (page_number_ == 0U || count == 0U) previous_page_->deactivate();
        else previous_page_->activate();
        if (count == 0U || page_number_ + 1U >= count) next_page_->deactivate();
        else next_page_->activate();
    }

    void render_rows() {
        rows_browser_->clear();
        if (!result_) {
            detail_->value("Run a comparison to populate findings and region metrics.");
            update_page_controls();
            return;
        }
        const auto total = visible_count();
        const auto first = page_number_ * kMetricRowsPerPage;
        const auto last = std::min(total, first + kMetricRowsPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = view_choice_->value() == 1
                ? region_label(result_->report.regions[index]) : findings_[index].title;
            rows_browser_->add(label.c_str());
        }
        update_page_controls();
        if (last > first) {
            rows_browser_->value(1);
            render_selected_row();
        } else {
            detail_->value("No result rows are available.");
        }
    }

    void render_selected_row() {
        if (!result_) return;
        const int selected = rows_browser_->value();
        if (selected <= 0) return;
        const auto index = page_number_ * kMetricRowsPerPage + static_cast<std::size_t>(selected - 1);
        if (view_choice_->value() == 1) {
            if (index >= result_->report.regions.size()) return;
            const auto& region = result_->report.regions[index];
            std::string detail = "Grid region row ";
            detail.append(std::to_string(region.row + 1U)).append(", column ")
                .append(std::to_string(region.column + 1U)).append(".\nPixels compared: ")
                .append(std::to_string(region.compared_pixels)).append(".\nMean absolute RGB channel difference: ")
                .append(format_number(region.mean_absolute_difference, 5)).append(" / 255.\nFraction above the configured threshold: ")
                .append(format_number(region.differing_pixel_fraction * 100.0, 4)).append("%.\nMaximum absolute channel difference: ")
                .append(std::to_string(static_cast<unsigned>(region.maximum_absolute_difference))).append(" / 255.");
            detail_->value(detail.c_str());
            return;
        }
        if (index >= findings_.size()) return;
        detail_->value(findings_[index].detail.c_str());
    }

    void export_report() {
        if (!result_ || busy_) return;
        std::string error;
        const auto destination = choose_report_path(error);
        if (!error.empty()) { set_status(error); return; }
        if (!destination) return;
        if ((reference_path_ && same_existing_file(*destination, *reference_path_)) ||
            (comparison_path_ && same_existing_file(*destination, *comparison_path_)) ||
            (reference_text_path_ && same_existing_file(*destination, *reference_text_path_)) ||
            (comparison_text_path_ && same_existing_file(*destination, *comparison_text_path_))) {
            set_status("The report destination must be separate from every selected source.");
            return;
        }
        const auto text = make_report_text(*result_);
        if (!write_new_report(*destination, text, error)) {
            set_status(error);
            return;
        }
        set_status("A new comparison report was written and read-back verified. The preview can be exported separately as PPM.");
    }

    void export_preview() {
        if (!result_ || busy_) return;
        std::string error;
        const auto destination = choose_preview_path(error);
        if (!error.empty()) { set_status(error); return; }
        if (!destination) return;
        if ((reference_path_ && same_existing_file(*destination, *reference_path_)) ||
            (comparison_path_ && same_existing_file(*destination, *comparison_path_)) ||
            (reference_text_path_ && same_existing_file(*destination, *reference_text_path_)) ||
            (comparison_text_path_ && same_existing_file(*destination, *comparison_text_path_))) {
            set_status("The preview destination must be separate from every selected source file.");
            return;
        }

        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        auto preview = result_->report.preview;
        const auto target = *destination;
        set_busy(true);
        set_status("Writing the bounded PPM preview to a new local file and verifying it by read-back.");
        summary_->value("Preview export is in progress. Existing files will not be replaced.");
        detail_->value("Cancel is available while the preview is encoded, written, or read back for verification.");
        schedule_poll();
        try {
            worker_ = std::jthread([this, target, preview = std::move(preview), token]
                                   (std::stop_token thread_stop) {
                Completion completion;
                completion.is_preview_export = true;
                try {
                    auto exported = visual::write_visual_difference_preview_ppm(target, preview, token);
                    if (const auto* export_error = std::get_if<nudglet::OperationError>(&exported)) {
                        completion.error = *export_error;
                    } else {
                        completion.preview_export = std::get<visual::VisualDifferencePreviewExportResult>(exported);
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "The preview export stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "The preview export stopped after an internal processing error.");
                }
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion = Completion{};
                    completion.is_preview_export = true;
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Preview export was cancelled.");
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
            set_status("The preview export worker could not be started.");
            summary_->value("The comparison remains available and no output file was created.");
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* reference_button_{};
    Fl_Button* comparison_button_{};
    Fl_Button* reference_pdf_button_{};
    Fl_Button* comparison_pdf_button_{};
    Fl_Button* compare_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* export_button_{};
    Fl_Button* reference_text_button_{};
    Fl_Button* comparison_text_button_{};
    Fl_Button* export_preview_button_{};
    Fl_Button* previous_page_{};
    Fl_Button* next_page_{};
    Fl_Box* reference_status_{};
    Fl_Box* comparison_status_{};
    Fl_Box* status_{};
    Fl_Box* preview_box_{};
    Fl_Box* page_label_{};
    Fl_Choice* alignment_choice_{};
    Fl_Choice* preview_choice_{};
    Fl_Choice* view_choice_{};
    Fl_Input* maximum_shift_{};
    Fl_Input* reference_pdf_page_{};
    Fl_Input* comparison_pdf_page_{};
    Fl_Input* pdf_dpi_{};
    Fl_Input* threshold_{};
    Fl_Input* confidence_{};
    Fl_Input* columns_{};
    Fl_Input* rows_{};
    Fl_Input* opacity_{};
    AffineFields affine_;
    Fl_Multiline_Output* summary_{};
    Fl_Browser* rows_browser_{};
    Fl_Multiline_Output* detail_{};
    std::array<ActionContext, 13U> contexts_{};
    std::optional<std::filesystem::path> reference_path_;
    std::optional<std::filesystem::path> comparison_path_;
    bool reference_is_pdf_{};
    bool comparison_is_pdf_{};
    std::optional<std::filesystem::path> reference_text_path_;
    std::optional<std::filesystem::path> comparison_text_path_;
    std::optional<RunResult> result_;
    std::vector<Finding> findings_;
    std::unique_ptr<Fl_RGB_Image> preview_image_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::size_t page_number_{};
    bool busy_{};
    bool poll_scheduled_{};
};

VisualDifferenceAlignmentWorkspace::VisualDifferenceAlignmentWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

VisualDifferenceAlignmentWorkspace::~VisualDifferenceAlignmentWorkspace() = default;

} // namespace nudglet::desktop
