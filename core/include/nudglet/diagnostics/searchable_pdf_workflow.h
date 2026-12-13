// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/searchable_pdf_maker.h"
#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/podofo_searchable_pdf_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

struct SearchablePdfLanguageSelection {
    // Exact installed *.traineddata stem, for example "eng" or "chi_sim".
    std::string tesseract_language_id;
    // Explicit BCP-47 language tag associated with the selected local model.
    std::string bcp47_tag;
};

struct SearchablePdfWorkflowRequest {
    std::filesystem::path source_pdf_path;
    std::filesystem::path output_pdf_path;
    std::filesystem::path font_file_path;
    std::filesystem::path tessdata_directory;
    // Existing per-user application data directory used by the shared private workspace API.
    // It must already exist as a real, non-symlink directory; the workflow does not create roots.
    std::filesystem::path private_workspace_root;
    std::vector<SearchablePdfLanguageSelection> languages;
    std::uint32_t ocr_dpi{300U};
    double minimum_block_confidence{};
};

enum class SearchablePdfWorkflowStage {
    preflight,
    inspect_source,
    render_and_recognize,
    write_text_layer,
    verify_output,
    publish_output,
    complete
};

struct SearchablePdfWorkflowProgress {
    SearchablePdfWorkflowStage stage{SearchablePdfWorkflowStage::preflight};
    std::size_t completed_pages{};
    std::size_t total_pages{};
    std::uint32_t stage_percent{};
};

using SearchablePdfWorkflowProgressCallback =
    std::function<void(const SearchablePdfWorkflowProgress&)>;

struct SearchablePdfWorkflowOptions {
    workers::PdfiumWorkerClientOptions pdfium;
    workers::TesseractOcrWorkerClientOptions tesseract;
    workers::PodofoSearchablePdfWorkerClientOptions podofo;
    std::uint32_t visual_verification_dpi{96U};
    std::size_t maximum_output_bytes{kSearchablePdfMakerMaximumOutputBytes};
};

struct SearchablePdfWorkflowReport {
    std::filesystem::path output_pdf_path;
    std::string source_sha256_hex;
    std::string output_sha256_hex;
    std::string verifier_id{"pdfium-structure-text-and-render-v1"};
    std::size_t source_bytes{};
    std::size_t output_bytes{};
    std::size_t page_count{};
    std::size_t text_block_count{};
    std::size_t no_text_page_count{};
    std::optional<double> minimum_block_confidence;
    std::optional<double> mean_block_confidence;
    std::vector<std::string> selected_tesseract_languages;
    std::vector<std::string> provider_limitations;
    bool output_structure_verified{};
    bool searchable_text_verified{};
    bool page_geometry_preserved{};
    bool page_visuals_preserved{};
    bool final_persisted_bytes_match_attested_bytes{};
};

// Builds and publishes a searchable PDF using only explicitly selected local providers and
// local language data. Source, render, OCR, and generated PDF artifacts live in a private
// temporary directory under private_workspace_root. That per-user application data root must
// already exist. The final output must be new; existing paths are never replaced.
[[nodiscard]] OperationResult<SearchablePdfWorkflowReport> make_searchable_pdf_from_file(
    const SearchablePdfWorkflowRequest& request, const SearchablePdfWorkflowOptions& options = {},
    const SearchablePdfWorkflowProgressCallback& progress = {}, std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
