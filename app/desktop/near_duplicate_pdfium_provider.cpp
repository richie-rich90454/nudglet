// SPDX-License-Identifier: GPL-3.0-only
#include "near_duplicate_pdfium_provider.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/searchable_pdf_maker.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

using diagnostics::NearDuplicateLocalTextEngine;
using workers::PdfiumWorkerClient;
using workers::PdfiumWorkerClientOptions;
using workers::kPdfiumWorkerMaximumInputBytes;
using workers::kPdfiumWorkerMaximumPages;
using workers::kPdfiumWorkerMaximumTextBytes;
using workers::TesseractOcrWorkerClient;
using workers::TesseractOcrWorkerClientOptions;
using workers::kTesseractOcrWorkerMaximumDimension;
using workers::kTesseractOcrWorkerMaximumImageBytes;
using workers::kTesseractOcrWorkerMaximumPixels;

[[nodiscard]] OperationError provider_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationResult<std::filesystem::path> private_data_root(
    const std::filesystem::path& configured_root) {
    if (!configured_root.empty()) return platform::ensure_private_directory(configured_root);
    return platform::ensure_user_application_directory(platform::ApplicationDirectoryKind::cache);
}

[[nodiscard]] OperationResult<std::monostate> write_private_artifact(
    const std::filesystem::path& path, std::span<const std::byte> bytes,
    std::string_view description, std::stop_token cancellation) {
#if defined(_WIN32)
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT |
                                      FILE_FLAG_WRITE_THROUGH,
                                  nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return provider_error(GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                                  ? OperationErrorCode::invalid_input
                                  : OperationErrorCode::io_error,
                              "The private " + std::string(description) + " staging file could not be created.");
    }
    bool okay = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(
            bytes.size() - offset, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && FlushFileBuffers(file) == 0) okay = false;
    CloseHandle(file);
    if (!okay) {
        DeleteFileW(path.c_str());
        return provider_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                            : OperationErrorCode::io_error,
                              cancellation.stop_requested()
                                  ? std::string(description) + " staging was cancelled."
                                  : "The bounded " + std::string(description) + " could not be staged privately.");
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) {
        return provider_error(errno == EEXIST ? OperationErrorCode::invalid_input
                                              : OperationErrorCode::io_error,
                              "The private " + std::string(description) + " staging file could not be created.");
    }
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto written = ::write(file, bytes.data() + offset, bytes.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            okay = false;
            break;
        }
        if (written == 0) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && ::fsync(file) != 0) okay = false;
    if (::close(file) != 0) okay = false;
    if (!okay) {
        static_cast<void>(std::filesystem::remove(path));
        return provider_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                            : OperationErrorCode::io_error,
                              cancellation.stop_requested()
                                  ? std::string(description) + " staging was cancelled."
                                  : "The bounded " + std::string(description) + " could not be staged privately.");
    }
#endif
    return std::monostate{};
}

[[nodiscard]] OperationResult<std::string> join_ocr_page_text(
    diagnostics::SearchablePdfOcrPage page, std::size_t maximum_output_bytes) {
    using diagnostics::SearchablePdfOcrPageState;
    if (page.state == SearchablePdfOcrPageState::unavailable ||
        page.state == SearchablePdfOcrPageState::failed ||
        page.state == SearchablePdfOcrPageState::partial) {
        return provider_error(OperationErrorCode::unsupported,
                              "The local OCR worker did not return complete page evidence.");
    }
    std::stable_sort(page.blocks.begin(), page.blocks.end(), [](const auto& left, const auto& right) {
        return left.reading_order < right.reading_order;
    });
    std::string text;
    for (const auto& block : page.blocks) {
        if (block.text.empty()) continue;
        const std::size_t separator = text.empty() ? 0U : 1U;
        if (block.text.size() > maximum_output_bytes - text.size() ||
            separator > maximum_output_bytes - text.size() - block.text.size()) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "Recognized local OCR text exceeds the configured document limit.");
        }
        if (separator != 0U) text.push_back('\n');
        text.append(block.text);
    }
    return text;
}

[[nodiscard]] bool valid_worker_file(const std::filesystem::path& path) {
    if (path.empty()) return false;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return !error && !std::filesystem::is_symlink(status) && std::filesystem::is_regular_file(status);
}

[[nodiscard]] bool normalize_absolute_path(std::filesystem::path& path) {
    if (path.empty()) return false;
    std::error_code error;
    if (!path.is_absolute()) path = std::filesystem::absolute(path, error);
    if (error) return false;
    path = path.lexically_normal();
    return path.is_absolute();
}

[[nodiscard]] bool valid_tessdata_directory(const std::filesystem::path& path) {
    if (path.empty()) return false;
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return !error && !std::filesystem::is_symlink(status) && std::filesystem::is_directory(status);
}

[[nodiscard]] bool valid_language_list(const std::vector<std::string>& languages) {
    if (languages.empty() || languages.size() > workers::kTesseractOcrWorkerMaximumLanguages) return false;
    for (std::size_t index = 0U; index < languages.size(); ++index) {
        const auto& language = languages[index];
        if (language.empty() || language.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes) return false;
        for (const char raw_character : language) {
            const auto character = static_cast<unsigned char>(raw_character);
            if (!((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                  (character >= '0' && character <= '9') || character == '_' || character == '-')) return false;
        }
        if (index > 0U && std::find(languages.begin(), languages.begin() + static_cast<std::ptrdiff_t>(index),
                                    language) != languages.begin() + static_cast<std::ptrdiff_t>(index)) return false;
    }
    return true;
}

struct OcrLanguageAvailability final {
    std::mutex mutex;
    bool checked{};
    std::optional<OperationError> error;
};

[[nodiscard]] OperationResult<std::monostate> verify_local_ocr_languages(
    TesseractOcrWorkerClient& client, const std::filesystem::path& tessdata_directory,
    const std::vector<std::string>& selected_languages,
    const std::shared_ptr<OcrLanguageAvailability>& availability,
    std::stop_token cancellation) {
    std::lock_guard lock(availability->mutex);
    if (!availability->checked) {
        auto result = client.list_installed_languages(tessdata_directory,
                                                       "near-duplicate-ocr-language-check", cancellation);
        if (const auto* error = std::get_if<OperationError>(&result)) return *error;
        availability->checked = true;
        const auto& local = std::get<workers::TesseractOcrWorkerAvailability>(result);
        if (!local.tessdata_directory_available) {
            availability->error = provider_error(
                OperationErrorCode::unsupported,
                "The selected local tessdata directory contains no usable OCR models.");
        } else {
            for (const auto& language : selected_languages) {
                if (std::find(local.installed_languages.begin(), local.installed_languages.end(), language) ==
                    local.installed_languages.end()) {
                    availability->error = provider_error(
                        OperationErrorCode::unsupported,
                        "One or more selected OCR language IDs are not installed in the chosen tessdata directory.");
                    break;
                }
            }
        }
    }
    if (availability->error.has_value()) return *availability->error;
    return std::monostate{};
}

[[nodiscard]] OperationResult<std::string> recognize_private_rgb24(
    platform::PrivateTemporaryWorkspace& workspace, TesseractOcrWorkerClient& ocr,
    std::span<const std::uint8_t> rgb24, std::uint32_t width, std::uint32_t height,
    std::size_t row_stride, std::uint32_t dpi, double width_points, double height_points,
    const std::filesystem::path& tessdata, const std::vector<std::string>& languages,
    std::string request_id, std::size_t maximum_output_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return provider_error(OperationErrorCode::cancelled, "Local OCR was cancelled.");
    }
    if (width == 0U || height == 0U || row_stride < static_cast<std::size_t>(width) * 3U ||
        static_cast<std::size_t>(height) > std::numeric_limits<std::size_t>::max() / row_stride ||
        rgb24.size() != row_stride * static_cast<std::size_t>(height) ||
        rgb24.size() > kTesseractOcrWorkerMaximumImageBytes ||
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) >
            kTesseractOcrWorkerMaximumPixels ||
        width > kTesseractOcrWorkerMaximumDimension || height > kTesseractOcrWorkerMaximumDimension ||
        !std::isfinite(width_points) || !std::isfinite(height_points) ||
        width_points <= 0.0 || height_points <= 0.0) {
        return provider_error(OperationErrorCode::invalid_input,
                              "The bounded RGB24 OCR page has invalid or unsupported geometry.");
    }
    auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
    if (const auto* error = std::get_if<OperationError>(&artifact_result)) return *error;
    const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
    const auto bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(rgb24.data()), rgb24.size()};
    const auto staged = write_private_artifact(artifact, bytes, "OCR image", cancellation);
    if (const auto* error = std::get_if<OperationError>(&staged)) return *error;

    diagnostics::SearchablePdfPageGeometry geometry;
    geometry.display_width_points = width_points;
    geometry.display_height_points = height_points;
    const auto page_result = ocr.recognize_rgb24_page(
        artifact, width, height, row_stride, dpi, tessdata, geometry, languages,
        std::move(request_id), {}, cancellation);
    if (const auto* error = std::get_if<OperationError>(&page_result)) return *error;
    return join_ocr_page_text(
        std::get<diagnostics::SearchablePdfOcrPage>(page_result), maximum_output_bytes);
}

[[nodiscard]] bool has_pdf_signature(std::span<const std::byte> bytes) noexcept {
    constexpr std::array<unsigned char, 5U> signature{'%', 'P', 'D', 'F', '-'};
    const std::size_t limit = std::min<std::size_t>(bytes.size(), 1'024U);
    for (std::size_t offset = 0U; offset + signature.size() <= limit; ++offset) {
        if (std::equal(signature.begin(), signature.end(), bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                       [](unsigned char expected, std::byte actual) {
                           return expected == std::to_integer<unsigned char>(actual);
                       })) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool next_utf8_code_point(std::string_view text, std::size_t& offset,
                                        std::uint32_t& code_point) noexcept {
    if (offset >= text.size()) return false;
    const auto byte_at = [&text](std::size_t index) {
        return static_cast<std::uint8_t>(text[index]);
    };
    const std::uint8_t lead = byte_at(offset++);
    if (lead <= 0x7fU) {
        code_point = lead;
        return true;
    }
    std::size_t continuation_count = 0U;
    std::uint32_t minimum_value = 0U;
    if (lead >= 0xc2U && lead <= 0xdfU) {
        continuation_count = 1U;
        minimum_value = 0x80U;
        code_point = lead & 0x1fU;
    } else if (lead >= 0xe0U && lead <= 0xefU) {
        continuation_count = 2U;
        minimum_value = 0x800U;
        code_point = lead & 0x0fU;
    } else if (lead >= 0xf0U && lead <= 0xf4U) {
        continuation_count = 3U;
        minimum_value = 0x10000U;
        code_point = lead & 0x07U;
    } else {
        return false;
    }
    if (continuation_count > text.size() - offset) return false;
    for (std::size_t index = 0U; index < continuation_count; ++index) {
        const std::uint8_t continuation = byte_at(offset++);
        if ((continuation & 0xc0U) != 0x80U) return false;
        code_point = (code_point << 6U) | (continuation & 0x3fU);
    }
    return code_point >= minimum_value && code_point <= 0x10ffffU &&
           !(code_point >= 0xd800U && code_point <= 0xdfffU);
}

[[nodiscard]] bool unicode_whitespace(std::uint32_t code_point) noexcept {
    return (code_point >= 0x0009U && code_point <= 0x000dU) || code_point == 0x0020U ||
           code_point == 0x0085U || code_point == 0x00a0U || code_point == 0x1680U ||
           (code_point >= 0x2000U && code_point <= 0x200aU) || code_point == 0x2028U ||
           code_point == 0x2029U || code_point == 0x202fU || code_point == 0x205fU ||
           code_point == 0x3000U;
}

[[nodiscard]] OperationResult<bool> has_non_whitespace_pdf_text(std::string_view text) {
    std::size_t offset = 0U;
    while (offset < text.size()) {
        std::uint32_t code_point = 0U;
        if (!next_utf8_code_point(text, offset, code_point)) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDFium returned invalid UTF-8 page text.");
        }
        if (!unicode_whitespace(code_point)) return true;
    }
    return false;
}

[[nodiscard]] bool append_bounded_page_text(std::string& output, std::string_view page_text,
                                             std::size_t maximum_output_bytes) {
    const std::size_t separator = output.empty() || page_text.empty() ? 0U : 1U;
    if (output.size() > maximum_output_bytes || page_text.size() > maximum_output_bytes - output.size() ||
        separator > maximum_output_bytes - output.size() - page_text.size()) {
        return false;
    }
    if (separator != 0U) output.push_back('\n');
    output.append(page_text);
    return true;
}

} // namespace

NearDuplicateLocalTextEngine make_near_duplicate_pdfium_text_extractor(
    PdfiumWorkerClientOptions worker_options, std::filesystem::path private_data_root_path) {
    if (!normalize_absolute_path(worker_options.executable) || !valid_worker_file(worker_options.executable)) return {};
    worker_options.maximum_input_bytes = std::min(worker_options.maximum_input_bytes,
                                                   kPdfiumWorkerMaximumInputBytes);
    worker_options.maximum_pages = std::min(worker_options.maximum_pages, kPdfiumWorkerMaximumPages);
    worker_options.maximum_text_bytes = std::min(worker_options.maximum_text_bytes,
                                                  kPdfiumWorkerMaximumTextBytes);
    return [worker_options = std::move(worker_options),
            configured_root = std::move(private_data_root_path)](
        std::span<const std::byte> file_bytes, std::size_t maximum_output_bytes,
        std::stop_token cancellation) -> OperationResult<std::string> {
        if (file_bytes.empty() || file_bytes.size() > worker_options.maximum_input_bytes ||
            file_bytes.size() > kPdfiumWorkerMaximumInputBytes || maximum_output_bytes == 0U ||
            maximum_output_bytes > diagnostics::kNearDuplicateHardMaximumTextBytesPerDocument ||
            !has_pdf_signature(file_bytes)) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDF text extraction requires a recognized, bounded PDF and a text budget.");
        }
        if (cancellation.stop_requested()) {
            return provider_error(OperationErrorCode::cancelled, "PDF text extraction was cancelled.");
        }

        auto root = private_data_root(configured_root);
        if (const auto* error = std::get_if<OperationError>(&root)) return *error;
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(
            std::get<std::filesystem::path>(std::move(root)));
        if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));

        auto staged_path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
        if (const auto* error = std::get_if<OperationError>(&staged_path_result)) return *error;
        const auto staged_path = std::get<std::filesystem::path>(std::move(staged_path_result));
        const auto staged = write_private_artifact(staged_path, file_bytes, "PDF", cancellation);
        if (const auto* error = std::get_if<OperationError>(&staged)) return *error;

        auto client_options = worker_options;
        client_options.maximum_text_bytes = std::min(client_options.maximum_text_bytes, maximum_output_bytes);
        PdfiumWorkerClient client(std::move(client_options));
        auto document = client.inspect_document(staged_path, "near-duplicate-pdf-inspect", cancellation);
        if (const auto* error = std::get_if<OperationError>(&document)) return *error;
        const auto& info = std::get<workers::PdfiumDocumentInfo>(document);
        if (info.input_bytes != file_bytes.size() || info.page_count == 0U ||
            info.page_count > worker_options.maximum_pages || info.pages.size() != info.page_count) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDFium's document summary did not match the bounded staged source.");
        }

        std::string extracted_text;
        for (std::uint32_t page_index = 0U; page_index < info.page_count; ++page_index) {
            if (cancellation.stop_requested()) {
                return provider_error(OperationErrorCode::cancelled, "PDF text extraction was cancelled.");
            }
            auto page_result = client.extract_page_text(
                staged_path, page_index, "near-duplicate-pdf-text-" + std::to_string(page_index), cancellation);
            if (const auto* error = std::get_if<OperationError>(&page_result)) return *error;
            auto& page = std::get<workers::PdfiumPageText>(page_result);
            if (page.input_bytes != info.input_bytes || page.page_count != info.page_count ||
                page.page_index != page_index || page.truncated) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "PDFium returned incomplete or inconsistent page text.");
            }
            const std::size_t separator_bytes = extracted_text.empty() || page.text_utf8.empty() ? 0U : 1U;
            if (page.text_utf8.size() > maximum_output_bytes - extracted_text.size() ||
                separator_bytes > maximum_output_bytes - extracted_text.size() - page.text_utf8.size()) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "Extracted PDF text exceeds the configured per-document limit.");
            }
            if (separator_bytes != 0U) extracted_text.push_back('\n');
            extracted_text.append(page.text_utf8);
        }

        const auto cleaned = workspace.cleanup();
        if (const auto* error = std::get_if<OperationError>(&cleaned)) return *error;
        return extracted_text;
    };
}

diagnostics::NearDuplicateLocalDocumentEngine make_near_duplicate_pdfium_tesseract_document_extractor(
    PdfiumWorkerClientOptions pdfium_worker_options,
    TesseractOcrWorkerClientOptions ocr_worker_options,
    std::filesystem::path tessdata_directory,
    std::vector<std::string> selected_languages,
    std::filesystem::path private_data_root_path) {
    if (!normalize_absolute_path(pdfium_worker_options.executable) ||
        !normalize_absolute_path(ocr_worker_options.executable) ||
        !normalize_absolute_path(tessdata_directory) ||
        !valid_worker_file(pdfium_worker_options.executable) ||
        !valid_worker_file(ocr_worker_options.executable) ||
        !valid_tessdata_directory(tessdata_directory) || !valid_language_list(selected_languages)) {
        return {};
    }
    pdfium_worker_options.maximum_input_bytes = std::min(pdfium_worker_options.maximum_input_bytes,
                                                         kPdfiumWorkerMaximumInputBytes);
    pdfium_worker_options.maximum_pages = std::min(pdfium_worker_options.maximum_pages,
                                                    kPdfiumWorkerMaximumPages);
    pdfium_worker_options.maximum_text_bytes = std::min(pdfium_worker_options.maximum_text_bytes,
                                                         kPdfiumWorkerMaximumTextBytes);
    ocr_worker_options.maximum_dimension = std::min(ocr_worker_options.maximum_dimension,
                                                    kTesseractOcrWorkerMaximumDimension);
    ocr_worker_options.maximum_pixels = std::min(ocr_worker_options.maximum_pixels,
                                                  kTesseractOcrWorkerMaximumPixels);
    ocr_worker_options.maximum_image_bytes = std::min(ocr_worker_options.maximum_image_bytes,
                                                       kTesseractOcrWorkerMaximumImageBytes);
    pdfium_worker_options.maximum_render_dimension = std::min(
        pdfium_worker_options.maximum_render_dimension, ocr_worker_options.maximum_dimension);
    pdfium_worker_options.maximum_render_pixels = std::min(
        pdfium_worker_options.maximum_render_pixels, ocr_worker_options.maximum_pixels);
    if (pdfium_worker_options.maximum_input_bytes == 0U || pdfium_worker_options.maximum_pages == 0U ||
        pdfium_worker_options.maximum_text_bytes == 0U ||
        pdfium_worker_options.maximum_render_dimension == 0U ||
        pdfium_worker_options.maximum_render_pixels == 0U || ocr_worker_options.maximum_dimension == 0U ||
        ocr_worker_options.maximum_pixels == 0U || ocr_worker_options.maximum_image_bytes == 0U) {
        return {};
    }

    return [pdfium_worker_options = std::move(pdfium_worker_options),
            ocr_worker_options = std::move(ocr_worker_options),
            tessdata_directory = std::move(tessdata_directory),
            selected_languages = std::move(selected_languages),
            configured_root = std::move(private_data_root_path),
            language_availability = std::make_shared<OcrLanguageAvailability>()](
               std::span<const std::byte> file_bytes, std::size_t maximum_output_bytes,
               std::stop_token cancellation) -> OperationResult<diagnostics::NearDuplicateLocalDocumentExtraction> {
        if (file_bytes.empty() || file_bytes.size() > pdfium_worker_options.maximum_input_bytes ||
            file_bytes.size() > kPdfiumWorkerMaximumInputBytes || maximum_output_bytes == 0U ||
            maximum_output_bytes > diagnostics::kNearDuplicateHardMaximumTextBytesPerDocument ||
            !has_pdf_signature(file_bytes)) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "Combined local PDF extraction requires a recognized, bounded PDF and text budget.");
        }
        if (cancellation.stop_requested()) {
            return provider_error(OperationErrorCode::cancelled, "Combined local PDF extraction was cancelled.");
        }
        if (!valid_worker_file(pdfium_worker_options.executable) ||
            !valid_worker_file(ocr_worker_options.executable) ||
            !valid_tessdata_directory(tessdata_directory) || !valid_language_list(selected_languages)) {
            return provider_error(OperationErrorCode::not_found,
                                  "A selected local PDF/OCR worker or language resource is unavailable.");
        }

        auto root = private_data_root(configured_root);
        if (const auto* error = std::get_if<OperationError>(&root)) return *error;
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(
            std::get<std::filesystem::path>(std::move(root)));
        if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));

        TesseractOcrWorkerClient ocr(ocr_worker_options);

        auto staged_path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
        if (const auto* error = std::get_if<OperationError>(&staged_path_result)) return *error;
        const auto staged_path = std::get<std::filesystem::path>(std::move(staged_path_result));
        const auto staged = write_private_artifact(staged_path, file_bytes, "PDF", cancellation);
        if (const auto* error = std::get_if<OperationError>(&staged)) return *error;

        auto pdfium_client_options = pdfium_worker_options;
        pdfium_client_options.maximum_text_bytes = std::min(pdfium_client_options.maximum_text_bytes,
                                                             maximum_output_bytes);
        PdfiumWorkerClient pdfium(std::move(pdfium_client_options));
        auto document_result = pdfium.inspect_document(staged_path, "near-duplicate-hybrid-pdf-inspect", cancellation);
        if (const auto* error = std::get_if<OperationError>(&document_result)) return *error;
        const auto& document = std::get<workers::PdfiumDocumentInfo>(document_result);
        if (document.input_bytes != file_bytes.size() || document.page_count == 0U ||
            document.page_count > pdfium_worker_options.maximum_pages ||
            document.pages.size() != document.page_count) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "PDFium returned incomplete page coverage for combined local extraction.");
        }

        diagnostics::NearDuplicateLocalDocumentExtraction extraction;
        constexpr std::uint32_t kOcrRenderDpi = 144U;
        for (std::uint32_t page_index = 0U; page_index < document.page_count; ++page_index) {
            if (cancellation.stop_requested()) {
                return provider_error(OperationErrorCode::cancelled,
                                      "Combined local PDF extraction was cancelled.");
            }
            const auto& geometry = document.pages[page_index];
            if (geometry.page_index != page_index || !std::isfinite(geometry.width_points) ||
                !std::isfinite(geometry.height_points) || geometry.width_points <= 0.0 ||
                geometry.height_points <= 0.0) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "PDFium returned invalid page geometry for local extraction.");
            }

            auto page_result = pdfium.extract_page_text(
                staged_path, page_index, "near-duplicate-hybrid-pdf-text-" + std::to_string(page_index),
                cancellation);
            if (const auto* error = std::get_if<OperationError>(&page_result)) return *error;
            auto& embedded_page = std::get<workers::PdfiumPageText>(page_result);
            if (embedded_page.input_bytes != document.input_bytes ||
                embedded_page.page_count != document.page_count || embedded_page.page_index != page_index ||
                embedded_page.truncated) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "PDFium returned incomplete or inconsistent embedded page text.");
            }

            auto page_has_text = has_non_whitespace_pdf_text(embedded_page.text_utf8);
            if (const auto* error = std::get_if<OperationError>(&page_has_text)) return *error;
            std::string page_text;
            if (std::get<bool>(page_has_text)) {
                page_text = std::move(embedded_page.text_utf8);
            } else {
                const auto language_check = verify_local_ocr_languages(
                    ocr, tessdata_directory, selected_languages, language_availability, cancellation);
                if (const auto* error = std::get_if<OperationError>(&language_check)) return *error;
                auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                if (const auto* error = std::get_if<OperationError>(&artifact_result)) return *error;
                const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
                auto render_result = pdfium.render_page_rgb24(
                    staged_path, page_index, kOcrRenderDpi, artifact,
                    "near-duplicate-hybrid-pdf-render-" + std::to_string(page_index), cancellation);
                if (const auto* error = std::get_if<OperationError>(&render_result)) return *error;
                const auto& rendered = std::get<workers::PdfiumRenderedPage>(render_result);
                const std::size_t width = rendered.width_pixels;
                const std::size_t height = rendered.height_pixels;
                if (rendered.page_index != page_index || rendered.page_count != document.page_count ||
                    rendered.dpi != kOcrRenderDpi || rendered.artifact_path != artifact || width == 0U ||
                    height == 0U || rendered.width_pixels > ocr_worker_options.maximum_dimension ||
                    rendered.height_pixels > ocr_worker_options.maximum_dimension ||
                    width > std::numeric_limits<std::size_t>::max() / 3U ||
                    rendered.row_stride_bytes < width * 3U || rendered.row_stride_bytes == 0U ||
                    height > std::numeric_limits<std::size_t>::max() / rendered.row_stride_bytes ||
                    rendered.byte_count != rendered.row_stride_bytes * height ||
                    rendered.byte_count > ocr_worker_options.maximum_image_bytes ||
                    width > std::numeric_limits<std::size_t>::max() / height ||
                    width * height > ocr_worker_options.maximum_pixels) {
                    return provider_error(OperationErrorCode::invalid_input,
                                          "PDFium returned an unsupported or incomplete local OCR page.");
                }
                diagnostics::SearchablePdfPageGeometry ocr_geometry;
                ocr_geometry.display_width_points = geometry.width_points;
                ocr_geometry.display_height_points = geometry.height_points;
                auto ocr_result = ocr.recognize_rgb24_page(
                    artifact, rendered.width_pixels, rendered.height_pixels, rendered.row_stride_bytes,
                    kOcrRenderDpi, tessdata_directory, ocr_geometry, selected_languages,
                    "near-duplicate-hybrid-pdf-ocr-" + std::to_string(page_index), {}, cancellation);
                if (const auto* error = std::get_if<OperationError>(&ocr_result)) return *error;
                extraction.ocr_used = true;
                auto recognized = join_ocr_page_text(
                    std::get<diagnostics::SearchablePdfOcrPage>(std::move(ocr_result)),
                    maximum_output_bytes - extraction.text.size());
                if (const auto* error = std::get_if<OperationError>(&recognized)) return *error;
                page_text = std::get<std::string>(std::move(recognized));
            }
            if (!append_bounded_page_text(extraction.text, page_text, maximum_output_bytes)) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "Extracted PDF text exceeds the configured per-document limit.");
            }
        }

        const auto cleaned = workspace.cleanup();
        if (const auto* error = std::get_if<OperationError>(&cleaned)) return *error;
        return extraction;
    };
}

NearDuplicateLocalTextEngine make_near_duplicate_tesseract_ocr_extractor(
    TesseractOcrWorkerClientOptions ocr_worker_options,
    std::filesystem::path tessdata_directory,
    std::vector<std::string> selected_languages,
    PdfiumWorkerClientOptions pdfium_worker_options,
    std::filesystem::path private_data_root_path) {
    if (!normalize_absolute_path(ocr_worker_options.executable) ||
        !normalize_absolute_path(tessdata_directory) ||
        (!pdfium_worker_options.executable.empty() &&
         !normalize_absolute_path(pdfium_worker_options.executable))) return {};
    if (!valid_worker_file(ocr_worker_options.executable) ||
        !valid_tessdata_directory(tessdata_directory) || !valid_language_list(selected_languages)) return {};
    ocr_worker_options.maximum_dimension = std::min(ocr_worker_options.maximum_dimension,
                                                     kTesseractOcrWorkerMaximumDimension);
    ocr_worker_options.maximum_pixels = std::min(ocr_worker_options.maximum_pixels,
                                                  kTesseractOcrWorkerMaximumPixels);
    ocr_worker_options.maximum_image_bytes = std::min(ocr_worker_options.maximum_image_bytes,
                                                       kTesseractOcrWorkerMaximumImageBytes);
    pdfium_worker_options.maximum_input_bytes = std::min(pdfium_worker_options.maximum_input_bytes,
                                                          kPdfiumWorkerMaximumInputBytes);
    pdfium_worker_options.maximum_pages = std::min(pdfium_worker_options.maximum_pages,
                                                    kPdfiumWorkerMaximumPages);
    pdfium_worker_options.maximum_render_dimension = std::min(
        pdfium_worker_options.maximum_render_dimension, ocr_worker_options.maximum_dimension);
    pdfium_worker_options.maximum_render_pixels = std::min(
        pdfium_worker_options.maximum_render_pixels, ocr_worker_options.maximum_pixels);
    return [ocr_worker_options = std::move(ocr_worker_options),
            tessdata_directory = std::move(tessdata_directory),
            selected_languages = std::move(selected_languages),
            pdfium_worker_options = std::move(pdfium_worker_options),
            configured_root = std::move(private_data_root_path),
            language_availability = std::make_shared<OcrLanguageAvailability>()](
        std::span<const std::byte> file_bytes, std::size_t maximum_output_bytes,
        std::stop_token cancellation) -> OperationResult<std::string> {
        if (file_bytes.empty() || maximum_output_bytes == 0U ||
            maximum_output_bytes > diagnostics::kNearDuplicateHardMaximumTextBytesPerDocument) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "Local OCR requires a non-empty bounded source and a valid text budget.");
        }
        if (cancellation.stop_requested()) {
            return provider_error(OperationErrorCode::cancelled, "Local OCR was cancelled.");
        }
        if (!valid_worker_file(ocr_worker_options.executable) ||
            !valid_tessdata_directory(tessdata_directory) || !valid_language_list(selected_languages)) {
            return provider_error(OperationErrorCode::unsupported,
                                  "The selected local OCR worker, language data, or language list is unavailable.");
        }
        auto root = private_data_root(configured_root);
        if (const auto* error = std::get_if<OperationError>(&root)) return *error;
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(
            std::get<std::filesystem::path>(std::move(root)));
        if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
        TesseractOcrWorkerClient ocr(ocr_worker_options);
        const auto language_check = verify_local_ocr_languages(
            ocr, tessdata_directory, selected_languages, language_availability, cancellation);
        if (const auto* error = std::get_if<OperationError>(&language_check)) return *error;

        if (has_pdf_signature(file_bytes)) {
            if (!valid_worker_file(pdfium_worker_options.executable)) {
                return provider_error(OperationErrorCode::not_found,
                                      "PDF OCR requires the separately installed local PDFium renderer.");
            }
            if (file_bytes.size() > pdfium_worker_options.maximum_input_bytes ||
                file_bytes.size() > kPdfiumWorkerMaximumInputBytes) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "The PDF exceeds the configured local renderer input limit.");
            }
            auto staged_path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
            if (const auto* error = std::get_if<OperationError>(&staged_path_result)) return *error;
            const auto staged_path = std::get<std::filesystem::path>(std::move(staged_path_result));
            const auto staged = write_private_artifact(staged_path, file_bytes, "PDF", cancellation);
            if (const auto* error = std::get_if<OperationError>(&staged)) return *error;

            PdfiumWorkerClient pdfium(pdfium_worker_options);
            auto document_result = pdfium.inspect_document(staged_path, "near-duplicate-ocr-inspect", cancellation);
            if (const auto* error = std::get_if<OperationError>(&document_result)) return *error;
            const auto& document = std::get<workers::PdfiumDocumentInfo>(document_result);
            if (document.input_bytes != file_bytes.size() || document.page_count == 0U ||
                document.page_count > pdfium_worker_options.maximum_pages ||
                document.pages.size() != document.page_count) {
                return provider_error(OperationErrorCode::invalid_input,
                                      "PDFium returned incomplete page coverage for local OCR.");
            }

            std::string text;
            constexpr std::uint32_t kOcrRenderDpi = 144U;
            for (std::uint32_t page_index = 0U; page_index < document.page_count; ++page_index) {
                if (cancellation.stop_requested()) {
                    return provider_error(OperationErrorCode::cancelled, "Local PDF OCR was cancelled.");
                }
                auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
                if (const auto* error = std::get_if<OperationError>(&artifact_result)) return *error;
                const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
                auto render_result = pdfium.render_page_rgb24(
                    staged_path, page_index, kOcrRenderDpi, artifact,
                    "near-duplicate-ocr-render-" + std::to_string(page_index), cancellation);
                if (const auto* error = std::get_if<OperationError>(&render_result)) return *error;
                const auto& rendered = std::get<workers::PdfiumRenderedPage>(render_result);
                if (rendered.page_index != page_index || rendered.page_count != document.page_count ||
                    rendered.artifact_path != artifact ||
                    rendered.width_pixels == 0U || rendered.height_pixels == 0U ||
                    rendered.byte_count > ocr_worker_options.maximum_image_bytes ||
                    rendered.width_pixels > ocr_worker_options.maximum_dimension ||
                    rendered.height_pixels > ocr_worker_options.maximum_dimension ||
                    static_cast<std::size_t>(rendered.width_pixels) * rendered.height_pixels >
                        ocr_worker_options.maximum_pixels ||
                    rendered.byte_count != rendered.row_stride_bytes * rendered.height_pixels) {
                    return provider_error(OperationErrorCode::invalid_input,
                                          "PDFium returned an unsupported or incomplete RGB24 OCR page.");
                }
                const auto page_geometry = document.pages[page_index];
                auto page_result = ocr.recognize_rgb24_page(
                    rendered.artifact_path, rendered.width_pixels, rendered.height_pixels,
                    rendered.row_stride_bytes, kOcrRenderDpi, tessdata_directory,
                    {page_geometry.width_points, page_geometry.height_points, 0U}, selected_languages,
                    "near-duplicate-ocr-page-" + std::to_string(page_index), {}, cancellation);
                if (const auto* error = std::get_if<OperationError>(&page_result)) return *error;
                auto page_text = join_ocr_page_text(
                    std::get<diagnostics::SearchablePdfOcrPage>(page_result), maximum_output_bytes - text.size());
                if (const auto* error = std::get_if<OperationError>(&page_text)) return *error;
                auto& recognized = std::get<std::string>(page_text);
                const std::size_t separator = text.empty() || recognized.empty() ? 0U : 1U;
                if (recognized.size() > maximum_output_bytes - text.size() ||
                    separator > maximum_output_bytes - text.size() - recognized.size()) {
                    return provider_error(OperationErrorCode::invalid_input,
                                          "Recognized PDF OCR text exceeds the configured document limit.");
                }
                if (separator != 0U) text.push_back('\n');
                text.append(recognized);
            }
            const auto cleaned = workspace.cleanup();
            if (const auto* error = std::get_if<OperationError>(&cleaned)) return *error;
            return text;
        }

        if (file_bytes.size() > diagnostics::kRasterImageDecoderMaximumInputBytes) {
            return provider_error(OperationErrorCode::invalid_input,
                                  "The local raster source exceeds the bounded image decoder input limit.");
        }
        const auto image_bytes = std::span<const std::uint8_t>{
            reinterpret_cast<const std::uint8_t*>(file_bytes.data()), file_bytes.size()};
        diagnostics::RasterImageDecodeOptions decode_options;
        decode_options.maximum_input_bytes = diagnostics::kRasterImageDecoderMaximumInputBytes;
        decode_options.maximum_pixels = std::min(diagnostics::kRasterImageDecoderMaximumPixels,
                                                  ocr_worker_options.maximum_pixels);
        decode_options.maximum_dimension = std::min(diagnostics::kRasterImageDecoderMaximumDimension,
                                                     ocr_worker_options.maximum_dimension);
        decode_options.maximum_output_bytes = ocr_worker_options.maximum_image_bytes;
        auto decoded_result = diagnostics::decode_raster_image_bytes(image_bytes, decode_options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&decoded_result)) return *error;
        auto decoded = std::get<diagnostics::DecodedRasterImage>(std::move(decoded_result));
        const double width_points = static_cast<double>(decoded.width) * 72.0 / 144.0;
        const double height_points = static_cast<double>(decoded.height) * 72.0 / 144.0;
        auto text_result = recognize_private_rgb24(
            workspace, ocr, decoded.rgb24, decoded.width, decoded.height, decoded.row_stride,
            144U, width_points, height_points, tessdata_directory, selected_languages,
            "near-duplicate-image-ocr", maximum_output_bytes, cancellation);
        if (const auto* error = std::get_if<OperationError>(&text_result)) return *error;
        const auto cleaned = workspace.cleanup();
        if (const auto* error = std::get_if<OperationError>(&cleaned)) return *error;
        return std::get<std::string>(std::move(text_result));
    };
}

} // namespace nudglet::desktop
