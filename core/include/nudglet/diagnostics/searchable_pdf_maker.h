// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSearchablePdfMakerMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kSearchablePdfMakerMaximumOutputBytes = 256U << 20U;
inline constexpr std::size_t kSearchablePdfMakerMaximumPages = 10'000U;
inline constexpr std::size_t kSearchablePdfMakerMaximumBlocksPerPage = 20'000U;
inline constexpr std::size_t kSearchablePdfMakerMaximumTotalBlocks = 100'000U;
inline constexpr std::size_t kSearchablePdfMakerMaximumTextBytesPerBlock = 64U << 10U;
inline constexpr std::size_t kSearchablePdfMakerMaximumOcrTextBytes = 16U << 20U;
inline constexpr std::size_t kSearchablePdfMakerMaximumLanguages = 16U;
inline constexpr std::size_t kSearchablePdfMakerMaximumLanguageTagBytes = 35U;
inline constexpr std::size_t kSearchablePdfMakerMaximumIdBytes = 64U;
inline constexpr double kSearchablePdfMakerMaximumPageDimensionPoints = 14'400.0;

enum class SearchablePdfOcrPageState { complete, no_text, partial, unavailable, failed };

// Dimensions describe the displayed page after rotation. OCR boxes use points with origin at
// the displayed page's upper-left corner. A writer must transform them into its PDF coordinates.
struct SearchablePdfPageGeometry {
    double display_width_points{};
    double display_height_points{};
    std::uint16_t rotation_degrees{};
};

struct SearchablePdfOcrBlock {
    std::string block_id;
    std::string text;
    double x_points{};
    double y_points{};
    double width_points{};
    double height_points{};
    std::uint32_t reading_order{};
    double confidence{};
    std::string language_tag;
};

struct SearchablePdfOcrPage {
    SearchablePdfOcrPageState state{SearchablePdfOcrPageState::unavailable};
    std::vector<SearchablePdfOcrBlock> blocks;
};

struct SearchablePdfMakerRequest {
    // Bytes are borrowed for this call. The core does not parse or modify the source PDF.
    std::span<const std::byte> source_pdf_bytes;
    // Complete page geometry must come from a caller's local PDF parser/renderer.
    std::vector<SearchablePdfPageGeometry> source_page_geometry;
    std::vector<std::string> selected_languages;
    // Exactly one complete or explicit no-text result is required for every source page.
    std::vector<SearchablePdfOcrPage> ocr_pages;
};

struct SearchablePdfMakerOptions {
    std::size_t maximum_output_bytes{kSearchablePdfMakerMaximumOutputBytes};
    double minimum_block_confidence{0.0};
};

// The writer is caller-configured and must be local. It receives pages normalized into stable
// reading order and returns the exact output bytes; this core does not serialize PDF objects.
using SearchablePdfWriterCallback = std::function<OperationResult<std::vector<std::byte>>(
    std::span<const std::byte> source_pdf_bytes,
    std::span<const SearchablePdfOcrPage> pages_in_reading_order,
    const SearchablePdfMakerOptions& options, std::stop_token cancellation)>;

struct SearchablePdfWriter {
    std::string writer_id;
    SearchablePdfWriterCallback write;
};

struct SearchablePdfVerificationEvidence {
    std::string verifier_id;
    bool independent_of_writer{};
    std::string source_sha256_hex;
    std::string output_sha256_hex;
    bool source_pdf_structurally_valid{};
    bool output_pdf_structurally_valid{};
    bool searchable_layer_structure_valid{};
    bool same_visual_rendering_method_and_settings{};
    std::uint32_t source_page_count{};
    std::uint32_t output_page_count{};
    std::vector<SearchablePdfPageGeometry> source_page_geometry;
    std::vector<SearchablePdfPageGeometry> output_page_geometry;
    // Digests must be produced by the same deterministic renderer and settings for both files.
    std::vector<std::string> source_visual_sha256_by_page;
    std::vector<std::string> output_visual_sha256_by_page;
    // Independently extracted output text must map all supplied OCR blocks in reading order.
    std::vector<std::vector<std::string>> searchable_block_ids_by_page;
};

using SearchablePdfVerifierCallback = std::function<OperationResult<SearchablePdfVerificationEvidence>(
    std::span<const std::byte> source_pdf_bytes, std::span<const std::byte> output_pdf_bytes,
    std::span<const SearchablePdfPageGeometry> source_page_geometry,
    std::span<const SearchablePdfOcrPage> expected_ocr_pages,
    std::stop_token cancellation)>;

struct SearchablePdfOutputVerifier {
    std::string verifier_id;
    SearchablePdfVerifierCallback verify;
};

struct SearchablePdfMakerReport {
    // Output bytes are returned only after independent structural, text-layer, page-geometry,
    // and rendered-visual checks pass. OCR text is present in the returned PDF by design, but
    // is not copied into separate report strings or diagnostics.
    std::vector<std::byte> searchable_pdf_bytes;
    std::string source_sha256_hex;
    std::string output_sha256_hex;
    std::string verifier_id;
    std::size_t source_bytes{};
    std::size_t output_bytes{};
    std::size_t page_count{};
    std::size_t text_block_count{};
    std::size_t no_text_page_count{};
    std::vector<std::string> selected_languages;
    std::optional<double> minimum_confidence;
    std::optional<double> mean_confidence;
    bool searchable_layer_verified{};
    bool original_visual_content_preserved{};
    bool source_data_mutated{};
};

// Builds a reviewable searchable PDF using caller-supplied OCR and a caller-configured writer.
// A separate verifier must attest to the exact source/output bytes, valid PDF structure,
// searchable text coverage for every supplied OCR block, unchanged page geometry, and identical
// per-page render digests. If any evidence is absent or inconsistent, no output bytes are returned.
[[nodiscard]] OperationResult<SearchablePdfMakerReport>
make_searchable_pdf(const SearchablePdfMakerRequest& request, const SearchablePdfWriter& writer,
                    const SearchablePdfOutputVerifier& verifier,
                    const SearchablePdfMakerOptions& options = {}, std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
