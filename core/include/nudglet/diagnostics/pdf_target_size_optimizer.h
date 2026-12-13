// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfTargetOptimizerMaximumPages = 512U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumAssets = 2'048U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumOptions = 4'096U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumOptionsPerAsset = 16U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumIdentifierBytes = 80U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumBytes = std::size_t{1U} << 40U;
inline constexpr std::size_t kPdfTargetOptimizerMaximumPixelsPerAsset = 100'000'000U;

struct PdfImageCompressionOption {
    // Opaque backend-provided candidate identifier. It is echoed but never interpreted as a path.
    std::string option_id;
    std::size_t output_bytes{};
    // Caller-measured normalized quality loss in [0, 1]; lower is better.
    double quality_loss{};
    // Exactly one unchanged source option must exist for each mutable image.
    bool changes_content{};
};

struct PdfImageOptimizationAsset {
    std::string asset_id;
    std::size_t original_bytes{};
    std::size_t pixel_count{};
    bool protected_image{};
    // Protected images and images on protected pages must have no candidate options.
    std::vector<PdfImageCompressionOption> options;
};

struct PdfOptimizationPageFacts {
    // Pages are one-based and must cover the document consecutively.
    std::size_t page_number{};
    std::size_t original_bytes{};
    bool protected_page{};
    // These bytes are fixed; the planner never offers transformations for vector or font content.
    std::size_t fixed_non_image_bytes{};
    std::size_t vector_content_bytes{};
    std::size_t font_bytes{};
    std::vector<PdfImageOptimizationAsset> images;
};

struct PdfTargetOptimizationInput {
    std::size_t source_pdf_bytes{};
    std::size_t target_bytes{}; // Maximum requested output size, not an exact-size promise.
    // Fixed document-level objects such as the cross-reference table and trailer.
    std::size_t shared_fixed_bytes{};
    std::vector<PdfOptimizationPageFacts> pages;
};

struct PdfTargetOptimizerOptions {
    // Per-call limits may be lowered but cannot exceed the public hard limits.
    std::size_t maximum_pages{kPdfTargetOptimizerMaximumPages};
    std::size_t maximum_assets{kPdfTargetOptimizerMaximumAssets};
    std::size_t maximum_options{kPdfTargetOptimizerMaximumOptions};
};

enum class PdfTargetOptimizationOutcome { target_feasible, target_infeasible };
enum class PdfWriterVerificationStatus {
    writer_evidence_incomplete,
    target_met_preservation_unconfirmed,
    target_met_preserved,
    target_missed
};

struct PdfImageOptionSelection {
    std::size_t page_number{};
    std::string asset_id;
    std::string option_id; // Empty for protected assets, which are kept byte-for-byte as supplied.
    std::size_t original_bytes{};
    std::size_t planned_bytes{};
    double quality_loss{};
    bool protected_image{};
    bool changes_content{};
};

struct PdfPageSizeComparison {
    std::size_t page_number{};
    std::size_t original_bytes{};
    std::size_t planned_bytes{};
    std::size_t fixed_non_image_bytes{};
    std::size_t image_count{};
    std::size_t changed_image_count{};
    bool protected_page{};
};

struct PdfTargetOptimizationReport {
    PdfTargetOptimizationOutcome outcome{PdfTargetOptimizationOutcome::target_infeasible};
    std::size_t source_pdf_bytes{};
    std::size_t target_bytes{};
    std::size_t minimum_achievable_bytes{};
    std::size_t estimated_output_bytes{};
    std::size_t estimated_bytes_saved{};
    double total_quality_cost{}; // Sum of per-image quality_loss * pixel_count.
    std::size_t changed_image_count{};
    bool uses_deterministic_greedy_selection{true};
    bool vector_content_preserved_by_plan{true};
    bool font_content_preserved_by_plan{true};
    bool whole_document_rasterization_suggested{};
    // Planning never writes a PDF. These stay false until separate writer evidence is verified.
    bool writer_evidence_supplied{};
    bool pdf_change_confirmed{};
    bool compression_confirmed{};
    std::vector<PdfPageSizeComparison> pages;
    std::vector<PdfImageOptionSelection> image_selections;
};

struct PdfOptimizationWriterEvidence {
    bool write_completed{};
    bool exact_final_byte_count_measured{};
    std::optional<std::size_t> final_pdf_bytes;
    bool selected_plan_applied{};
    bool protected_pages_preserved{};
    bool protected_images_preserved{};
    bool vector_content_preserved{};
    bool font_content_preserved{};
};

struct PdfTargetSizeVerification {
    PdfWriterVerificationStatus status{PdfWriterVerificationStatus::writer_evidence_incomplete};
    bool writer_evidence_complete{};
    std::optional<std::size_t> exact_final_pdf_bytes;
    std::optional<bool> estimated_size_matches_exact_size;
    std::optional<bool> target_met;
    bool plan_application_confirmed{};
    bool protected_content_confirmed{};
    bool vector_content_confirmed{};
    bool font_content_confirmed{};
    bool pdf_change_confirmed{};
    bool compression_confirmed{};
};

// Plans image-candidate choices using caller-supplied byte sizes and quality-loss measurements.
// Page facts must partition the source PDF exactly. Fixed page/document bytes, vector content, font
// bytes, protected pages, and protected images are never changed by this planner. Candidate choice
// uses deterministic marginal quality-cost per byte saved; it is bounded but not globally optimal.
// No PDF writer is invoked and no whole-document rasterization is proposed.
[[nodiscard]] OperationResult<PdfTargetOptimizationReport>
plan_pdf_target_size(const PdfTargetOptimizationInput& input,
                     const PdfTargetOptimizerOptions& options = {},
                     std::stop_token cancellation = {});

// Revalidates the supplied plan against the original facts and reports an exact final byte count
// only when a completed writer explicitly supplies that measurement. Compression/change claims
// require plan-application and preservation attestations from the writer.
[[nodiscard]] OperationResult<PdfTargetSizeVerification>
verify_pdf_target_size_output(const PdfTargetOptimizationInput& input,
                              const PdfTargetOptimizationReport& plan,
                              const PdfOptimizationWriterEvidence& writer_evidence,
                              const PdfTargetOptimizerOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(PdfTargetOptimizationOutcome outcome) noexcept;
[[nodiscard]] std::string_view to_string(PdfWriterVerificationStatus status) noexcept;

} // namespace nudglet::diagnostics
