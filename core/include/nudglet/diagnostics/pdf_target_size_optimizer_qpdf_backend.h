// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumInputBytes = 128U << 20U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumOutputBytes = 128U << 20U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumObjects = 250'000U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumImages = 8'192U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumDecodedPixels = 64'000'000U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumCandidateBytes = 128U << 20U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumRecompressionSteps = 8U;
inline constexpr std::size_t kPdfTargetOptimizerQpdfMaximumCandidateWrites = 64U;

struct PdfTargetQpdfImageResource {
    // qpdf object/generation identifier, used only for display and correlation within this report.
    std::string object_id;
    std::size_t encoded_bytes{};
    std::size_t width{};
    std::size_t height{};
    std::size_t pixel_count{};
    std::size_t bits_per_component{};
    std::string color_space;
    std::string filter;
    std::vector<std::size_t> page_numbers;
    bool shared_across_pages{};
    bool image_samples_are_decoded{};
    bool recompression_supported{};
    std::string coverage_note;
};

struct PdfTargetQpdfPageInspection {
    std::size_t page_number{};
    std::array<double, 4U> media_box{};
    int rotation_degrees{};
    std::vector<std::string> image_object_ids;
    bool contains_form_xobjects{};
};

struct PdfTargetQpdfInspection {
    std::filesystem::path source_path;
    std::size_t source_pdf_bytes{};
    std::string source_sha256;
    std::size_t object_count{};
    std::size_t reachable_stream_count{};
    bool qpdf_warnings_free{};
    bool copy_writer_supported{};
    std::vector<PdfTargetQpdfPageInspection> pages;
    std::vector<PdfTargetQpdfImageResource> images;
    std::vector<std::string> limitations;
};

struct PdfTargetQpdfCopyResult {
    std::filesystem::path source_path;
    std::filesystem::path output_path;
    std::size_t source_pdf_bytes{};
    std::size_t exact_output_pdf_bytes{};
    std::size_t bytes_saved{};
    std::string source_sha256;
    std::string output_sha256;
    bool source_unchanged{};
    bool output_readback_matches{};
    bool qpdf_reopen_verified{};
    bool page_geometry_preserved{};
    bool image_resources_preserved{};
    bool all_reachable_streams_preserved{};
    std::size_t protected_page_count{};
    std::size_t packed_object_count{};
    std::vector<std::string> limitations;
};

struct PdfTargetQpdfImageChange {
    std::string object_id;
    std::vector<std::size_t> page_numbers;
    std::size_t original_encoded_bytes{};
    std::size_t output_encoded_bytes{};
    std::size_t width{};
    std::size_t height{};
    unsigned jpeg_quality{};
    // (integer FFmpeg qscale - 2) / 29; this is an encoder-setting proxy, not perceptual loss.
    double normalized_quality_loss{};
    bool shared_across_pages{};
    bool user_selected_quality{};
};

struct PdfTargetQpdfImageQualitySelection {
    // Exact qpdf image object ID from the current local inspection.
    std::string image_object_id;
    // One supported JPEG quality setting in [20, 95]. This candidate is applied exactly;
    // the optimizer will not silently substitute another quality for this image.
    unsigned jpeg_quality{};
};

struct PdfTargetQpdfOptimizationOptions {
    std::size_t target_bytes{};
    // Optional binding to a prior local inspection. Required by UI callers when options contain
    // object IDs chosen from that inspection, so stale rows cannot target a changed source file.
    std::string expected_source_sha256;
    std::vector<std::size_t> protected_page_numbers;
    std::vector<std::string> protected_image_object_ids;
    // Optional user-selected per-image JPEG settings. Other eligible images remain under the
    // bounded target planner. Explicit selections are honored exactly or fail closed.
    std::vector<PdfTargetQpdfImageQualitySelection> image_quality_selections;
    // Pixel-count policy is used because placement-aware DPI requires a full PDF renderer. A value
    // of zero disables this policy; unsupported source image types remain protected automatically.
    std::size_t minimum_image_pixels{};
    // Normalized codec-setting loss proxy in [0, 1]. It is not a perceptual image-quality test.
    double maximum_normalized_quality_loss{0.50};
    // JPEG quality levels are tried from highest to lowest. Values must be unique and within 20..95.
    std::vector<unsigned> jpeg_quality_steps{90U, 80U, 70U, 60U, 50U, 40U};
    std::size_t maximum_total_decoded_pixels{kPdfTargetOptimizerQpdfMaximumDecodedPixels};
    std::size_t maximum_total_candidate_bytes{kPdfTargetOptimizerQpdfMaximumCandidateBytes};
    // Limits the number of independently written exact-size candidates. A result is only published
    // when one of those complete candidates fits target_bytes exactly as measured on disk.
    std::size_t maximum_candidate_writes{kPdfTargetOptimizerQpdfMaximumCandidateWrites};
};

// Reports the bounded FFmpeg encoder's normalized quantizer-setting proxy. This describes the
// integer qscale selected for the encoder, not perceptual loss or a predicted visual score. It
// returns NaN for requested quality values outside the supported 20..95 range.
[[nodiscard]] double pdf_target_jpeg_quality_setting_loss_proxy(unsigned jpeg_quality) noexcept;

struct PdfTargetQpdfOptimizationResult {
    std::filesystem::path source_path;
    std::filesystem::path output_path;
    std::string source_sha256;
    std::string output_sha256;
    std::size_t source_pdf_bytes{};
    std::optional<std::size_t> exact_output_pdf_bytes;
    std::optional<std::size_t> bytes_saved;
    std::size_t target_bytes{};
    bool target_met{};
    bool output_created{};
    bool source_unchanged{};
    bool output_readback_matches{};
    bool qpdf_reopen_verified{};
    bool exact_target_size_verified{};
    bool page_geometry_preserved{};
    bool protected_pages_preserved{};
    bool protected_images_preserved{};
    bool vector_content_preserved{};
    bool font_content_preserved{};
    bool all_non_candidate_streams_preserved{};
    std::size_t protected_page_count{};
    std::size_t protected_image_count{};
    std::vector<PdfTargetQpdfImageQualitySelection> requested_image_quality_selections;
    std::vector<PdfTargetQpdfImageChange> image_changes;
    // Page numbers whose rendered appearance changed due to one or more recompressed images.
    // Callers can use the isolated PDFium worker to render before/after preview pairs.
    std::vector<std::size_t> affected_page_numbers;
    std::vector<std::string> limitations;
};

struct PdfTargetQpdfBackendOptions {
    std::size_t maximum_input_bytes{kPdfTargetOptimizerQpdfMaximumInputBytes};
    std::size_t maximum_output_bytes{kPdfTargetOptimizerQpdfMaximumOutputBytes};
    std::size_t maximum_objects{kPdfTargetOptimizerQpdfMaximumObjects};
    std::size_t maximum_images{kPdfTargetOptimizerQpdfMaximumImages};
};

// Reads and inspects a regular local PDF without following a final-component symlink. qpdf parses
// page boxes, rotations, page/form image-resource relationships, encoded stream sizes and hashes.
// It does not decode pixels or render previews.
[[nodiscard]] OperationResult<PdfTargetQpdfInspection> inspect_pdf_target_size_file(
    const std::filesystem::path& source_path,
    const PdfTargetQpdfBackendOptions& options = {},
    std::stop_token cancellation = {});

// Creates a new, smaller local copy by asking qpdf to pack eligible non-stream objects into object
// streams and discard unreachable objects. Every reachable source stream (including image samples,
// page content, fonts and profiles) must remain byte-for-byte identical after an independent qpdf
// reopen. Protected pages are checked for unchanged geometry and image-resource coverage. This
// operation never rasterizes pages or recompresses image samples; it fails closed when preservation
// evidence is incomplete, when the output is not smaller, or when the destination already exists.
[[nodiscard]] OperationResult<PdfTargetQpdfCopyResult> create_pdf_target_size_compact_copy(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const std::vector<std::size_t>& protected_page_numbers,
    const PdfTargetQpdfBackendOptions& options = {},
    std::stop_token cancellation = {});

// Recompresses only supported, bounded, standalone DCT/JPEG image resources. Images referenced by
// protected pages and explicitly protected image IDs are never modified. Shared resources are
// modified once only if every referencing page is unprotected. A caller may force exact generated
// JPEG quality settings for selected images; those settings are never substituted, while all other
// eligible images remain under the bounded target planner. Page content streams, vectors, fonts,
// profiles, and all other reachable streams must remain byte-identical on independent reopen. A
// verified output is published only if its exact byte count is at most target_bytes. If the bounded
// candidate search cannot reach that size without crossing the quality/pixel policy, a result is
// returned with target_met=false and no output file is created. Unsupported filters, masks, color
// spaces, signatures, forms, annotation appearances, and unresolved resources fail closed.
[[nodiscard]] OperationResult<PdfTargetQpdfOptimizationResult> optimize_pdf_target_size_file(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const PdfTargetQpdfOptimizationOptions& options,
    const PdfTargetQpdfBackendOptions& backend_options = {},
    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
