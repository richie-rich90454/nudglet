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
#include <sys/types.h>
#include <unistd.h>
#endif

#include "true_pdf_redaction_workspace.h"

#include "nudglet/diagnostics/true_pdf_redaction_qpdf_backend.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace pdf = nudglet::diagnostics;
namespace platform = nudglet::platform;
using json = nlohmann::json;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumManifestBytes = 1U << 20U;
constexpr std::size_t kMaximumPasswordBytes = 4U << 10U;
constexpr std::size_t kReadWriteChunkBytes = 1U << 20U;
// OCR runs on a bounded private render of one page; the PDFium worker caps the same pixels.
constexpr std::uint32_t kOcrRenderDpi = 200U;
constexpr std::uint32_t kReviewRenderDpi = 96U;

enum class Action {
    choose_source,
    choose_manifest,
    choose_worker,
    choose_password,
    clear_password,
    choose_ocr_worker,
    choose_tessdata,
    ocr_settings_changed,
    preflight,
    redact,
    cancel,
    selection_selected,
    selection_review_changed,
    show_source_page,
    previous_source_page,
    next_source_page,
    signature_ack_changed,
    choose_output,
    output_review_changed,
    save_output
};

struct ActionContext { void* owner{}; Action action{}; };

[[nodiscard]] std::string safe_text(std::string_view input, std::size_t maximum = 600U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 15U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(input.size(), maximum));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < maximum) {
        bool replaced = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (sequence.size() <= input.size() - offset && input.substr(offset, sequence.size()) == sequence) {
                if (escaped.size() <= maximum - output.size()) output.append(escaped);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(input[offset++]);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            if (maximum - output.size() < 4U) break;
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else output.push_back(static_cast<char>(byte));
    }
    if (offset < input.size() && maximum - output.size() >= 3U) output.append("...");
    return output;
}

void wipe_bytes(std::vector<std::byte>& bytes) noexcept {
    volatile std::byte* data = bytes.data();
    for (std::size_t index = 0U; index < bytes.size(); ++index) data[index] = std::byte{0};
    bytes.clear();
}

void wipe_pixels(std::vector<std::uint8_t>& pixels) noexcept {
    volatile std::uint8_t* data = pixels.data();
    for (std::size_t index = 0U; index < pixels.size(); ++index) data[index] = 0U;
    pixels.clear();
}

void wipe_string(std::string& value) noexcept {
    volatile char* data = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) data[index] = '\0';
    value.clear();
}

void wipe_selections(std::vector<pdf::TruePdfRedactionSelection>& selections) noexcept {
    for (auto& selection : selections) wipe_string(selection.selector_value);
}

struct PreparedState {
    std::vector<std::byte> source_bytes;
    std::vector<pdf::TruePdfRedactionSelection> selections;
    pdf::TruePdfRedactionQpdfBackendOptions backend_options;
    pdf::TruePdfRedactionPdfInspection inspection;
    bool manifest_acknowledged_signature_invalidation{};
    // Non-sensitive OCR counts and status only; recognized text never reaches this field.
    std::string ocr_summary;

    PreparedState() = default;
    PreparedState(const PreparedState&) = delete;
    PreparedState& operator=(const PreparedState&) = delete;
    PreparedState(PreparedState&&) noexcept = default;
    PreparedState& operator=(PreparedState&&) noexcept = default;
    ~PreparedState() {
        wipe_bytes(source_bytes);
        wipe_selections(selections);
        wipe_string(backend_options.decryption_password);
    }
};

struct Completion {
    std::optional<PreparedState> prepared;
    std::optional<PreparedState> restored_prepared;
    std::optional<pdf::TruePdfRedactionReport> report;
    std::shared_ptr<std::vector<std::byte>> candidate_bytes;
    std::vector<std::uint8_t> page_preview_pixels;
    std::uint32_t page_preview_width{};
    std::uint32_t page_preview_height{};
    std::uint32_t page_preview_number{};
    std::uint32_t page_preview_count{};
    bool page_preview_finished{};
    bool save_finished{};
    bool save_succeeded{};
    std::string status;

    Completion() = default;
    Completion(const Completion&) = delete;
    Completion& operator=(const Completion&) = delete;
    Completion(Completion&&) noexcept = default;
    Completion& operator=(Completion&&) noexcept = default;
    ~Completion() {
        if (candidate_bytes && candidate_bytes.use_count() == 1) wipe_bytes(*candidate_bytes);
        wipe_pixels(page_preview_pixels);
    }
};

struct ReadResult {
    std::vector<std::byte> bytes;
    std::string error;
    [[nodiscard]] explicit operator bool() const noexcept { return error.empty(); }
};

struct ParsedManifest {
    std::vector<pdf::TruePdfRedactionSelection> selections;
    bool acknowledge_signature_invalidation{};
    std::string error;
    [[nodiscard]] explicit operator bool() const noexcept { return error.empty(); }
    ~ParsedManifest() { wipe_selections(selections); }
    ParsedManifest() = default;
    ParsedManifest(const ParsedManifest&) = delete;
    ParsedManifest& operator=(const ParsedManifest&) = delete;
    ParsedManifest(ParsedManifest&&) noexcept = default;
    ParsedManifest& operator=(ParsedManifest&&) noexcept = default;
};

struct JsonTargetWiper {
    json* document{};
    ~JsonTargetWiper() {
        if (document == nullptr || !document->is_object() || !document->contains("selections") ||
            !(*document)["selections"].is_array()) return;
        for (auto& item : (*document)["selections"]) {
            if (item.is_object() && item.contains("selector_value") && item["selector_value"].is_string()) {
                auto& value = item["selector_value"].get_ref<std::string&>();
                wipe_string(value);
            }
        }
    }
};

[[nodiscard]] std::optional<std::filesystem::path> path_from_utf8(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try { return std::filesystem::u8path(value.begin(), value.end()); }
    catch (const std::exception&) { return std::nullopt; }
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] bool remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool valid_regular_local_path(const std::filesystem::path& path,
                                             std::string_view label, std::string& error) {
    if (path.empty() || !path.is_absolute() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        error = std::string(label) + " path must be absolute and no longer than 16 KiB.";
        return false;
    }
    if (remote_or_unclassified(path)) {
        error = std::string(label) + " must be on a local drive.";
        return false;
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = std::string(label) + " must be an ordinary local file, not a symbolic link or special file.";
        return false;
    }
    return true;
}

[[nodiscard]] ReadResult read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                           std::stop_token cancellation, std::string_view label) {
    ReadResult result;
    std::string path_error;
    if (!valid_regular_local_path(path, label, path_error)) {
        result.error = std::move(path_error);
        return result;
    }
    std::error_code ec;
    const auto announced_size = std::filesystem::file_size(path, ec);
    if (ec || announced_size == 0U || announced_size > maximum_bytes ||
        announced_size > std::numeric_limits<std::size_t>::max()) {
        result.error = std::string(label) + " is empty, exceeds its fixed byte limit, or could not be inspected.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = std::string(label) + " could not be opened for local read-only access.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER actual_size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &actual_size) != 0 && actual_size.QuadPart > 0 &&
        static_cast<unsigned long long>(actual_size.QuadPart) == announced_size;
    if (!valid) {
        CloseHandle(file);
        result.error = std::string(label) + " changed or is not a regular local file.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(actual_size.QuadPart));
    std::array<std::byte, kReadWriteChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " reading was canceled.";
            return result;
        }
        DWORD count{};
        if (!ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr)) {
            CloseHandle(file);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > maximum_bytes - result.bytes.size()) {
            CloseHandle(file);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " grew beyond its fixed byte limit while being read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(), chunk.begin() + count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = std::string(label) + " could not be opened without following its final symbolic link.";
        return result;
    }
    struct stat actual{};
    if (::fstat(descriptor, &actual) != 0 || !S_ISREG(actual.st_mode) || actual.st_size <= 0 ||
        static_cast<std::uintmax_t>(actual.st_size) != announced_size) {
        ::close(descriptor);
        result.error = std::string(label) + " changed or is not a regular local file.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(actual.st_size));
    std::array<std::byte, kReadWriteChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " reading was canceled.";
            return result;
        }
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - result.bytes.size()) {
            ::close(descriptor);
            wipe_bytes(result.bytes);
            result.error = std::string(label) + " grew beyond its fixed byte limit while being read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(), chunk.begin() + count);
    }
    ::close(descriptor);
#endif
    if (result.bytes.empty()) result.error = std::string(label) + " is empty.";
    if (cancellation.stop_requested()) {
        wipe_bytes(result.bytes);
        result.error = std::string(label) + " reading was canceled.";
    }
    return result;
}

[[nodiscard]] bool write_private_snapshot(const std::filesystem::path& path,
                                          std::span<const std::byte> bytes,
                                          std::stop_token cancellation,
                                          std::string& error) {
    if (bytes.empty() || bytes.size() > pdf::kTruePdfRedactionQpdfMaximumInputBytes) {
        error = "The pinned source snapshot is outside the preview byte limit.";
        return false;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT |
                                  FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "A private source snapshot could not be created for preview.";
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    const bool safe_file = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U;
    std::size_t offset = 0U;
    bool success = safe_file;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; break; }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written{};
        success = WriteFile(file, bytes.data() + offset, amount, &written, nullptr) != 0 && written == amount;
        if (success) offset += written;
    }
    success = success && offset == bytes.size() && !cancellation.stop_requested() && FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (!success) {
        error = cancellation.stop_requested()
            ? "Source page preview was canceled while staging its pinned input."
            : "The private source snapshot could not be written and flushed completely.";
        return false;
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) {
        error = "A private source snapshot could not be created for preview.";
        return false;
    }
    struct stat identity{};
    bool success = ::fstat(file, &identity) == 0 && S_ISREG(identity.st_mode) && identity.st_nlink == 1;
    std::size_t offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; break; }
        const auto written = ::write(file, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { success = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    success = success && offset == bytes.size() && !cancellation.stop_requested() && ::fsync(file) == 0;
    const bool closed = ::close(file) == 0;
    success = success && closed;
    if (!success) {
        error = cancellation.stop_requested()
            ? "Source page preview was canceled while staging its pinned input."
            : "The private source snapshot could not be written and flushed completely.";
        return false;
    }
#endif
    return true;
}

struct PagePreviewData {
    std::vector<std::uint8_t> rgb24;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t dpi{};
    std::uint32_t page_number{};
    std::uint32_t page_count{};
    // Embedded PDF text from this page; empty does not itself prove the page is image-only.
    std::string text_utf8;
};

[[nodiscard]] std::variant<PagePreviewData, std::string> render_pinned_source_page(
    const PreparedState& prepared, std::uint32_t page_number, std::uint32_t dpi,
    bool extract_embedded_text, std::stop_token cancellation) {
    if (prepared.inspection.source_facts.encrypted) {
        return std::string("The isolated PDFium page renderer does not accept passwords, so encrypted-source preview is unavailable.");
    }
    if (page_number == 0U || page_number > prepared.inspection.page_count ||
        prepared.source_bytes.empty() || cancellation.stop_requested()) {
        return std::string(cancellation.stop_requested()
            ? "Source page preview was canceled before rendering."
            : "The selected page is outside the pinned source document.");
    }
    auto created_workspace = platform::PrivateTemporaryWorkspace::create(
        prepared.backend_options.private_temporary_root);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&created_workspace)) {
        static_cast<void>(failure);
        return std::string("A private per-user preview workspace could not be created.");
    }
    auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(created_workspace));
    auto pdf_path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&pdf_path_result)) {
        static_cast<void>(failure);
        return std::string("A private source snapshot path could not be allocated.");
    }
    const auto pdf_path = std::get<std::filesystem::path>(std::move(pdf_path_result));
    std::string staging_error;
    if (!write_private_snapshot(pdf_path, prepared.source_bytes, cancellation, staging_error))
        return staging_error;

    workers::PdfiumWorkerClientOptions worker_options = prepared.backend_options.pdfium;
    worker_options.maximum_input_bytes = pdf::kTruePdfRedactionQpdfMaximumInputBytes;
    worker_options.maximum_pages = static_cast<std::uint32_t>(pdf::kTruePdfRedactionQpdfMaximumPages);
    worker_options.maximum_render_dimension = 4'096U;
    worker_options.maximum_render_pixels = 8U << 20U;
    workers::PdfiumWorkerClient client(std::move(worker_options));
    const std::uint32_t page_index = page_number - 1U;
    PagePreviewData result;
    if (extract_embedded_text) {
        auto text_result = client.extract_page_text(
            pdf_path, page_index, "true-redaction-ocr-text-" + std::to_string(page_number),
            cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&text_result)) {
            static_cast<void>(failure);
            return std::string(cancellation.stop_requested()
                ? "Source page text extraction was canceled."
                : "The isolated PDFium worker could not extract this source page's text completely.");
        }
        auto& page_text = std::get<workers::PdfiumPageText>(text_result);
        if (page_text.page_index != page_index || page_text.page_count != prepared.inspection.page_count ||
            page_text.input_bytes != prepared.source_bytes.size()) {
            wipe_string(page_text.text_utf8);
            return std::string("The isolated PDFium worker returned incomplete or mismatched page text.");
        }
        result.text_utf8 = std::move(page_text.text_utf8);
    }
    auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&artifact_result)) {
        static_cast<void>(failure);
        return std::string("A private page-render artifact path could not be allocated.");
    }
    const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
    auto rendered = client.render_page_rgb24(pdf_path, page_index, dpi, artifact,
                                             "true-redaction-review-page-" + std::to_string(page_number),
                                             cancellation);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&rendered)) {
        static_cast<void>(failure);
        wipe_string(result.text_utf8);
        return std::string(cancellation.stop_requested()
            ? "Source page preview was canceled."
            : "The isolated PDFium worker could not render this source page completely.");
    }
    const auto& metadata = std::get<workers::PdfiumRenderedPage>(rendered);
    if (metadata.page_index != page_index || metadata.page_count != prepared.inspection.page_count ||
        metadata.dpi != dpi || metadata.width_pixels == 0U || metadata.height_pixels == 0U ||
        metadata.width_pixels > 4'096U || metadata.height_pixels > 4'096U ||
        static_cast<std::size_t>(metadata.width_pixels) * metadata.height_pixels > (8U << 20U) ||
        metadata.row_stride_bytes != static_cast<std::size_t>(metadata.width_pixels) * 3U ||
        metadata.byte_count != metadata.row_stride_bytes * metadata.height_pixels ||
        metadata.byte_count > (8U << 20U) * 3U || metadata.artifact_path != artifact) {
        wipe_string(result.text_utf8);
        return std::string("The isolated PDFium worker returned incomplete or out-of-bounds page data.");
    }
    std::error_code filesystem_error;
    const auto artifact_status = std::filesystem::symlink_status(artifact, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(artifact_status) ||
        !std::filesystem::is_regular_file(artifact_status) ||
        std::filesystem::file_size(artifact, filesystem_error) != metadata.byte_count || filesystem_error ||
        metadata.byte_count > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) {
        wipe_string(result.text_utf8);
        return std::string("The isolated PDFium page render was missing or incomplete.");
    }
    result.width = metadata.width_pixels;
    result.height = metadata.height_pixels;
    result.dpi = metadata.dpi;
    result.page_number = page_number;
    result.page_count = metadata.page_count;
    result.rgb24.resize(metadata.byte_count);
    std::ifstream input(artifact, std::ios::binary);
    if (!input) {
        wipe_string(result.text_utf8);
        return std::string("The private PDFium render could not be read back.");
    }
    input.read(reinterpret_cast<char*>(result.rgb24.data()), static_cast<std::streamsize>(result.rgb24.size()));
    const bool read_ok = input.gcount() == static_cast<std::streamsize>(result.rgb24.size()) &&
                         input.peek() == std::char_traits<char>::eof();
    input.close();
    if (!read_ok || cancellation.stop_requested()) {
        wipe_pixels(result.rgb24);
        wipe_string(result.text_utf8);
        return std::string(cancellation.stop_requested()
            ? "Source page preview was canceled while reading its private render."
            : "The private PDFium render could not be read back completely.");
    }
    auto cleaned = workspace.cleanup();
    if (std::holds_alternative<nudglet::OperationError>(cleaned)) {
        wipe_pixels(result.rgb24);
        wipe_string(result.text_utf8);
        return std::string("Private source and render artifacts could not be cleaned up; the preview was discarded.");
    }
    return result;
}

struct OcrSettings {
    std::filesystem::path worker;
    std::filesystem::path tessdata;
    std::vector<std::string> languages;
};

[[nodiscard]] bool valid_local_directory(const std::filesystem::path& path, std::string_view label,
                                         std::string& error) {
    if (path.empty() || !path.is_absolute() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        error = std::string(label) + " path must be absolute and no longer than 16 KiB.";
        return false;
    }
    if (remote_or_unclassified(path)) {
        error = std::string(label) + " must be on a local drive.";
        return false;
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
        error = std::string(label) + " must be an ordinary local directory, not a symbolic link.";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_ocr_languages(std::string_view text, std::vector<std::string>& languages) {
    languages.clear();
    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto comma = text.find(',', start);
        const auto end = comma == std::string_view::npos ? text.size() : comma;
        std::size_t first = start;
        std::size_t last = end;
        while (first < last && (text[first] == ' ' || text[first] == '\t')) ++first;
        while (last > first && (text[last - 1U] == ' ' || text[last - 1U] == '\t')) --last;
        if (first == last || languages.size() >= workers::kTesseractOcrWorkerMaximumLanguages) return false;
        const std::string language(text.substr(first, last - first));
        if (language.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes) return false;
        for (const char character : language) {
            const auto byte = static_cast<unsigned char>(character);
            if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                  (byte >= '0' && byte <= '9') || character == '_' || character == '-'))
                return false;
        }
        if (std::find(languages.begin(), languages.end(), language) != languages.end()) return false;
        languages.push_back(language);
        if (comma == std::string_view::npos) break;
        start = comma + 1U;
    }
    return !languages.empty();
}

// Adapts the optional local Tesseract worker to the core's injectable OCR seam. It returns
// bounded pixel rectangles only; recognized text is copied into them and wiped by the core.
[[nodiscard]] pdf::TruePdfOcrPageCallback make_local_ocr_callback(
    const OcrSettings& settings, const std::filesystem::path& private_root, std::uint32_t dpi) {
    return [settings, private_root, dpi](const pdf::TruePdfOcrImagePage& page,
                                        std::stop_token cancellation)
        -> OperationResult<std::vector<pdf::TruePdfOcrTextRectangle>> {
        using OcrError = nudglet::OperationError;
        if (cancellation.stop_requested())
            return OcrError{nudglet::OperationErrorCode::cancelled, "Local OCR was canceled."};
        if (page.width_pixels == 0U || page.height_pixels == 0U ||
            page.row_stride_bytes != static_cast<std::size_t>(page.width_pixels) * 3U ||
            page.rgb24.size() != page.row_stride_bytes * page.height_pixels)
            return OcrError{nudglet::OperationErrorCode::invalid_input,
                            "The rendered page cannot be OCR'd."};
        auto created_workspace = platform::PrivateTemporaryWorkspace::create(private_root);
        if (std::holds_alternative<OcrError>(created_workspace))
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "A private OCR workspace is unavailable."};
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(created_workspace));
        auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
        if (std::holds_alternative<OcrError>(artifact_result))
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "A private OCR artifact path is unavailable."};
        const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
        const auto bytes = std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(page.rgb24.data()), page.rgb24.size()};
        std::string staging_error;
        if (!write_private_snapshot(artifact, bytes, cancellation, staging_error))
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "The OCR image could not be staged privately."};

        nudglet::diagnostics::SearchablePdfPageGeometry geometry;
        geometry.display_width_points =
            static_cast<double>(page.width_pixels) * 72.0 / static_cast<double>(dpi);
        geometry.display_height_points =
            static_cast<double>(page.height_pixels) * 72.0 / static_cast<double>(dpi);
        workers::TesseractOcrWorkerClientOptions client_options;
        client_options.executable = settings.worker;
        workers::TesseractOcrWorkerClient client(std::move(client_options));
        auto recognized = client.recognize_rgb24_page(
            artifact, page.width_pixels, page.height_pixels, page.row_stride_bytes, dpi,
            settings.tessdata, geometry, settings.languages,
            "true-redaction-ocr-page-" + std::to_string(page.page_number), {}, cancellation);
        if (const auto* error = std::get_if<OcrError>(&recognized)) {
            if (cancellation.stop_requested() ||
                error->code == nudglet::OperationErrorCode::cancelled)
                return OcrError{nudglet::OperationErrorCode::cancelled, "Local OCR was canceled."};
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "Local OCR of the rendered page failed."};
        }
        auto& ocr_page = std::get<nudglet::diagnostics::SearchablePdfOcrPage>(recognized);
        struct OcrBlockTextWiper {
            std::vector<nudglet::diagnostics::SearchablePdfOcrBlock>& blocks;
            ~OcrBlockTextWiper() {
                for (auto& block : blocks) wipe_string(block.text);
            }
        } block_text_wiper{ocr_page.blocks};
        if (ocr_page.state == nudglet::diagnostics::SearchablePdfOcrPageState::partial)
            return OcrError{nudglet::OperationErrorCode::unsupported,
                            "Local OCR returned only partial page coverage."};
        if (ocr_page.state == nudglet::diagnostics::SearchablePdfOcrPageState::unavailable)
            return OcrError{nudglet::OperationErrorCode::unsupported,
                            "Local OCR is unavailable for this page."};
        if (ocr_page.state == nudglet::diagnostics::SearchablePdfOcrPageState::failed)
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "Local OCR failed for this page."};

        std::vector<pdf::TruePdfOcrTextRectangle> rectangles;
        rectangles.reserve(ocr_page.blocks.size());
        const double scale = static_cast<double>(dpi) / 72.0;
        for (const auto& block : ocr_page.blocks) {
            pdf::TruePdfOcrTextRectangle rectangle;
            rectangle.text = block.text;
            rectangle.x_pixels = block.x_points * scale;
            rectangle.y_pixels = block.y_points * scale;
            rectangle.width_pixels = block.width_points * scale;
            rectangle.height_pixels = block.height_points * scale;
            rectangles.push_back(std::move(rectangle));
        }
        auto cleaned = workspace.cleanup();
        if (std::holds_alternative<OcrError>(cleaned))
            return OcrError{nudglet::OperationErrorCode::io_error,
                            "Private OCR artifacts could not be cleaned up."};
        return rectangles;
    };
}

struct OcrDiscoveryOutcome {
    std::string summary;
    std::string error;
};

// Runs OCR target discovery for image-only pages that carry text selections and rewrites the
// prepared selections only after every page succeeds. It reports counts and status, never text.
[[nodiscard]] OcrDiscoveryOutcome apply_ocr_target_discovery(
    PreparedState& prepared, const OcrSettings& settings, std::stop_token cancellation) {
    OcrDiscoveryOutcome outcome;
    const auto& facts = prepared.inspection.source_facts;
    if (facts.encrypted) {
        outcome.error =
            "OCR target discovery is unavailable for an encrypted source because the isolated "
            "PDFium renderer does not accept a password.";
        return outcome;
    }
    const bool appearance_present =
        std::any_of(facts.surfaces.begin(), facts.surfaces.end(), [](const auto& item) {
            return item.surface == pdf::TruePdfRedactionSurface::rendered_page_appearance &&
                   item.presence == pdf::TruePdfRedactionSurfacePresence::present;
        });
    if (!appearance_present) {
        outcome.error =
            "OCR target discovery requires the rendered page appearance surface, which preflight "
            "did not find.";
        return outcome;
    }

    std::set<std::uint32_t> candidate_pages;
    std::size_t global_text_selections = 0U;
    for (const auto& selection : prepared.selections) {
        if (selection.kind != pdf::TruePdfRedactionSelectionKind::text) continue;
        // OCR is page-based; a document-global literal stays with embedded-text matching.
        if (selection.page_number) candidate_pages.insert(*selection.page_number);
        else ++global_text_selections;
    }
    if (candidate_pages.empty()) {
        outcome.summary =
            "Image-target OCR is configured, but no page-scoped text selections need pixel-level discovery.";
        return outcome;
    }
    if (candidate_pages.size() > pdf::kTruePdfRedactionMaximumOcrPages) {
        outcome.error = "OCR target discovery would exceed the supported page count.";
        return outcome;
    }

    std::vector<pdf::TruePdfRedactionSelection> generated;
    std::set<std::string> matched_ids;
    std::size_t image_only_pages = 0U;
    std::size_t matched_rectangles = 0U;
    std::size_t unmatched_image_pages = 0U;
    for (const auto page_number : candidate_pages) {
        if (cancellation.stop_requested()) {
            outcome.error = "OCR target discovery was canceled.";
            return outcome;
        }
        auto rendered =
            render_pinned_source_page(prepared, page_number, kOcrRenderDpi, true, cancellation);
        if (const auto* failure = std::get_if<std::string>(&rendered)) {
            outcome.error = *failure;
            return outcome;
        }
        auto data = std::get<PagePreviewData>(std::move(rendered));
        struct PixelWiper {
            std::vector<std::uint8_t>& pixels;
            ~PixelWiper() { wipe_pixels(pixels); }
        } pixel_wiper{data.rgb24};
        struct EmbeddedTextWiper {
            std::string& text;
            ~EmbeddedTextWiper() { wipe_string(text); }
        } embedded_text_wiper{data.text_utf8};
        if (!data.text_utf8.empty()) continue;

        ++image_only_pages;
        pdf::TruePdfOcrTargetDiscoveryRequest request;
        request.page_count = prepared.inspection.page_count;
        request.selections = prepared.selections;
        struct SelectionWiper {
            std::vector<pdf::TruePdfRedactionSelection>& values;
            ~SelectionWiper() { wipe_selections(values); }
        } selection_wiper{request.selections};
        request.selections.insert(request.selections.end(), generated.begin(), generated.end());
        request.pages.push_back(pdf::TruePdfOcrImagePage{
            page_number, data.width, data.height, static_cast<std::size_t>(data.width) * 3U,
            std::span<const std::uint8_t>(data.rgb24.data(), data.rgb24.size())});
        auto discovered = pdf::discover_ocr_redaction_targets(
            request,
            make_local_ocr_callback(settings, prepared.backend_options.private_temporary_root,
                                    kOcrRenderDpi),
            cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&discovered)) {
            if (cancellation.stop_requested() ||
                error->code == nudglet::OperationErrorCode::cancelled)
                outcome.error = "OCR target discovery was canceled.";
            else if (error->code == nudglet::OperationErrorCode::unsupported)
                outcome.error = "Image-target OCR is unavailable: " + error->message;
            else
                outcome.error = "OCR target discovery failed closed for page " +
                                std::to_string(page_number) + ".";
            return outcome;
        }
        auto& result = std::get<pdf::TruePdfOcrTargetDiscovery>(discovered);
        matched_rectangles += result.matched_rectangle_count;
        generated.insert(generated.end(),
                         std::make_move_iterator(result.region_selections.begin()),
                         std::make_move_iterator(result.region_selections.end()));
        matched_ids.insert(result.matched_selection_ids.begin(), result.matched_selection_ids.end());
        if (result.region_count == 0U) ++unmatched_image_pages;
    }

    const std::size_t generated_count = generated.size();
    if (!generated.empty()) {
        for (auto& selection : prepared.selections) {
            if (selection.kind == pdf::TruePdfRedactionSelectionKind::text &&
                matched_ids.contains(selection.id))
                wipe_string(selection.selector_value);
        }
        std::erase_if(prepared.selections, [&matched_ids](const auto& selection) {
            return selection.kind == pdf::TruePdfRedactionSelectionKind::text &&
                   matched_ids.contains(selection.id);
        });
        prepared.selections.insert(prepared.selections.end(),
                                   std::make_move_iterator(generated.begin()),
                                   std::make_move_iterator(generated.end()));
    }
    outcome.summary = "Image-target OCR: " + std::to_string(image_only_pages) +
                      " image-only page(s) examined, " + std::to_string(matched_rectangles) +
                      " matched text rectangle(s), " + std::to_string(generated_count) +
                      " region target(s) added.";
    if (unmatched_image_pages != 0U) {
        outcome.summary.append(" ").append(std::to_string(unmatched_image_pages))
            .append(" image-only page(s) had no OCR match; unmatched text selections remain and may fail closed during redaction.");
    }
    if (global_text_selections != 0U) {
        outcome.summary.append(" ").append(std::to_string(global_text_selections))
            .append(" text selection(s) without a page were left to embedded-text matching.");
    }
    return outcome;
}

[[nodiscard]] bool valid_safe_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > pdf::kTruePdfRedactionMaximumSelectionIdBytes) return false;
    return std::all_of(value.begin(), value.end(), [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
    });
}

[[nodiscard]] std::optional<pdf::TruePdfRedactionSelectionKind> parse_selection_kind(std::string_view value) {
    if (value == "text") return pdf::TruePdfRedactionSelectionKind::text;
    if (value == "image_region") return pdf::TruePdfRedactionSelectionKind::image_region;
    if (value == "annotation") return pdf::TruePdfRedactionSelectionKind::annotation;
    if (value == "metadata_field") return pdf::TruePdfRedactionSelectionKind::metadata_field;
    if (value == "embedded_attachment") return pdf::TruePdfRedactionSelectionKind::embedded_attachment;
    if (value == "hidden_content") return pdf::TruePdfRedactionSelectionKind::hidden_content;
    return std::nullopt;
}

[[nodiscard]] bool allowed_keys(const json& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    return std::all_of(value.begin(), value.end(), [&](const auto& entry) {
        return std::find(allowed.begin(), allowed.end(), entry.key()) != allowed.end();
    });
}

[[nodiscard]] bool read_unsigned(const json& value, std::uint64_t maximum, std::uint64_t& result) {
    if (!value.is_number_integer() && !value.is_number_unsigned()) return false;
    try {
        if (value.is_number_integer() && value.get<std::int64_t>() < 0) return false;
        result = value.get<std::uint64_t>();
        return result <= maximum;
    } catch (const json::exception&) { return false; }
}

[[nodiscard]] bool read_finite_number(const json& value, double& result) {
    if (!value.is_number()) return false;
    result = value.get<double>();
    return std::isfinite(result);
}

[[nodiscard]] ParsedManifest parse_manifest(std::span<const std::byte> bytes) {
    ParsedManifest result;
    if (bytes.empty() || bytes.size() > kMaximumManifestBytes) {
        result.error = "The selection manifest is empty or exceeds 1 MiB.";
        return result;
    }
    std::unordered_map<int, std::unordered_set<std::string>> keys_by_depth;
    bool duplicate_key = false;
    const auto callback = [&keys_by_depth, &duplicate_key](int depth, json::parse_event_t event, json& parsed) {
        if (event == json::parse_event_t::object_start) keys_by_depth[depth].clear();
        else if (event == json::parse_event_t::key && parsed.is_string()) {
            if (!keys_by_depth[depth].insert(parsed.get<std::string>()).second) duplicate_key = true;
        } else if (event == json::parse_event_t::object_end) keys_by_depth.erase(depth);
        return true;
    };
    const auto* first = reinterpret_cast<const char*>(bytes.data());
    json document = json::parse(first, first + bytes.size(), callback, false, false);
    JsonTargetWiper wipe_document{&document};
    if (document.is_discarded() || duplicate_key) {
        result.error = duplicate_key ? "The selection manifest contains a duplicate property."
                                     : "The selection manifest is not valid JSON.";
        return result;
    }
    if (!allowed_keys(document, {"selections", "acknowledge_signature_invalidation"}) ||
        !document.contains("selections") || !document["selections"].is_array() ||
        document["selections"].empty() ||
        document["selections"].size() > pdf::kTruePdfRedactionMaximumSelections ||
        (document.contains("acknowledge_signature_invalidation") &&
         !document["acknowledge_signature_invalidation"].is_boolean())) {
        result.error = "The manifest needs 1–1,000 selections and only supported properties.";
        return result;
    }
    if (document.contains("acknowledge_signature_invalidation"))
        result.acknowledge_signature_invalidation = document["acknowledge_signature_invalidation"].get<bool>();

    std::unordered_set<std::string> ids;
    std::unordered_set<std::string> evidence_ids;
    result.selections.reserve(document["selections"].size());
    for (const auto& item : document["selections"]) {
        if (!allowed_keys(item, {"id", "selector_evidence_id", "kind", "selector_value", "page_number", "region"}) ||
            !item.contains("id") || !item["id"].is_string() ||
            !item.contains("selector_evidence_id") || !item["selector_evidence_id"].is_string() ||
            !item.contains("kind") || !item["kind"].is_string() ||
            !item.contains("selector_value") || !item["selector_value"].is_string()) {
            result.error = "Each selection must contain supported IDs, kind, and selector value fields.";
            return result;
        }
        pdf::TruePdfRedactionSelection selection;
        struct SelectionValueWiper {
            pdf::TruePdfRedactionSelection& value;
            ~SelectionValueWiper() { wipe_string(value.selector_value); }
        } wipe_selection_value{selection};
        selection.id = item["id"].get<std::string>();
        selection.selector_evidence_id = item["selector_evidence_id"].get<std::string>();
        selection.selector_value = item["selector_value"].get<std::string>();
        const auto kind = parse_selection_kind(item["kind"].get<std::string>());
        if (!kind || !valid_safe_id(selection.id) || !valid_safe_id(selection.selector_evidence_id) ||
            selection.selector_value.empty() ||
            selection.selector_value.size() > pdf::kTruePdfRedactionMaximumSelectorBytes ||
            selection.selector_value.find('\0') != std::string::npos ||
            !ids.insert(selection.id).second || !evidence_ids.insert(selection.selector_evidence_id).second) {
            result.error = "Selection IDs must be unique safe IDs, and target values must fit the 4 KiB limit.";
            return result;
        }
        selection.kind = *kind;
        if (item.contains("page_number")) {
            std::uint64_t page{};
            if (!read_unsigned(item["page_number"], pdf::kTruePdfRedactionQpdfMaximumPages, page) || page == 0U) {
                result.error = "Selection page numbers must be between 1 and 1,000.";
                return result;
            }
            selection.page_number = static_cast<std::uint32_t>(page);
        }
        if (item.contains("region")) {
            const auto& region = item["region"];
            if (!allowed_keys(region, {"x", "y", "width", "height"}) || region.size() != 4U) {
                result.error = "A region requires exactly x, y, width, and height.";
                return result;
            }
            pdf::TruePdfNormalizedRegion parsed_region;
            if (!read_finite_number(region["x"], parsed_region.x) ||
                !read_finite_number(region["y"], parsed_region.y) ||
                !read_finite_number(region["width"], parsed_region.width) ||
                !read_finite_number(region["height"], parsed_region.height) ||
                !selection.page_number.has_value() || parsed_region.x < 0.0 || parsed_region.y < 0.0 ||
                parsed_region.width <= 0.0 || parsed_region.height <= 0.0 ||
                parsed_region.x + parsed_region.width > 1.0 ||
                parsed_region.y + parsed_region.height > 1.0) {
                result.error = "A region must have a page and finite normalized bounds within 0–1.";
                return result;
            }
            selection.region = parsed_region;
        }
        if (selection.kind == pdf::TruePdfRedactionSelectionKind::image_region && !selection.region) {
            result.error = "Image-region selections require a bounded normalized region and page number.";
            return result;
        }
        result.selections.push_back(std::move(selection));
    }
    return result;
}

[[nodiscard]] bool read_password_file(const std::filesystem::path& path, std::stop_token cancellation,
                                      std::string& password, std::string& error) {
    if (path.empty()) return true;
    auto loaded = read_bounded_file(path, kMaximumPasswordBytes, cancellation, "Password file");
    if (!loaded) {
        error = "The optional PDF password file could not be read as a bounded regular local file.";
        return false;
    }
    password.assign(reinterpret_cast<const char*>(loaded.bytes.data()), loaded.bytes.size());
    wipe_bytes(loaded.bytes);
    while (!password.empty() && (password.back() == '\n' || password.back() == '\r')) password.pop_back();
    if (password.find('\0') != std::string::npos || password.size() > kMaximumPasswordBytes) {
        wipe_string(password);
        error = "The password file contains unsupported input.";
        return false;
    }
    return true;
}

[[nodiscard]] std::string basename_label(const std::filesystem::path& path) {
    try { return safe_text(path_to_utf8(path.filename()), 180U); }
    catch (const std::exception&) { return "[selected file]"; }
}

[[nodiscard]] std::string selection_row(const pdf::TruePdfRedactionSelection& selection) {
    std::string row = safe_text(selection.id, 64U) + " | " +
        safe_text(pdf::to_string(selection.kind), 32U);
    if (selection.page_number) row.append(" | page ").append(std::to_string(*selection.page_number));
    if (selection.region) {
        row.append(" | region x=").append(std::to_string(selection.region->x))
            .append(" y=").append(std::to_string(selection.region->y))
            .append(" w=").append(std::to_string(selection.region->width))
            .append(" h=").append(std::to_string(selection.region->height));
    }
    row.append(" | target value masked");
    return row;
}

[[nodiscard]] std::string source_preflight_summary(const pdf::TruePdfRedactionPdfInspection& inspection,
                                                    std::size_t source_bytes,
                                                    bool manifest_signature_acknowledgment,
                                                    std::string_view ocr_summary) {
    const auto& facts = inspection.source_facts;
    std::string summary;
    summary.append("qpdf preflight: ").append(inspection.qpdf_warnings_free ? "no parser warnings" : "warnings reported")
        .append("\nSource bytes: ").append(std::to_string(source_bytes))
        .append("\nPages: ").append(std::to_string(inspection.page_count))
        .append("; objects: ").append(std::to_string(inspection.object_count)).append("; ")
        .append(std::to_string(inspection.stream_count)).append(" streams")
        .append("; annotations: ").append(std::to_string(inspection.annotation_count))
        .append("; metadata objects: ").append(std::to_string(inspection.metadata_object_count))
        .append("; embedded files: ").append(std::to_string(inspection.embedded_file_count))
        .append("\nEncrypted: ").append(facts.encrypted ? "yes" : "no")
        .append("; decryption authorized: ").append(facts.decryption_authorized ? "yes" : "no")
        .append("; modification permission: ")
        .append(!facts.modification_permission_known ? "unknown" : facts.modification_allowed ? "allowed" : "denied")
        .append("\nExisting digital signatures: ").append(std::to_string(facts.digital_signature_count))
        .append(facts.digital_signature_count == 0U ? "" : " (they will be invalidated; this tool does not re-sign)")
        .append("\nManifest signature acknowledgment: ")
        .append(manifest_signature_acknowledgment ? "present" : "not present")
        .append("; the desktop still requires an explicit on-screen confirmation for signed sources")
        .append("\n\nRequired surface inventory:");
    for (const auto& surface : facts.surfaces) {
        summary.append("\n• ").append(safe_text(pdf::to_string(surface.surface), 40U)).append(": ")
            .append(safe_text(pdf::to_string(surface.presence), 20U));
        if (surface.presence == pdf::TruePdfRedactionSurfacePresence::present)
            summary.append(" (source units ").append(std::to_string(surface.source_units)).append(")");
    }
    if (!inspection.limitations.empty()) {
        summary.append("\n\nPreflight limitations:");
        for (const auto& limitation : inspection.limitations)
            summary.append("\n• ").append(safe_text(limitation, 360U));
    }
    if (!ocr_summary.empty()) {
        summary.append("\n\n").append(safe_text(ocr_summary, 1'200U));
    }
    summary.append("\n\nThe selection manifest is caller-reviewed input. Its evidence IDs are labels, not proof that a person visually selected each target.");
    return safe_text(summary, 16U << 10U);
}

[[nodiscard]] std::string report_summary(const pdf::TruePdfRedactionReport& report) {
    std::string summary;
    summary.append("Independently verified candidate\n")
        .append("Writer: ").append(safe_text(report.writer_id, 80U))
        .append("\nVerifier: ").append(safe_text(report.verifier_id, 80U))
        .append("\nSource SHA-256: ").append(safe_text(report.source_sha256_hex, 64U))
        .append("\nOutput SHA-256: ").append(safe_text(report.output_sha256_hex, 64U))
        .append("\nInput/output bytes: ").append(std::to_string(report.source_bytes)).append(" / ")
        .append(std::to_string(report.output_bytes))
        .append("\nPages: ").append(std::to_string(report.page_count))
        .append("; selections: ").append(std::to_string(report.selection_count))
        .append("; verified surfaces: ").append(std::to_string(report.verified_surface_count)).append("/7")
        .append("\nAll declared surfaces complete: ").append(report.all_declared_surfaces_complete ? "yes" : "no")
        .append("; zero residual findings: ").append(report.zero_residual_findings ? "yes" : "no")
        .append("; selected content removed: ").append(report.all_selected_content_removed ? "yes" : "no")
        .append("\nSource signatures invalidated: ").append(std::to_string(report.invalidated_source_signature_count))
        .append("; output signatures: ").append(std::to_string(report.output_signature_count))
        .append("\nSource data mutated in memory: ").append(report.source_data_mutated ? "yes" : "no")
        .append("\n\nLimits and disclosures:\n").append(safe_text(report.limitations, 5'000U))
        .append("\n\nThese are the configured backend's independent attestations for the exact candidate bytes. They are not a claim of complete PDF redaction beyond the reported checks and limitations. Review the resulting PDF before sharing.");
    return safe_text(summary, 8'000U);
}

[[nodiscard]] bool write_new_verified_pdf(const std::filesystem::path& path,
                                           std::span<const std::byte> bytes,
                                           std::stop_token cancellation, std::string& error) {
    if (bytes.empty() || bytes.size() > pdf::kTruePdfRedactionMaximumOutputBytes ||
        path.empty() || !path.is_absolute() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes ||
        remote_or_unclassified(path)) {
        error = "Choose an absolute output path and a nonempty candidate within the 256 MiB output cap.";
        return false;
    }
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
    });
    if (extension != ".pdf") {
        error = "The new output filename must end in .pdf.";
        return false;
    }
    if (cancellation.stop_requested()) {
        error = "Saving the verified output was canceled before file creation.";
        return false;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "The output path already exists. Choose a new destination; existing files are never replaced."
            : "The new PDF could not be created with exclusive no-overwrite access.";
        return false;
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; break; }
        const auto amount = static_cast<DWORD>(std::min(kReadWriteChunkBytes, bytes.size() - offset));
        DWORD written{};
        if (!WriteFile(file, bytes.data() + offset, amount, &written, nullptr) || written == 0U) {
            success = false;
            break;
        }
        offset += written;
    }
    if (success && !FlushFileBuffers(file)) success = false;
    LARGE_INTEGER size{};
    if (success && (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(size.QuadPart) != bytes.size())) success = false;
    if (success && SetFilePointer(file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER &&
        GetLastError() != NO_ERROR) success = false;
    std::vector<std::byte> readback;
    struct ReadbackWiper { std::vector<std::byte>& bytes; ~ReadbackWiper() { wipe_bytes(bytes); } } wipe{readback};
    if (success) {
        readback.resize(bytes.size());
        offset = 0U;
        while (offset < readback.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            const auto amount = static_cast<DWORD>(std::min(kReadWriteChunkBytes, readback.size() - offset));
            DWORD received{};
            if (!ReadFile(file, readback.data() + offset, amount, &received, nullptr) || received == 0U) {
                success = false;
                break;
            }
            offset += received;
        }
        if (success && !std::equal(readback.begin(), readback.end(), bytes.begin(), bytes.end())) success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(file);
    if (!success) {
        error = cancellation.stop_requested()
            ? "Saving was canceled or readback failed; the partial new output was removed."
            : "The candidate failed exact readback verification; the partial new output was removed.";
        return false;
    }
#else
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "The output path already exists. Choose a new destination; existing files are never replaced."
                                : "The new PDF could not be created with exclusive no-overwrite access.";
        return false;
    }
    bool success = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { success = false; break; }
        const auto amount = std::min(kReadWriteChunkBytes, bytes.size() - offset);
        const auto written = ::write(descriptor, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { success = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(descriptor) != 0) success = false;
    struct stat created{};
    const bool identity = ::fstat(descriptor, &created) == 0 && S_ISREG(created.st_mode) && created.st_nlink == 1;
    if (success && (!identity || created.st_size < 0 || static_cast<std::uint64_t>(created.st_size) != bytes.size()))
        success = false;
    std::vector<std::byte> readback;
    struct ReadbackWiper { std::vector<std::byte>& bytes; ~ReadbackWiper() { wipe_bytes(bytes); } } wipe{readback};
    if (success) {
        readback.resize(bytes.size());
        offset = 0U;
        while (offset < readback.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            const auto amount = std::min(kReadWriteChunkBytes, readback.size() - offset);
            const auto received = ::pread(descriptor, readback.data() + offset, amount, static_cast<off_t>(offset));
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0) { success = false; break; }
            offset += static_cast<std::size_t>(received);
        }
        if (success && !std::equal(readback.begin(), readback.end(), bytes.begin(), bytes.end())) success = false;
    }
    struct stat created_identity{};
    const bool have_identity = ::fstat(descriptor, &created_identity) == 0;
    ::close(descriptor);
    if (!success) {
        struct stat current{};
        const bool same_file = have_identity && ::lstat(path.c_str(), &current) == 0 &&
            current.st_dev == created_identity.st_dev && current.st_ino == created_identity.st_ino;
        const bool removed = same_file && ::unlink(path.c_str()) == 0;
        error = removed ? "Saving was canceled or readback failed; the partial new output was removed."
                        : "The new output failed exact readback and its partial file could not be safely removed.";
        return false;
    }
#endif
    error = "The verified candidate was created as a new file, flushed, and compared byte-for-byte on readback.";
    return true;
}

} // namespace

class TruePdfRedactionWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        clear_prepared();
        clear_candidate();
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_) {
                completed.emplace(std::move(*self->completion_));
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->prepared) {
                self->clear_prepared();
                self->prepared_.emplace(std::move(*completed->prepared));
                self->show_preflight();
            }
            if (completed->restored_prepared) {
                self->prepared_.emplace(std::move(*completed->restored_prepared));
                self->update_controls();
            }
            if (completed->page_preview_finished) {
                if (!completed->page_preview_pixels.empty()) {
                    self->install_page_preview(std::move(completed->page_preview_pixels),
                                               completed->page_preview_width,
                                               completed->page_preview_height,
                                               completed->page_preview_number,
                                               completed->page_preview_count);
                } else {
                    self->page_preview_status_->copy_label(safe_text(completed->status, 600U).c_str());
                }
            }
            if (completed->report) {
                self->clear_candidate();
                self->report_ = std::move(*completed->report);
                self->candidate_bytes_ = std::move(completed->candidate_bytes);
                self->show_verified_report();
            }
            if (completed->save_finished) {
                self->save_status_->value(safe_text(completed->status, 900U).c_str());
                if (completed->save_succeeded) {
                    if (self->candidate_bytes_ && self->candidate_bytes_.use_count() == 1)
                        wipe_bytes(*self->candidate_bytes_);
                    self->candidate_bytes_.reset();
                    self->output_reviewed_ = false;
                    self->output_review_->value(0);
                    self->update_controls();
                }
            }
            if (!completed->prepared && !completed->report && !completed->save_finished) {
                if (self->busy_stage_ == BusyStage::preflight) self->clear_prepared();
                if (self->busy_stage_ == BusyStage::redact) {
                    self->clear_prepared();
                    self->review_selections_->value(0);
                    self->selections_reviewed_ = false;
                    self->signature_ack_->value(0);
                    self->signature_acknowledged_ = false;
                    self->update_controls();
                }
                self->set_status(completed->status);
                if (self->busy_stage_ == BusyStage::preflight) {
                    self->preflight_summary_->value(safe_text(completed->status, 3'000U).c_str());
                } else if (self->busy_stage_ == BusyStage::redact) {
                    self->verified_summary_->value(safe_text(completed->status, 3'000U).c_str());
                    self->review_tabs_->value(self->verified_tab_);
                }
            }
            if (completed->save_finished && !completed->save_succeeded)
                self->set_status(completed->status);
        }
        if (self->busy_) {
            self->poll_scheduled_ = true;
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
        }
    }

private:
    enum class BusyStage { none, preflight, page_preview, redact, save };

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(action_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = std::max(parent_->w(), 620);
        const int height = std::max(parent_->h(), 720);
        const int left = x + 14;
        const int full = width - 28;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "True PDF Redaction");
        page_->begin();
        auto* title = new Fl_Box(left, y + 6, full, 28, "True PDF Redaction");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);
        auto* disclosure = new Fl_Box(left, y + 35, full, 42,
            "Uses a reviewed JSON manifest with an isolated-worker source-page preview. Page review does not edit selections or replace manifest review. The source stays unchanged.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(11);

        source_button_ = add_button(left, y + 82, 142, "Choose source PDF…", Action::choose_source);
        source_label_ = new Fl_Box(left + 150, y + 82, std::max(100, full - 150), 28, "No source selected");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        manifest_button_ = add_button(left, y + 114, 142, "Choose manifest…", Action::choose_manifest);
        manifest_label_ = new Fl_Box(left + 150, y + 114, std::max(100, full - 150), 28, "No selection manifest selected");
        manifest_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        worker_button_ = add_button(left, y + 146, 142, "Choose PDFium worker…", Action::choose_worker);
        worker_label_ = new Fl_Box(left + 150, y + 146, std::max(100, full - 150), 28,
                                   "Separate local nudglet-worker-pdf required");
        worker_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        password_button_ = add_button(left, y + 178, 142, "Choose password file…", Action::choose_password);
        password_label_ = new Fl_Box(left + 150, y + 178, std::max(170, full - 318), 28,
                                     "Optional; password contents and filename hidden");
        password_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        clear_password_button_ = add_button(left + full - 144, y + 178, 144, "Clear password file", Action::clear_password);
        clear_password_button_->deactivate();

        ocr_worker_button_ = add_button(left, y + 210, 142, "Choose OCR worker…", Action::choose_ocr_worker);
        ocr_tessdata_button_ = add_button(left + 150, y + 210, 132, "Choose tessdata…", Action::choose_tessdata);
        auto* languages_label = new Fl_Box(left + 292, y + 213, 68, 24, "Languages");
        languages_label->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        languages_label->labelsize(11);
        ocr_languages_input_ = new Fl_Input(left + 364, y + 210, 110, 30);
        ocr_languages_input_->maximum_size(120);
        ocr_languages_input_->textsize(11);
        bind(ocr_languages_input_, Action::ocr_settings_changed);

        signature_ack_ = new Fl_Check_Button(left, y + 244, full, 24,
            "I understand detected source signatures will be invalidated; this operation cannot re-sign the PDF");
        signature_ack_->deactivate();
        bind(signature_ack_, Action::signature_ack_changed);

        preflight_button_ = add_button(left, y + 276, 176, "Preflight source & manifest", Action::preflight, true);
        redact_button_ = add_button(left + 184, y + 276, 156, "Redact & verify", Action::redact, true);
        redact_button_->deactivate();
        cancel_button_ = add_button(left + 348, y + 276, 82, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 438, y + 276, std::max(120, full - 438), 36,
                             "No percentage progress is available from the local PDF workers.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(10);

        const int tabs_y = y + 320;
        const int tabs_height = height - 334;
        review_tabs_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        review_tabs_->begin();
        selections_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Selections");
        selections_tab_->begin();
        auto* selection_note = new Fl_Box(left + 10, tabs_y + 30, full - 20, 52,
            "The manifest defines exact target literals and regions. Review it and the source yourself; values are masked here. Page previews are contextual, region outlines are reference-only, and evidence IDs do not prove selection. Matching occurs during Redact & verify.");
        selection_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        selection_note->labelsize(11);
        selections_ = new Fl_Browser(left + 10, tabs_y + 86, full - 20, std::max(100, tabs_height - 228));
        selections_->textsize(11);
        bind(selections_, Action::selection_selected);
        selection_detail_ = new Fl_Multiline_Output(left + 10, tabs_y + tabs_height - 130, full - 20, 60,
                                                    "Selected manifest entry");
        selection_detail_->align(FL_ALIGN_TOP_LEFT);
        selection_detail_->textsize(11);
        review_selections_ = new Fl_Check_Button(left + 10, tabs_y + tabs_height - 65, full - 20, 30,
            "I reviewed the exact manifest target scope and accept its stated page-level effects");
        bind(review_selections_, Action::selection_review_changed);
        review_selections_->deactivate();
        selections_tab_->end();

        page_preview_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Visual page review");
        page_preview_tab_->begin();
        auto* page_preview_note = new Fl_Box(left + 10, tabs_y + 30, full - 20, 54,
            "Review one source page rendered by the separately installed PDFium worker. A selected image-region manifest entry is outlined for reference only; this view does not edit selection coordinates, establish selector evidence, or perform OCR.");
        page_preview_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_preview_note->labelsize(11);
        previous_page_button_ = add_button(left + 10, tabs_y + 90, 82, "Previous", Action::previous_source_page);
        page_number_input_ = new Fl_Input(left + 100, tabs_y + 92, 72, 25, "Page");
        page_number_input_->maximum_size(4);
        page_number_input_->value("1");
        page_number_input_->textsize(11);
        next_page_button_ = add_button(left + 180, tabs_y + 90, 70, "Next", Action::next_source_page);
        page_preview_button_ = add_button(left + 258, tabs_y + 90, 142, "Show source page", Action::show_source_page, true);
        page_preview_status_ = new Fl_Box(left + 10, tabs_y + 126, full - 20, 34,
                                          "Preflight a source PDF before reviewing a page.");
        page_preview_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_preview_status_->labelsize(10);
        page_preview_box_ = new Fl_Box(left + 10, tabs_y + 164, full - 20, std::max(180, tabs_height - 184),
                                       "No source page preview is loaded.");
        page_preview_box_->box(FL_DOWN_BOX);
        page_preview_box_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_preview_box_->labelsize(11);
        page_preview_tab_->end();

        preflight_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Source coverage");
        preflight_tab_->begin();
        preflight_summary_ = new Fl_Multiline_Output(left + 10, tabs_y + 31, full - 20, tabs_height - 48,
                                                      "Bounded source preflight and coverage");
        preflight_summary_->align(FL_ALIGN_TOP_LEFT);
        preflight_summary_->textsize(11);
        preflight_summary_->value("No PDF preflight has completed.");
        preflight_tab_->end();

        verified_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Verification review");
        verified_tab_->begin();
        verified_summary_ = new Fl_Multiline_Output(left + 10, tabs_y + 31, full - 20, tabs_height - 142,
                                                      "Candidate attestations and limitations");
        verified_summary_->align(FL_ALIGN_TOP_LEFT);
        verified_summary_->textsize(11);
        verified_summary_->value("No candidate has passed independent verification.");
        output_button_ = add_button(left + 10, tabs_y + tabs_height - 99, 170,
                                    "Choose new output…", Action::choose_output);
        output_label_ = new Fl_Box(left + 190, tabs_y + tabs_height - 99, std::max(90, full - 370), 30,
                                   "No output path chosen");
        output_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        output_review_ = new Fl_Check_Button(left + 10, tabs_y + tabs_height - 66, full - 20, 27,
            "I reviewed the verification report and limitations before saving this new PDF");
        bind(output_review_, Action::output_review_changed);
        output_review_->deactivate();
        save_button_ = add_button(left + 10, tabs_y + tabs_height - 34, 188,
                                  "Save verified new PDF", Action::save_output, true);
        save_button_->deactivate();
        save_status_ = new Fl_Multiline_Output(left + 210, tabs_y + tabs_height - 38,
                                               std::max(100, full - 220), 38, "Output status");
        save_status_->align(FL_ALIGN_TOP_LEFT);
        save_status_->textsize(10);
        save_status_->value("No output has been written.");
        verified_tab_->end();
        review_tabs_->end();
        page_->end();
        parent_->end();

        clear_review_state();
        set_controls(true);
        review_tabs_->value(selections_tab_);
    }

    void set_status(std::string_view text) {
        const std::string display = "Status: " + safe_text(text, 300U);
        status_->copy_label(display.c_str());
    }

    void set_controls(bool enabled) {
        for (auto* widget : {static_cast<Fl_Widget*>(source_button_), static_cast<Fl_Widget*>(manifest_button_),
                             static_cast<Fl_Widget*>(worker_button_), static_cast<Fl_Widget*>(password_button_),
                             static_cast<Fl_Widget*>(clear_password_button_), static_cast<Fl_Widget*>(preflight_button_),
                             static_cast<Fl_Widget*>(ocr_worker_button_), static_cast<Fl_Widget*>(ocr_tessdata_button_),
                             static_cast<Fl_Widget*>(ocr_languages_input_),
                             static_cast<Fl_Widget*>(previous_page_button_), static_cast<Fl_Widget*>(next_page_button_),
                             static_cast<Fl_Widget*>(page_preview_button_), static_cast<Fl_Widget*>(page_number_input_)}) {
            if (enabled) widget->activate(); else widget->deactivate();
        }
        if (enabled) cancel_button_->deactivate(); else cancel_button_->activate();
        update_controls();
        if (!enabled) {
            redact_button_->deactivate();
            output_button_->deactivate();
            output_review_->deactivate();
            save_button_->deactivate();
        }
    }

    void update_controls() {
        const bool has_prepared = prepared_.has_value();
        const bool preview_available = has_prepared && !prepared_->inspection.source_facts.encrypted;
        if (!busy_ && preview_available) {
            previous_page_button_->activate();
            next_page_button_->activate();
            page_preview_button_->activate();
            page_number_input_->activate();
        } else {
            previous_page_button_->deactivate();
            next_page_button_->deactivate();
            page_preview_button_->deactivate();
            page_number_input_->deactivate();
        }
        if (!busy_ && has_prepared) review_selections_->activate();
        else review_selections_->deactivate();
        const bool signature_required = has_prepared && prepared_->inspection.source_facts.digital_signature_count != 0U;
        if (!has_prepared && busy_stage_ == BusyStage::page_preview) signature_ack_->deactivate();
        else if (!busy_ && signature_required) signature_ack_->activate();
        else if (!signature_required) { signature_ack_->deactivate(); signature_ack_->value(0); signature_acknowledged_ = false; }
        else signature_ack_->deactivate();
        const bool signature_ready = !signature_required || signature_acknowledged_;
        const bool source_eligible = source_and_selections_eligible();
        if (!busy_ && source_eligible && selections_reviewed_ && signature_ready) redact_button_->activate();
        else redact_button_->deactivate();

        const bool has_candidate = candidate_bytes_ && !candidate_bytes_->empty() && report_.has_value();
        if (!busy_ && has_candidate) output_button_->activate(); else output_button_->deactivate();
        if (!busy_ && has_candidate) output_review_->activate(); else output_review_->deactivate();
        const bool output_path_present = !output_path_.empty();
        if (!busy_ && has_candidate && output_path_present && output_reviewed_) save_button_->activate();
        else save_button_->deactivate();
    }

    [[nodiscard]] bool source_and_selections_eligible() const {
        if (!prepared_) return false;
        const auto& inspection = prepared_->inspection;
        const auto& facts = inspection.source_facts;
        if (!inspection.qpdf_warnings_free || !facts.structurally_valid ||
            !facts.modification_permission_known || !facts.modification_allowed ||
            (facts.encrypted && !facts.decryption_authorized)) return false;
        const auto has = [&](pdf::TruePdfRedactionSurface surface) {
            return std::any_of(facts.surfaces.begin(), facts.surfaces.end(), [surface](const auto& item) {
                return item.surface == surface && item.presence == pdf::TruePdfRedactionSurfacePresence::present;
            });
        };
        for (const auto& selection : prepared_->selections) {
            switch (selection.kind) {
            case pdf::TruePdfRedactionSelectionKind::text:
                if (!has(pdf::TruePdfRedactionSurface::extracted_text) ||
                    !has(pdf::TruePdfRedactionSurface::content_streams)) return false;
                break;
            case pdf::TruePdfRedactionSelectionKind::image_region:
                if (!has(pdf::TruePdfRedactionSurface::rendered_page_appearance) ||
                    !has(pdf::TruePdfRedactionSurface::content_streams)) return false;
                break;
            case pdf::TruePdfRedactionSelectionKind::annotation:
                if (!has(pdf::TruePdfRedactionSurface::annotations) ||
                    !has(pdf::TruePdfRedactionSurface::rendered_page_appearance) ||
                    !has(pdf::TruePdfRedactionSurface::content_streams)) return false;
                break;
            case pdf::TruePdfRedactionSelectionKind::metadata_field:
                if (!has(pdf::TruePdfRedactionSurface::metadata)) return false;
                break;
            case pdf::TruePdfRedactionSelectionKind::embedded_attachment:
                if (!has(pdf::TruePdfRedactionSurface::embedded_attachments)) return false;
                break;
            case pdf::TruePdfRedactionSelectionKind::hidden_content:
                if (!has(pdf::TruePdfRedactionSurface::hidden_text) ||
                    !has(pdf::TruePdfRedactionSurface::content_streams)) return false;
                break;
            }
        }
        return true;
    }

    void clear_prepared() {
        prepared_.reset();
        clear_page_preview();
        selections_->clear();
        selections_->deactivate();
        selection_detail_->value("Preflight the source and manifest to load masked selections.");
        review_selections_->value(0);
        selections_reviewed_ = false;
        signature_ack_->value(0);
        signature_acknowledged_ = false;
    }

    void clear_candidate() {
        if (candidate_bytes_ && candidate_bytes_.use_count() == 1) wipe_bytes(*candidate_bytes_);
        candidate_bytes_.reset();
        report_.reset();
        verified_summary_->value("No candidate has passed independent verification.");
        output_review_->value(0);
        output_reviewed_ = false;
        save_status_->value("No output has been written.");
        update_controls();
    }

    void clear_review_state() {
        clear_prepared();
        clear_candidate();
        preflight_summary_->value("No PDF preflight has completed.");
        output_path_.clear();
        output_label_->copy_label("No output path chosen");
    }

    void clear_page_preview() {
        if (page_preview_box_ != nullptr) page_preview_box_->image(nullptr);
        page_preview_image_.reset();
        wipe_pixels(page_preview_display_pixels_);
        current_preview_page_ = 0U;
        current_preview_region_.reset();
        if (page_preview_box_ != nullptr) {
            page_preview_box_->copy_label("No source page preview is loaded.");
            page_preview_box_->redraw();
        }
        if (page_preview_status_ != nullptr)
            page_preview_status_->copy_label("Preflight a source PDF before reviewing a page.");
    }

    void invalidate_inputs(std::string_view reason) {
        clear_review_state();
        set_status(reason);
        update_controls();
    }

    [[nodiscard]] std::optional<std::filesystem::path> choose_file(Fl_Native_File_Chooser::Type type,
                                                                   std::string_view title,
                                                                   const char* filter) {
        Fl_Native_File_Chooser chooser;
        const std::string title_text(title);
        chooser.title(title_text.c_str());
        chooser.type(type);
        chooser.options(0);
        if (filter != nullptr) chooser.filter(filter);
        const auto result = chooser.show();
        if (result != 0 || chooser.filename() == nullptr) return std::nullopt;
        return path_from_utf8(chooser.filename());
    }

    void choose_source() {
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_FILE,
                                      "Choose one local source PDF (maximum 128 MiB)",
                                      "PDF documents\t*.pdf\nAll files\t*");
        if (!path) return;
        std::string error;
        if (!valid_regular_local_path(*path, "Source PDF", error)) { set_status(error); return; }
        source_path_ = *path;
        source_label_->copy_label(basename_label(*path).c_str());
        invalidate_inputs("Source changed. Prior preflight, candidate, and review acknowledgments were cleared.");
    }

    void choose_manifest() {
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_FILE,
                                      "Choose a reviewed JSON selection manifest (maximum 1 MiB)",
                                      "JSON files\t*.json\nAll files\t*");
        if (!path) return;
        std::string error;
        if (!valid_regular_local_path(*path, "Selection manifest", error)) { set_status(error); return; }
        manifest_path_ = *path;
        manifest_label_->copy_label(basename_label(*path).c_str());
        invalidate_inputs("Manifest changed. Prior selections, candidate, and review acknowledgments were cleared.");
    }

    void choose_worker() {
#if defined(_WIN32)
        constexpr const char* filter = "PDFium worker\tnudglet-worker-pdf.exe\nExecutable files\t*.exe\nAll files\t*";
#else
        constexpr const char* filter = "PDFium worker\tnudglet-worker-pdf\nAll files\t*";
#endif
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_FILE,
                                      "Choose the separately installed local PDFium worker", filter);
        if (!path) return;
        std::string error;
        if (!valid_regular_local_path(*path, "PDFium worker", error)) { set_status(error); return; }
        worker_path_ = *path;
        worker_label_->copy_label(basename_label(*path).c_str());
        invalidate_inputs("PDFium worker changed. Prior preflight, candidate, and review acknowledgments were cleared.");
    }

    void choose_password() {
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_FILE,
                                      "Choose an optional local password file (maximum 4 KiB)",
                                      "Password text\t*.txt\nAll files\t*");
        if (!path) return;
        std::string error;
        if (!valid_regular_local_path(*path, "Password file", error)) { set_status(error); return; }
        password_path_ = *path;
        password_label_->copy_label("Password file selected; name and contents hidden");
        clear_password_button_->activate();
        invalidate_inputs("Password file changed. Prior source facts and candidate were cleared.");
    }

    void clear_password_file() {
        password_path_.reset();
        password_label_->copy_label("Optional; password contents and filename hidden");
        clear_password_button_->deactivate();
        invalidate_inputs("Password file cleared. Prior source facts and candidate were cleared.");
    }

    void choose_ocr_worker() {
#if defined(_WIN32)
        constexpr const char* filter = "OCR worker\tnudglet-worker-ocr.exe\nExecutable files\t*.exe\nAll files\t*";
#else
        constexpr const char* filter = "OCR worker\tnudglet-worker-ocr\nAll files\t*";
#endif
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_FILE,
                                      "Choose the separately installed local OCR worker", filter);
        if (!path) return;
        std::string error;
        if (!valid_regular_local_path(*path, "OCR worker", error)) { set_status(error); return; }
        ocr_worker_path_ = *path;
        invalidate_inputs("OCR worker changed. Prior preflight, candidate, and review acknowledgments were cleared.");
    }

    void choose_tessdata() {
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_DIRECTORY,
                                      "Choose a local Tesseract tessdata folder", nullptr);
        if (!path) return;
        std::string error;
        if (!valid_local_directory(*path, "Tessdata folder", error)) { set_status(error); return; }
        tessdata_path_ = *path;
        invalidate_inputs("Tessdata folder changed. Prior preflight, candidate, and review acknowledgments were cleared.");
    }

    void preflight() {
        if (source_path_.empty() || manifest_path_.empty() || worker_path_.empty()) {
            set_status("Choose a source PDF, selection manifest, and separately installed PDFium worker first.");
            return;
        }
        if (worker_path_ == source_path_ || worker_path_ == manifest_path_) {
            set_status("The PDFium worker must be a separate executable file.");
            return;
        }
        const auto ocr_worker = ocr_worker_path_;
        const auto ocr_tessdata = tessdata_path_;
        const std::string ocr_languages_text =
            ocr_languages_input_->value() == nullptr ? std::string{} : std::string(ocr_languages_input_->value());
        const bool any_ocr_setting =
            !ocr_worker.empty() || !ocr_tessdata.empty() || !ocr_languages_text.empty();
        if (any_ocr_setting &&
            (ocr_worker.empty() || ocr_tessdata.empty() || ocr_languages_text.empty())) {
            set_status("Local OCR needs an OCR worker, a tessdata folder, and at least one installed language ID; clear all three to continue without OCR.");
            return;
        }
        clear_prepared();
        clear_candidate();
        output_path_.clear();
        output_label_->copy_label("No output path chosen");
        preflight_summary_->value("Preflight is reading the selected source and manifest. No output is written at this stage.");
        const auto source = source_path_;
        const auto manifest = manifest_path_;
        const auto worker = worker_path_;
        const auto password_file = password_path_;
        launch([source, manifest, worker, password_file, ocr_worker, ocr_tessdata, ocr_languages_text](std::stop_token token) {
            Completion completion;
            std::string worker_error;
            if (!valid_regular_local_path(worker, "PDFium worker", worker_error)) {
                completion.status = std::move(worker_error);
                return completion;
            }
            std::optional<OcrSettings> ocr_settings;
            if (!ocr_worker.empty()) {
                std::string ocr_error;
                if (!valid_regular_local_path(ocr_worker, "OCR worker", ocr_error)) {
                    completion.status = std::move(ocr_error);
                    return completion;
                }
                if (!valid_local_directory(ocr_tessdata, "Tessdata folder", ocr_error)) {
                    completion.status = std::move(ocr_error);
                    return completion;
                }
                OcrSettings settings;
                settings.worker = ocr_worker;
                settings.tessdata = ocr_tessdata;
                if (!parse_ocr_languages(ocr_languages_text, settings.languages)) {
                    completion.status = "Enter 1-16 installed Tesseract language IDs separated by commas.";
                    return completion;
                }
                ocr_settings = std::move(settings);
            }
            auto source_read = read_bounded_file(source, pdf::kTruePdfRedactionQpdfMaximumInputBytes,
                                                 token, "Source PDF");
            struct BytesGuard { std::vector<std::byte>& bytes; ~BytesGuard() { wipe_bytes(bytes); } } source_guard{source_read.bytes};
            if (!source_read) { completion.status = source_read.error; return completion; }
            auto manifest_read = read_bounded_file(manifest, kMaximumManifestBytes, token, "Selection manifest");
            BytesGuard manifest_guard{manifest_read.bytes};
            if (!manifest_read) { completion.status = manifest_read.error; return completion; }
            auto parsed = parse_manifest(manifest_read.bytes);
            wipe_bytes(manifest_read.bytes);
            if (!parsed) { completion.status = parsed.error; return completion; }
            std::string password;
            struct StringGuard { std::string& value; ~StringGuard() { wipe_string(value); } } password_guard{password};
            std::string password_error;
            if (password_file && !read_password_file(*password_file, token, password, password_error)) {
                completion.status = std::move(password_error);
                return completion;
            }
            if (token.stop_requested()) { completion.status = "Preflight was canceled before qpdf parsing."; return completion; }
            auto cache = platform::ensure_user_application_directory(platform::ApplicationDirectoryKind::cache);
            if (const auto* error = std::get_if<nudglet::OperationError>(&cache)) {
                completion.status = "A private per-user cache is unavailable for temporary PDF and render staging.";
                return completion;
            }
            pdf::TruePdfRedactionQpdfBackendOptions options;
            options.decryption_password = std::move(password);
            struct PasswordWiper { std::string& value; ~PasswordWiper() { wipe_string(value); } } wipe_backend_password{options.decryption_password};
            options.private_temporary_root = std::get<std::filesystem::path>(std::move(cache));
            options.pdfium.executable = worker;
            options.maximum_input_bytes = pdf::kTruePdfRedactionQpdfMaximumInputBytes;
            options.pdfium.maximum_input_bytes = pdf::kTruePdfRedactionQpdfMaximumInputBytes;
            options.pdfium.maximum_pages = static_cast<std::uint32_t>(pdf::kTruePdfRedactionQpdfMaximumPages);

            auto inspected = pdf::inspect_true_pdf_redaction_pdf(source_read.bytes, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                wipe_string(options.decryption_password);
                if (error->code == nudglet::OperationErrorCode::cancelled)
                    completion.status = "Source preflight was canceled. No selection report is available.";
                else if (error->code == nudglet::OperationErrorCode::permission_denied)
                    completion.status = "The PDF password or modification permission does not allow this operation.";
                else completion.status = "qpdf could not safely preflight every required source surface.";
                return completion;
            }
            PreparedState prepared;
            prepared.source_bytes = std::move(source_read.bytes);
            prepared.selections = std::move(parsed.selections);
            prepared.backend_options = std::move(options);
            prepared.inspection = std::get<pdf::TruePdfRedactionPdfInspection>(std::move(inspected));
            prepared.manifest_acknowledged_signature_invalidation = parsed.acknowledge_signature_invalidation;
            if (ocr_settings) {
                auto ocr_outcome = apply_ocr_target_discovery(prepared, *ocr_settings, token);
                prepared.ocr_summary = std::move(ocr_outcome.summary);
                if (!ocr_outcome.error.empty()) {
                    completion.status = std::move(ocr_outcome.error);
                    return completion;
                }
            }
            completion.status = prepared.ocr_summary.empty()
                ? "Preflight completed. Review every masked selection and the source coverage before redacting."
                : "Preflight completed with image-target OCR. Review every masked selection and the source coverage before redacting.";
            completion.prepared.emplace(std::move(prepared));
            return completion;
        }, BusyStage::preflight,
           "Reading source and manifest, then checking the bounded qpdf surface inventory…");
    }

    void start_redaction() {
        if (!prepared_ || !selections_reviewed_) {
            set_status("Complete source preflight and explicitly review the exact selection scope first.");
            return;
        }
        const bool signatures = prepared_->inspection.source_facts.digital_signature_count != 0U;
        if (signatures && !signature_acknowledged_) {
            set_status("A signed PDF requires explicit signature-invalidation acknowledgment before redaction.");
            return;
        }
        PreparedState operation(std::move(*prepared_));
        prepared_.reset();
        clear_page_preview();
        launch([operation = std::move(operation), signature_ack = signature_acknowledged_](std::stop_token token) mutable {
            Completion completion;
            pdf::TruePdfRedactionRequest request;
            request.source_pdf_bytes = operation.source_bytes;
            request.source_facts = operation.inspection.source_facts;
            request.selections = std::move(operation.selections);
            struct SelectionGuard { std::vector<pdf::TruePdfRedactionSelection>& values; ~SelectionGuard() { wipe_selections(values); } }
                selection_guard{request.selections};
            pdf::TruePdfRedactionOptions options;
            options.acknowledge_signature_invalidation = signature_ack;
            auto redacted = pdf::redact_pdf_true_with_qpdf(request, operation.backend_options, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&redacted)) {
                if (error->code == nudglet::OperationErrorCode::cancelled)
                    completion.status = "Redaction or independent verification was canceled. No candidate is available.";
                else if (error->code == nudglet::OperationErrorCode::not_found)
                    completion.status = "A requested target was not confirmed on the specified source surface. No candidate is available.";
                else if (error->code == nudglet::OperationErrorCode::permission_denied)
                    completion.status = "PDF permissions or password authorization did not allow redaction.";
                else completion.status = "Redaction did not pass all required checks. No candidate is available.";
                return completion;
            }
            auto report = std::get<pdf::TruePdfRedactionReport>(std::move(redacted));
            completion.candidate_bytes = std::make_shared<std::vector<std::byte>>(
                std::move(report.redacted_pdf_bytes));
            report.redacted_pdf_bytes.clear();
            completion.report.emplace(std::move(report));
            completion.status = "The backend returned an independently verified candidate. Review attestations and limitations before saving.";
            return completion;
        }, BusyStage::redact,
           "Redacting selected content, removing document-global surfaces, then independently verifying the candidate…");
        signature_acknowledged_ = false;
        selections_reviewed_ = false;
        update_controls();
    }

    void choose_output() {
        if (!candidate_bytes_ || candidate_bytes_->empty()) { set_status("No verified candidate is available to save."); return; }
        const auto path = choose_file(Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
                                      "Choose a new PDF path; existing files will never be replaced",
                                      "PDF documents\t*.pdf");
        if (!path) return;
        if (!path->is_absolute() || path->native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
            set_status("Choose an absolute output path no longer than 16 KiB.");
            return;
        }
        output_path_ = *path;
        output_label_->copy_label(basename_label(*path).c_str());
        output_review_->value(0);
        output_reviewed_ = false;
        save_status_->value("Review the verification report and acknowledge it before saving.");
        update_controls();
    }

    void save_output() {
        if (!candidate_bytes_ || candidate_bytes_->empty() || !report_ || !output_reviewed_ || output_path_.empty()) {
            set_status("A verified candidate, new path, and explicit report review are required before saving.");
            return;
        }
        const auto destination = output_path_;
        const std::shared_ptr<const std::vector<std::byte>> bytes = candidate_bytes_;
        launch([destination, bytes](std::stop_token token) {
            Completion completion;
            std::string message;
            completion.save_succeeded = write_new_verified_pdf(destination, *bytes, token, message);
            completion.save_finished = true;
            completion.status = std::move(message);
            return completion;
        }, BusyStage::save, "Creating a new output exclusively and verifying exact saved bytes…");
    }

    template <typename Work>
    void launch(Work work, BusyStage stage, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        busy_stage_ = stage;
        set_controls(false);
        set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion completed;
            try { completed = work(token); }
            catch (const std::exception&) {
                completed.status = "The local PDF operation stopped after an internal processing error.";
            } catch (...) {
                completed.status = "The local PDF operation stopped after an internal processing error.";
            }
            {
                std::lock_guard lock(mutex_);
                completion_.emplace(std::move(completed));
            }
        });
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose_source: choose_source(); break;
        case Action::choose_manifest: choose_manifest(); break;
        case Action::choose_worker: choose_worker(); break;
        case Action::choose_password: choose_password(); break;
        case Action::clear_password: clear_password_file(); break;
        case Action::choose_ocr_worker: choose_ocr_worker(); break;
        case Action::choose_tessdata: choose_tessdata(); break;
        case Action::ocr_settings_changed:
            invalidate_inputs("OCR languages changed. Prior preflight, candidate, and review acknowledgments were cleared.");
            break;
        case Action::preflight: preflight(); break;
        case Action::redact: start_redaction(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. qpdf and the isolated PDFium worker stop at their next supported checkpoints; no unverified output is saved.");
            }
            break;
        case Action::selection_selected: show_selected_selection(); break;
        case Action::selection_review_changed:
            selections_reviewed_ = review_selections_->value() != 0;
            update_controls();
            break;
        case Action::show_source_page: show_source_page_from_input(); break;
        case Action::previous_source_page: move_source_page(-1); break;
        case Action::next_source_page: move_source_page(1); break;
        case Action::signature_ack_changed:
            signature_acknowledged_ = signature_ack_->value() != 0;
            update_controls();
            break;
        case Action::choose_output: choose_output(); break;
        case Action::output_review_changed:
            output_reviewed_ = output_review_->value() != 0;
            update_controls();
            break;
        case Action::save_output: save_output(); break;
        }
    }

    void show_preflight() {
        if (!prepared_) return;
        preflight_summary_->value(source_preflight_summary(
            prepared_->inspection, prepared_->source_bytes.size(),
            prepared_->manifest_acknowledged_signature_invalidation, prepared_->ocr_summary).c_str());
        selections_->clear();
        for (const auto& selection : prepared_->selections) {
            const auto row = selection_row(selection);
            selections_->add(row.c_str());
        }
        selections_->activate();
        review_selections_->value(0);
        selections_reviewed_ = false;
        const bool signed_source = prepared_->inspection.source_facts.digital_signature_count != 0U;
        signature_ack_->value(0);
        signature_acknowledged_ = false;
        if (signed_source) {
            signature_ack_->copy_label("I understand detected source signatures will be invalidated; this operation cannot re-sign the PDF");
            signature_ack_->activate();
        } else {
            signature_ack_->copy_label("No source signatures were detected by preflight; signature acknowledgment is not required");
            signature_ack_->deactivate();
        }
        page_number_input_->value("1");
        page_preview_status_->copy_label(prepared_->inspection.source_facts.encrypted
            ? "The isolated PDFium page renderer does not accept passwords; encrypted-source preview is unavailable."
            : ("Source preflight covers " + std::to_string(prepared_->inspection.page_count) +
               " page(s). Select a page number or open a page-based manifest entry to preview it.").c_str());
        review_tabs_->value(selections_tab_);
        update_controls();
        if (!source_and_selections_eligible())
            set_status("Preflight or selected-surface coverage is incomplete, or source modification is not permitted. Redaction remains unavailable.");
    }

    void show_selected_selection() {
        if (!prepared_ || selections_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(selections_->value() - 1);
        if (index >= prepared_->selections.size()) return;
        const auto& selection = prepared_->selections[index];
        std::string detail = "Selection ID: " + safe_text(selection.id, 64U) +
            "\nEvidence ID: " + safe_text(selection.selector_evidence_id, 64U) +
            "\nKind: " + safe_text(pdf::to_string(selection.kind), 32U) +
            "\nTarget value: masked (" + std::to_string(selection.selector_value.size()) + " bytes)";
        if (selection.page_number) detail.append("\nPage: ").append(std::to_string(*selection.page_number));
        if (selection.region) detail.append("\nNormalized region: ").append(selection_row(selection));
        detail.append("\nThe manifest itself must be reviewed for the exact target text and region coordinates. A page preview is contextual review, not selector proof.");
        selection_detail_->value(safe_text(detail, 1'600U).c_str());
        current_preview_region_ = selection.region;
        if (selection.page_number) {
            page_number_input_->value(std::to_string(*selection.page_number).c_str());
            review_tabs_->value(page_preview_tab_);
            render_source_page(*selection.page_number, selection.region);
        } else {
            page_preview_status_->copy_label("This manifest entry is document-global and has no page number to preview.");
        }
    }

    [[nodiscard]] bool read_preview_page_number(std::uint32_t& page_number) const {
        if (!prepared_ || page_number_input_->value() == nullptr) return false;
        const std::string_view text(page_number_input_->value());
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), page_number);
        return !text.empty() && parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() &&
               page_number > 0U && page_number <= prepared_->inspection.page_count;
    }

    void show_source_page_from_input() {
        std::uint32_t page_number{};
        if (!read_preview_page_number(page_number)) {
            page_preview_status_->copy_label("Enter a whole page number from 1 through the preflight page count.");
            return;
        }
        const auto region = current_preview_page_ == page_number ? current_preview_region_ : std::nullopt;
        render_source_page(page_number, region);
    }

    void move_source_page(int delta) {
        std::uint32_t page_number{};
        if (!read_preview_page_number(page_number)) {
            page_preview_status_->copy_label("Enter a whole page number from 1 through the preflight page count.");
            return;
        }
        if ((delta < 0 && page_number == 1U) ||
            (delta > 0 && page_number >= prepared_->inspection.page_count)) {
            page_preview_status_->copy_label(delta < 0 ? "This is the first source page." : "This is the last source page.");
            return;
        }
        page_number = static_cast<std::uint32_t>(static_cast<std::int64_t>(page_number) + delta);
        page_number_input_->value(std::to_string(page_number).c_str());
        current_preview_region_.reset();
        render_source_page(page_number, std::nullopt);
    }

    void render_source_page(std::uint32_t page_number,
                            std::optional<pdf::TruePdfNormalizedRegion> region) {
        if (busy_ || !prepared_) return;
        if (prepared_->inspection.source_facts.encrypted) {
            page_preview_status_->copy_label("The isolated PDFium page renderer does not accept passwords; encrypted-source preview is unavailable.");
            return;
        }
        if (page_number == 0U || page_number > prepared_->inspection.page_count) {
            page_preview_status_->copy_label("The requested page is outside the preflighted source page range.");
            return;
        }
        page_preview_box_->image(nullptr);
        page_preview_image_.reset();
        wipe_pixels(page_preview_display_pixels_);
        page_preview_box_->copy_label("Rendering the pinned source page in the isolated PDFium worker…");
        page_preview_box_->redraw();
        page_preview_status_->copy_label(("Rendering source page " + std::to_string(page_number) +
                                          " from the exact preflight snapshot…").c_str());
        current_preview_region_ = region;
        current_preview_page_ = 0U;

        PreparedState operation(std::move(*prepared_));
        prepared_.reset();
        launch([operation = std::move(operation), page_number](std::stop_token token) mutable {
            Completion completion;
            completion.page_preview_finished = true;
            try {
                auto rendered = render_pinned_source_page(operation, page_number, kReviewRenderDpi,
                                                          false, token);
                if (auto* error = std::get_if<std::string>(&rendered)) {
                    completion.status = std::move(*error);
                } else {
                    auto data = std::get<PagePreviewData>(std::move(rendered));
                    completion.page_preview_pixels = std::move(data.rgb24);
                    completion.page_preview_width = data.width;
                    completion.page_preview_height = data.height;
                    completion.page_preview_number = data.page_number;
                    completion.page_preview_count = data.page_count;
                    completion.status = "Source page preview rendered from the exact pinned preflight bytes. The preview does not alter the manifest or prove selector evidence.";
                }
            } catch (...) {
                completion.status = "Source page preview stopped after a local rendering error; no source or output PDF was changed.";
            }
            completion.restored_prepared.emplace(std::move(operation));
            return completion;
        }, BusyStage::page_preview,
           "Rendering one bounded source page with the isolated PDFium worker…");
    }

    void install_page_preview(std::vector<std::uint8_t> pixels, std::uint32_t width,
                              std::uint32_t height, std::uint32_t page_number,
                              std::uint32_t page_count) {
        const auto expected = static_cast<std::size_t>(width) * height * 3U;
        if (width == 0U || height == 0U || pixels.size() != expected ||
            page_number == 0U || page_number > page_count) {
            wipe_pixels(pixels);
            page_preview_status_->copy_label("The isolated worker returned an invalid page preview.");
            return;
        }
        const double scale = std::min({1.0,
            static_cast<double>(std::max(1, page_preview_box_->w() - 24)) / static_cast<double>(width),
            static_cast<double>(std::max(1, page_preview_box_->h() - 24)) / static_cast<double>(height)});
        const auto display_width = static_cast<std::uint32_t>(std::max(1, static_cast<int>(std::lround(width * scale))));
        const auto display_height = static_cast<std::uint32_t>(std::max(1, static_cast<int>(std::lround(height * scale))));
        page_preview_display_pixels_.resize(static_cast<std::size_t>(display_width) * display_height * 3U);
        for (std::uint32_t y = 0U; y < display_height; ++y) {
            const auto source_y = std::min(height - 1U, static_cast<std::uint32_t>(
                static_cast<std::uint64_t>(y) * height / display_height));
            for (std::uint32_t x = 0U; x < display_width; ++x) {
                const auto source_x = std::min(width - 1U, static_cast<std::uint32_t>(
                    static_cast<std::uint64_t>(x) * width / display_width));
                const auto source_offset = (static_cast<std::size_t>(source_y) * width + source_x) * 3U;
                const auto display_offset = (static_cast<std::size_t>(y) * display_width + x) * 3U;
                std::copy_n(pixels.begin() + static_cast<std::ptrdiff_t>(source_offset), 3U,
                            page_preview_display_pixels_.begin() + static_cast<std::ptrdiff_t>(display_offset));
            }
        }
        if (current_preview_region_ && current_preview_page_ == 0U) {
            const auto& region = *current_preview_region_;
            const auto x0 = std::min(display_width - 1U, static_cast<std::uint32_t>(std::floor(region.x * display_width)));
            const auto y0 = std::min(display_height - 1U, static_cast<std::uint32_t>(std::floor(region.y * display_height)));
            const auto x1 = std::min(display_width, static_cast<std::uint32_t>(std::ceil((region.x + region.width) * display_width)));
            const auto y1 = std::min(display_height, static_cast<std::uint32_t>(std::ceil((region.y + region.height) * display_height)));
            constexpr std::array<std::uint8_t, 3U> outline{255U, 32U, 32U};
            const auto paint = [&](std::uint32_t x, std::uint32_t y) {
                const auto offset = (static_cast<std::size_t>(y) * display_width + x) * 3U;
                std::copy(outline.begin(), outline.end(), page_preview_display_pixels_.begin() +
                          static_cast<std::ptrdiff_t>(offset));
            };
            if (x1 > x0 && y1 > y0) {
                for (std::uint32_t thickness = 0U; thickness < 2U; ++thickness) {
                    if (y0 + thickness < y1 && y0 + thickness < display_height)
                        for (std::uint32_t x = x0; x < x1; ++x) paint(x, y0 + thickness);
                    if (y1 > y0 + thickness) {
                        const auto y = y1 - 1U - thickness;
                        if (y < display_height)
                            for (std::uint32_t x = x0; x < x1; ++x) paint(x, y);
                    }
                    if (x0 + thickness < x1 && x0 + thickness < display_width)
                        for (std::uint32_t y = y0; y < y1; ++y) paint(x0 + thickness, y);
                    if (x1 > x0 + thickness) {
                        const auto x = x1 - 1U - thickness;
                        if (x < display_width)
                            for (std::uint32_t y = y0; y < y1; ++y) paint(x, y);
                    }
                }
            }
        }
        wipe_pixels(pixels);
        page_preview_image_ = std::make_unique<Fl_RGB_Image>(page_preview_display_pixels_.data(),
            static_cast<int>(display_width), static_cast<int>(display_height), 3);
        page_preview_box_->image(page_preview_image_.get());
        page_preview_box_->copy_label("");
        page_preview_box_->redraw();
        current_preview_page_ = page_number;
        page_preview_status_->copy_label(("Source page " + std::to_string(page_number) + " of " +
            std::to_string(page_count) + " — isolated PDFium render at " +
            std::to_string(kReviewRenderDpi) +
            " DPI. The preview is for human review; OCR and selector proof are unavailable.").c_str());
    }

    void show_verified_report() {
        if (!report_) return;
        verified_summary_->value(report_summary(*report_).c_str());
        output_review_->value(0);
        output_reviewed_ = false;
        save_status_->value("Choose a new output path, review the attestations and limitations, then acknowledge before saving.");
        review_tabs_->value(verified_tab_);
        update_controls();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* source_button_{};
    Fl_Button* manifest_button_{};
    Fl_Button* worker_button_{};
    Fl_Button* password_button_{};
    Fl_Button* clear_password_button_{};
    Fl_Button* ocr_worker_button_{};
    Fl_Button* ocr_tessdata_button_{};
    Fl_Button* preflight_button_{};
    Fl_Button* redact_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_page_button_{};
    Fl_Button* next_page_button_{};
    Fl_Button* page_preview_button_{};
    Fl_Button* output_button_{};
    Fl_Button* save_button_{};
    Fl_Box* source_label_{};
    Fl_Box* manifest_label_{};
    Fl_Box* worker_label_{};
    Fl_Box* password_label_{};
    Fl_Box* output_label_{};
    Fl_Box* status_{};
    Fl_Box* page_preview_box_{};
    Fl_Box* page_preview_status_{};
    Fl_Input* page_number_input_{};
    Fl_Input* ocr_languages_input_{};
    Fl_Check_Button* signature_ack_{};
    Fl_Check_Button* review_selections_{};
    Fl_Check_Button* output_review_{};
    Fl_Tabs* review_tabs_{};
    Fl_Group* selections_tab_{};
    Fl_Group* page_preview_tab_{};
    Fl_Group* preflight_tab_{};
    Fl_Group* verified_tab_{};
    Fl_Browser* selections_{};
    Fl_Multiline_Output* selection_detail_{};
    Fl_Multiline_Output* preflight_summary_{};
    Fl_Multiline_Output* verified_summary_{};
    Fl_Multiline_Output* save_status_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::filesystem::path source_path_;
    std::filesystem::path manifest_path_;
    std::filesystem::path worker_path_;
    std::filesystem::path ocr_worker_path_;
    std::filesystem::path tessdata_path_;
    std::optional<std::filesystem::path> password_path_;
    std::filesystem::path output_path_;
    std::optional<PreparedState> prepared_;
    std::optional<pdf::TruePdfRedactionReport> report_;
    std::shared_ptr<std::vector<std::byte>> candidate_bytes_;
    std::unique_ptr<Fl_RGB_Image> page_preview_image_;
    std::vector<std::uint8_t> page_preview_display_pixels_;
    std::optional<pdf::TruePdfNormalizedRegion> current_preview_region_;
    std::uint32_t current_preview_page_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    BusyStage busy_stage_{BusyStage::none};
    bool busy_{};
    bool poll_scheduled_{};
    bool selections_reviewed_{};
    bool signature_acknowledged_{};
    bool output_reviewed_{};
};

TruePdfRedactionWorkspace::TruePdfRedactionWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

TruePdfRedactionWorkspace::~TruePdfRedactionWorkspace() = default;

} // namespace nudglet::desktop
