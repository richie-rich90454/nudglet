// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfStructureDoctorMaximumInputBytes = 32U * 1024U * 1024U;
inline constexpr std::size_t kPdfStructureDoctorMaximumOutputBytes = 64U * 1024U * 1024U;
inline constexpr std::size_t kPdfStructureDoctorMaximumObjects = 100'000U;
inline constexpr std::size_t kPdfStructureDoctorMaximumWarnings = 256U;
inline constexpr std::size_t kPdfStructureDoctorMaximumFindings = 256U;
inline constexpr std::size_t kPdfStructureDoctorMaximumMessageBytes = 512U;

enum class PdfStructureFindingKind {
    broken_xref,
    damaged_object_stream,
    invalid_object_reference,
    broken_trailer,
    invalid_stream_length,
    unsupported_version,
    structural_inconsistency,
    parser_error
};

enum class PdfStructureFindingSeverity { information, warning, error };

enum class PdfStructureRepairStatus {
    not_requested,
    no_repair_needed,
    unsupported,
    candidate_ready,
    candidate_failed_validation,
    candidate_output_limit_exceeded
};

struct PdfStructureFinding {
    PdfStructureFindingKind kind{PdfStructureFindingKind::structural_inconsistency};
    PdfStructureFindingSeverity severity{PdfStructureFindingSeverity::warning};
    std::string message;
    // qpdf object numbers are reported only when its diagnostic names one explicitly.
    std::uint32_t object_number{};
};

struct PdfStructureDoctorOptions {
    // Callers may lower these bounds but cannot raise them above the public hard limits.
    std::size_t maximum_input_bytes{kPdfStructureDoctorMaximumInputBytes};
    std::size_t maximum_output_bytes{kPdfStructureDoctorMaximumOutputBytes};
    std::size_t maximum_objects{kPdfStructureDoctorMaximumObjects};
    std::size_t maximum_warnings{kPdfStructureDoctorMaximumWarnings};
    std::size_t maximum_findings{kPdfStructureDoctorMaximumFindings};
    bool prepare_repair_candidate{};
};

struct PdfStructureDoctorReport {
    std::size_t input_bytes{};
    std::string pdf_version;
    std::size_t indexed_object_count{};
    std::size_t enumerated_object_count{};
    std::size_t stream_object_count{};
    std::size_t object_stream_count{};
    std::size_t qpdf_warning_count{};
    bool parsing_completed{};
    bool trailer_checked{};
    bool references_checked{};
    bool object_streams_checked{};
    bool stream_length_fields_checked{};
    bool all_objects_enumerated{};
    bool findings_truncated{};
    bool messages_truncated{};
    bool unsupported_pdf_version{};
    // qpdf's structure checks are useful but are not a full ISO 32000 conformance audit.
    bool qpdf_structure_checks_complete{};
    PdfStructureRepairStatus repair_status{PdfStructureRepairStatus::not_requested};
    // Populated only for a qpdf rewrite candidate that successfully reparses within the limits.
    std::vector<std::byte> repair_candidate_pdf;
    std::vector<PdfStructureFinding> findings;
};

// Inspects caller-owned PDF bytes using qpdf's public C++ API. Input is never modified. qpdf
// recovery warnings are treated as evidence, not proof that every PDF structural defect was
// found. Stream /Length entries are compared with qpdf's recovered raw stream byte counts under
// the same input-byte budget; this is not an independent audit of physical file offsets.
// Cancellation is observed between library operations; an active qpdf parse/write call cannot be
// interrupted.
[[nodiscard]] OperationResult<PdfStructureDoctorReport>
inspect_pdf_structure(std::span<const std::byte> pdf_bytes,
                      const PdfStructureDoctorOptions& options = {},
                      std::stop_token cancellation = {});

[[nodiscard]] const char* to_string(PdfStructureFindingKind kind) noexcept;
[[nodiscard]] const char* to_string(PdfStructureFindingSeverity severity) noexcept;
[[nodiscard]] const char* to_string(PdfStructureRepairStatus status) noexcept;

} // namespace nudglet::diagnostics
