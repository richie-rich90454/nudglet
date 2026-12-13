// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

enum class NearDuplicateDocumentFormat { plain_text, xml, docx, odt, pdf, image, unsupported };
enum class NearDuplicateExtractionStatus {
    extracted,
    no_extractable_text,
    unsupported_format,
    engine_unavailable,
    extraction_failed,
    resource_limit_exceeded,
    fingerprint_limit_exceeded
};

inline constexpr std::size_t kNearDuplicateFingerprintSize = 64U;
inline constexpr std::size_t kNearDuplicateHardMaximumDocuments = 2'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumFileBytes = 256U << 20U;
inline constexpr std::size_t kNearDuplicateHardMaximumTotalInputBytes = 2U << 30U;
inline constexpr std::size_t kNearDuplicateHardMaximumTextBytesPerDocument = 64U << 20U;
inline constexpr std::size_t kNearDuplicateHardMaximumTotalTextBytes = 1U << 30U;
inline constexpr std::size_t kNearDuplicateHardMaximumEmbeddedXmlBytes = 64U << 20U;
inline constexpr std::size_t kNearDuplicateHardMaximumTokensPerDocument = 2'000'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumTotalTokens = 20'000'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumShinglesPerDocument = 100'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumTotalShingles = 5'000'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumPairComparisons = 1'000'000U;
inline constexpr std::size_t kNearDuplicateHardMaximumResultPairs = 250'000U;

// A configured local engine receives bounded file bytes, an output-text budget, and a stop token.
// It must honor the budget and return UTF-8 text; the caller validates its result before use.
// PDF text extraction should use the pinned PDFium SDK when available. OCR callbacks must use
// explicitly configured local OCR/rendering engines; this API never starts or downloads an engine.
using NearDuplicateLocalTextEngine = std::function<OperationResult<std::string>(
    std::span<const std::byte> file_bytes, std::size_t maximum_output_bytes, std::stop_token cancellation)>;

struct NearDuplicateLocalDocumentExtraction {
    std::string text;
    bool ocr_used{};
};

// A combined PDF engine can preserve embedded text while OCR is applied only to pages that have
// no searchable text. The explicit coverage bit reports whether any page was successfully OCR'd.
using NearDuplicateLocalDocumentEngine = std::function<OperationResult<NearDuplicateLocalDocumentExtraction>(
    std::span<const std::byte> file_bytes, std::size_t maximum_output_bytes, std::stop_token cancellation)>;

struct NearDuplicateDocumentOptions {
    std::size_t maximum_documents{200U};
    std::size_t maximum_file_bytes{64U << 20U};
    std::size_t maximum_total_input_bytes{512U << 20U};
    std::size_t maximum_extracted_text_bytes_per_document{8U << 20U};
    std::size_t maximum_total_extracted_text_bytes{128U << 20U};
    std::size_t maximum_embedded_xml_bytes{16U << 20U};
    std::size_t maximum_tokens_per_document{500'000U};
    std::size_t maximum_total_tokens{5'000'000U};
    std::size_t maximum_shingles_per_document{5'000U};
    std::size_t maximum_total_shingles{500'000U};
    std::size_t maximum_pair_comparisons{100'000U};
    std::size_t maximum_result_pairs{20'000U};
    double minimum_similarity{0.80};
    bool enable_local_ocr{false};
    NearDuplicateLocalTextEngine pdf_text_extractor;
    NearDuplicateLocalTextEngine local_ocr_extractor;
    NearDuplicateLocalDocumentEngine pdf_document_extractor;
};

struct NearDuplicateDocumentRecord {
    std::filesystem::path path;
    NearDuplicateDocumentFormat format{NearDuplicateDocumentFormat::unsupported};
    NearDuplicateExtractionStatus status{NearDuplicateExtractionStatus::unsupported_format};
    std::string message;
    std::string extraction_method;
    std::size_t extracted_text_bytes{};
    std::size_t token_count{};
    std::size_t fingerprint_shingle_count{};
    bool ocr_used{};
    std::array<std::uint64_t, kNearDuplicateFingerprintSize> fingerprint{};
};

struct NearDuplicateDocumentPair {
    std::size_t left_document_index{};
    std::size_t right_document_index{};
    // Estimated Jaccard similarity from a 64-value MinHash fingerprint.
    double similarity{};
};

struct NearDuplicateDocumentGroup {
    std::vector<std::size_t> document_indexes;
};

struct NearDuplicateDocumentReport {
    std::string fingerprint_algorithm{
        "NFKC case-folded Unicode word shingles (width up to 5), MinHash (64 permutations)"};
    std::vector<NearDuplicateDocumentRecord> documents;
    std::vector<NearDuplicateDocumentPair> similar_pairs;
    std::vector<NearDuplicateDocumentGroup> groups;
    std::size_t input_bytes_read{};
    std::size_t extracted_text_bytes{};
    std::size_t total_tokens{};
    std::size_t total_fingerprint_shingles{};
    std::size_t pair_comparisons{};
    std::size_t documents_with_text{};
    std::size_t documents_using_ocr{};
    bool fingerprints_truncated{};
    bool pair_comparisons_truncated{};
    bool result_pairs_truncated{};
};

// Extracts and compares documents without modifying inputs or sending data over a network.
// Built-in extractors support UTF-8/UTF-16 .txt/.text/.md/.markdown/.rst/.csv/.tsv/.log files,
// well-formed .xml/.xhtml, DOCX main-body text, and ODT content.xml. PDF text and OCR are delegated
// only to caller-configured local engines. Images with .png/.jpg/.jpeg/.tif/.tiff/.bmp/.webp
// extensions require an enabled local OCR callback. Ordinary HTML, RTF, legacy .doc, and all other
// extensions are reported unsupported and never parsed by guessing their format.
[[nodiscard]] OperationResult<NearDuplicateDocumentReport>
find_near_duplicate_documents(std::span<const std::filesystem::path> paths,
                              const NearDuplicateDocumentOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(NearDuplicateDocumentFormat format) noexcept;
[[nodiscard]] std::string_view to_string(NearDuplicateExtractionStatus status) noexcept;

} // namespace nudglet::diagnostics
