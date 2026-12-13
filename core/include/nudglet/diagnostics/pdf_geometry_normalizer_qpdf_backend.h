// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/pdf_geometry_normalizer.h"

#include <cstddef>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfGeometryQpdfMaximumInputBytes = 128U << 20U;
inline constexpr std::size_t kPdfGeometryQpdfMaximumOutputBytes = kPdfGeometryNormalizerMaximumOutputBytes;
inline constexpr std::size_t kPdfGeometryQpdfMaximumObjects = 250'000U;

struct PdfGeometryQpdfBackendOptions {
    std::size_t maximum_input_bytes{kPdfGeometryQpdfMaximumInputBytes};
    std::size_t maximum_output_bytes{kPdfGeometryQpdfMaximumOutputBytes};
    std::size_t maximum_objects{kPdfGeometryQpdfMaximumObjects};
};

struct PdfGeometryQpdfInspection {
    PdfGeometryDocumentFacts document_facts;
    std::size_t object_count{};
    std::size_t stream_count{};
    bool qpdf_warnings_free{};
    std::vector<std::string> limitations;
};

struct PdfGeometryQpdfNormalizationResult {
    PdfGeometryNormalizationReport plan;
    PdfGeometryNormalizationVerification verification;
    std::vector<std::byte> output_pdf_bytes;
    std::string output_sha256;
};

struct PdfGeometryQpdfSavedCopy {
    std::filesystem::path output_path;
    std::size_t exact_output_bytes{};
    std::string output_sha256;
    bool exact_readback_verified{};
    PdfGeometryNormalizationReport plan;
    PdfGeometryNormalizationVerification verification;
};

// Inspects the exact bounded PDF bytes with qpdf and resolves inherited page boxes before
// producing facts for the geometry planner. Encrypted, signed, annotated, and destination-bearing
// documents are rejected because their page-relative structures need additional rewriting.
[[nodiscard]] OperationResult<PdfGeometryQpdfInspection> inspect_pdf_geometry_pdf(
    std::span<const std::byte> source_pdf_bytes,
    const PdfGeometryQpdfBackendOptions& backend_options = {},
    std::stop_token cancellation = {});

// Reads and inspects a bounded regular local file without following a file symlink.
[[nodiscard]] OperationResult<PdfGeometryQpdfInspection> inspect_pdf_geometry_file(
    const std::filesystem::path& source_path,
    const PdfGeometryQpdfBackendOptions& backend_options = {},
    std::stop_token cancellation = {});

// Plans and applies a matrix to the existing page content streams, writes to a bounded memory
// pipeline, reopens the exact output with qpdf, and verifies every output page box. No raster
// renderer or image resampler is used. No bytes are returned unless stream preservation and page
// geometry verification both succeed.
[[nodiscard]] OperationResult<PdfGeometryQpdfNormalizationResult> normalize_pdf_geometry_pdf(
    std::span<const std::byte> source_pdf_bytes,
    const PdfGeometryNormalizationOptions& normalization_options = {},
    const PdfGeometryQpdfBackendOptions& backend_options = {},
    std::stop_token cancellation = {});

// Reads a bounded local PDF, normalizes it, and publishes an exact verified copy only if the
// destination does not already exist. The final path is created atomically from a private sibling
// staging file; the exact published bytes are reopened and compared before success is returned.
[[nodiscard]] OperationResult<PdfGeometryQpdfSavedCopy> normalize_pdf_geometry_file(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const PdfGeometryNormalizationOptions& normalization_options = {},
    const PdfGeometryQpdfBackendOptions& backend_options = {},
    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
