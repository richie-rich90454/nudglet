// SPDX-License-Identifier: GPL-3.0-only
#include "near_duplicate_pdfium_provider.h"

#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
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

[[nodiscard]] OperationError provider_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationResult<std::filesystem::path> private_data_root(
    const std::filesystem::path& configured_root) {
    if (!configured_root.empty()) return platform::ensure_private_directory(configured_root);
    return platform::ensure_user_application_directory(platform::ApplicationDirectoryKind::cache);
}

[[nodiscard]] OperationResult<std::monostate> write_private_pdf(
    const std::filesystem::path& path, std::span<const std::byte> bytes,
    std::stop_token cancellation) {
#if defined(_WIN32)
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT |
                                      FILE_FLAG_WRITE_THROUGH,
                                  nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return provider_error(GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                                  ? OperationErrorCode::invalid_input
                                  : OperationErrorCode::io_error,
                              "The private PDF staging file could not be created.");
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
                              cancellation.stop_requested() ? "PDF text extraction was cancelled."
                                                            : "The bounded PDF could not be staged privately.");
    }
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) {
        return provider_error(errno == EEXIST ? OperationErrorCode::invalid_input
                                              : OperationErrorCode::io_error,
                              "The private PDF staging file could not be created.");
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
                              cancellation.stop_requested() ? "PDF text extraction was cancelled."
                                                            : "The bounded PDF could not be staged privately.");
    }
#endif
    return std::monostate{};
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

} // namespace

NearDuplicateLocalTextEngine make_near_duplicate_pdfium_text_extractor(
    PdfiumWorkerClientOptions worker_options, std::filesystem::path private_data_root_path) {
    if (worker_options.executable.empty()) return {};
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
        const auto staged = write_private_pdf(staged_path, file_bytes, cancellation);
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

} // namespace nudglet::desktop
