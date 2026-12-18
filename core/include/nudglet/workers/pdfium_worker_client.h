// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/pdfium_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::workers {

struct PdfiumWorkerClientOptions {
    // The executable is supplied by the caller and started directly; it is never searched via PATH.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::size_t maximum_input_bytes{kPdfiumWorkerMaximumInputBytes};
    std::uint32_t maximum_pages{kPdfiumWorkerMaximumPages};
    std::size_t maximum_text_bytes{kPdfiumWorkerMaximumTextBytes};
    std::uint32_t maximum_render_dimension{kPdfiumWorkerMaximumRenderDimension};
    std::size_t maximum_render_pixels{kPdfiumWorkerMaximumRenderPixels};
};

struct PdfiumPageGeometry {
    std::uint32_t page_index{}; // Zero-based.
    double width_points{};
    double height_points{};
};

struct PdfiumDocumentInfo {
    std::uint32_t page_count{};
    std::size_t input_bytes{};
    std::vector<PdfiumPageGeometry> pages;
};

struct PdfiumPageText {
    std::uint32_t page_index{}; // Zero-based.
    std::uint32_t page_count{};
    std::size_t page_character_count{};
    // Embedded PDF text from this page; this is not OCR and may include text outside the visible crop.
    std::string text_utf8;
    bool truncated{};
    // Size of the local input opened by this worker call, used to cross-check repeated page reads.
    std::size_t input_bytes{};
};

struct PdfiumTextLayoutSpan {
    std::string text_utf8;
    double x_points{};
    double y_points{};
    double width_points{};
    double height_points{};
    std::uint32_t line_index{};
};

struct PdfiumPageTextLayout {
    std::uint32_t page_index{};
    std::uint32_t page_count{};
    std::size_t input_bytes{};
    double page_width_points{};
    double page_height_points{};
    std::vector<PdfiumTextLayoutSpan> spans;
    bool truncated{};
};

struct PdfiumRenderedPage {
    std::uint32_t page_index{}; // Zero-based.
    std::uint32_t page_count{};
    std::uint32_t width_pixels{};
    std::uint32_t height_pixels{};
    std::uint32_t dpi{};
    std::size_t row_stride_bytes{};
    std::size_t byte_count{};
    // Raw top-down RGB24 bytes are written here with exclusive creation. The caller owns cleanup,
    // so allocate this path from platform::PrivateTemporaryWorkspace rather than an ad hoc
    // temporary location.
    std::filesystem::path artifact_path;
};

// Uses the separately installed PDFium helper. PDFium and its large binary dependencies are not
// loaded into nudglet_core. The helper accepts only one local, bounded PDF operation per process.
class PdfiumWorkerClient {
  public:
    explicit PdfiumWorkerClient(PdfiumWorkerClientOptions options);

    [[nodiscard]] OperationResult<PdfiumDocumentInfo>
    inspect_document(const std::filesystem::path& input_pdf, std::string request_id,
                     std::stop_token cancellation = {}) const;

    [[nodiscard]] OperationResult<PdfiumPageText>
    extract_page_text(const std::filesystem::path& input_pdf, std::uint32_t page_index,
                      std::string request_id, std::stop_token cancellation = {}) const;

    [[nodiscard]] OperationResult<PdfiumPageTextLayout> extract_page_text_layout(
        const std::filesystem::path& input_pdf, std::uint32_t page_index,
        std::string request_id, std::stop_token cancellation = {}) const;

    [[nodiscard]] OperationResult<PdfiumRenderedPage>
    render_page_rgb24(const std::filesystem::path& input_pdf, std::uint32_t page_index,
                      std::uint32_t dpi, const std::filesystem::path& output_artifact,
                      std::string request_id, std::stop_token cancellation = {}) const;

  private:
    PdfiumWorkerClientOptions options_;
};

} // namespace nudglet::workers
