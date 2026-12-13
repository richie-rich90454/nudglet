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
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kUploadDoctorMaximumProfileEntries = 64U;
inline constexpr std::size_t kUploadDoctorMaximumPages = 100'000U;
inline constexpr std::size_t kUploadDoctorMaximumPageDimensions = 100'000U;
inline constexpr std::size_t kUploadDoctorMaximumProposals = 8U;
inline constexpr std::size_t kUploadDoctorMaximumProposalBytes = 64U << 20U;
inline constexpr std::size_t kUploadDoctorMaximumEvidenceBytes = 128U << 20U;
inline constexpr std::size_t kUploadDoctorMaximumIssues = 256U;
inline constexpr std::size_t kUploadDoctorMaximumIdBytes = 64U;
inline constexpr std::uint64_t kUploadDoctorMaximumFileSizeBytes = 1ULL << 40U;
inline constexpr double kUploadDoctorMaximumPageDimensionPoints = 14'400.0;
inline constexpr std::size_t kUploadDoctorMaximumInspectionBytes = 32U * 1024U * 1024U;
inline constexpr std::size_t kUploadDoctorMaximumInspectionPages = 10'000U;
inline constexpr std::size_t kUploadDoctorMaximumInspectionTreeNodes = 100'000U;

enum class UploadObservationState { observed, partial, unavailable, failed };
enum class UploadFileSignature { pdf, jpeg, png, tiff, office_zip, plain_text, unknown };
enum class UploadStructuralValidity { valid, invalid, incomplete };
enum class UploadEncryptionPolicy { unrestricted, require_unencrypted, require_encrypted };
enum class UploadCorrectionAction {
    change_extension,
    reduce_file_size,
    convert_pdf_version,
    remove_encryption,
    embed_fonts,
    add_font_mappings,
    adjust_page_dimensions,
    add_or_repair_signature,
    remove_metadata,
    repair_structure,
    other
};
enum class UploadDoctorFactKind {
    extension,
    signature,
    file_size,
    page_count,
    page_dimensions,
    pdf_version,
    encryption,
    unembedded_fonts,
    unmapped_fonts,
    digital_signatures,
    invalid_digital_signatures,
    metadata_fields,
    sensitive_metadata_fields,
    structural_validity
};
enum class UploadDoctorIssueKind {
    required_fact_unavailable,
    unknown_file_signature,
    extension_not_allowed,
    signature_not_allowed,
    extension_signature_mismatch,
    file_size_below_minimum,
    file_size_above_maximum,
    page_count_below_minimum,
    page_count_above_maximum,
    page_dimensions_out_of_range,
    pdf_version_not_allowed,
    encryption_policy_mismatch,
    too_many_unembedded_fonts,
    too_many_unmapped_fonts,
    too_few_digital_signatures,
    invalid_digital_signatures,
    too_many_metadata_fields,
    sensitive_metadata_present,
    invalid_document_structure,
    incomplete_document_structure,
    corrected_copy_not_verified,
    corrected_copy_does_not_meet_profile
};
enum class UploadDoctorIssueSeverity { warning, error };

template <typename T> struct UploadObservation {
    UploadObservationState state{UploadObservationState::unavailable};
    std::optional<T> value;
};

struct UploadPageDimensions {
    double width_points{};
    double height_points{};
};

// Facts may be supplied by a caller or collected from a bounded local byte span by
// inspect_upload_file. The inspector only derives format facts that its local parsers support.
struct UploadDoctorFacts {
    UploadObservation<std::string> extension;
    UploadObservation<UploadFileSignature> signature;
    UploadObservation<std::uint64_t> file_size_bytes;
    UploadObservation<std::uint32_t> page_count;
    UploadObservation<std::vector<UploadPageDimensions>> page_dimensions;
    UploadObservation<std::string> pdf_version;
    UploadObservation<bool> encrypted;
    UploadObservation<std::uint32_t> unembedded_font_count;
    UploadObservation<std::uint32_t> unmapped_font_count;
    UploadObservation<std::uint32_t> digital_signature_count;
    UploadObservation<std::uint32_t> invalid_digital_signature_count;
    UploadObservation<std::uint32_t> metadata_field_count;
    UploadObservation<std::uint32_t> sensitive_metadata_field_count;
    UploadObservation<UploadStructuralValidity> structural_validity;
};

struct UploadDoctorInspectionOptions {
    std::size_t maximum_input_bytes{kUploadDoctorMaximumInspectionBytes};
    std::size_t maximum_pages{kUploadDoctorMaximumInspectionPages};
    std::size_t maximum_tree_nodes{kUploadDoctorMaximumInspectionTreeNodes};
};

struct UploadPageDimensionBounds {
    double minimum_width_points{};
    double maximum_width_points{};
    double minimum_height_points{};
    double maximum_height_points{};
};

// Constraints are opt-in. If a constraint needs a fact that the caller marks unavailable, the
// report says the requirement could not be checked instead of treating the missing fact as valid.
struct UploadDoctorProfile {
    std::string profile_id;
    std::vector<std::string> allowed_extensions;
    std::vector<UploadFileSignature> allowed_signatures;
    std::optional<std::uint64_t> minimum_file_size_bytes;
    std::optional<std::uint64_t> maximum_file_size_bytes;
    std::optional<std::uint32_t> minimum_page_count;
    std::optional<std::uint32_t> maximum_page_count;
    std::optional<UploadPageDimensionBounds> page_dimension_bounds;
    std::vector<std::string> allowed_pdf_versions;
    UploadEncryptionPolicy encryption_policy{UploadEncryptionPolicy::unrestricted};
    std::optional<std::uint32_t> maximum_unembedded_fonts;
    std::optional<std::uint32_t> maximum_unmapped_fonts;
    std::optional<std::uint32_t> minimum_digital_signatures;
    bool require_all_signatures_valid{};
    std::optional<std::uint32_t> maximum_metadata_fields;
    std::optional<std::uint32_t> maximum_sensitive_metadata_fields;
    bool require_structurally_valid{};
};

struct UploadDoctorOptions {
    std::size_t maximum_proposals{kUploadDoctorMaximumProposals};
    std::size_t maximum_proposal_bytes{kUploadDoctorMaximumProposalBytes};
    std::size_t maximum_evidence_bytes{kUploadDoctorMaximumEvidenceBytes};
    std::size_t maximum_issues{kUploadDoctorMaximumIssues};
};

struct UploadDoctorIssue {
    UploadDoctorIssueKind kind{UploadDoctorIssueKind::required_fact_unavailable};
    UploadDoctorIssueSeverity severity{UploadDoctorIssueSeverity::warning};
    UploadDoctorFactKind related_fact{UploadDoctorFactKind::extension};
    std::optional<std::size_t> first_page_index;
    std::size_t occurrence_count{1U};
    std::string explanation;
    std::string recommendation;
};

struct UploadDoctorAvailability {
    UploadDoctorFactKind fact{UploadDoctorFactKind::extension};
    UploadObservationState state{UploadObservationState::unavailable};
};

struct UploadDoctorVerifierEvidence {
    // The verifier must be independent of the component that created the proposal. The core
    // checks this declaration and applies the upload profile to the verifier's observed facts.
    std::string verifier_id;
    bool independent_of_producer{};
    // SHA-256 of the exact corrected bytes, computed by the caller's verifier.
    std::string output_sha256_hex;
    UploadDoctorFacts verified_facts;
};

struct UploadDoctorCorrectionCandidate {
    std::string proposal_id;
    std::string producer_id;
    UploadCorrectionAction proposed_action{UploadCorrectionAction::other};
    std::span<const std::byte> corrected_copy_bytes;
};

using UploadDoctorOutputVerifier = std::function<OperationResult<UploadDoctorVerifierEvidence>(
    std::span<const std::byte> corrected_copy_bytes, std::stop_token cancellation)>;

struct UploadDoctorVerifiedCorrectionProposal {
    std::string proposal_id;
    UploadCorrectionAction proposed_action{UploadCorrectionAction::other};
    std::string verifier_id;
    std::string output_sha256_hex;
    std::size_t output_bytes{};
    bool profile_compliant{};
};

// A byte-for-byte extension-copy option. The file contents are not retained or returned by the
// planner; the caller keeps the exact bounded source span and may save it only after presenting
// this independently verified option to the user.
struct UploadDoctorExtensionCopyProposal {
    std::string proposal_id;
    std::string output_extension;
    std::string verifier_id;
    std::string output_sha256_hex;
    std::size_t output_bytes{};
    bool profile_compliant{};
    bool extension_choice_is_ambiguous{};
};

struct UploadDoctorExtensionCopyPlan {
    std::vector<UploadDoctorExtensionCopyProposal> proposals;
    // Explains why no proposal was produced or why the complete choice set was withheld.
    std::string notice;
};

struct UploadDoctorReport {
    std::string profile_id;
    UploadDoctorFacts observed_facts;
    std::vector<UploadDoctorAvailability> fact_availability;
    std::vector<UploadDoctorIssue> issues;
    std::vector<UploadDoctorVerifiedCorrectionProposal> verified_correction_proposals;
    std::size_t unverified_correction_proposal_count{};
    bool profile_checks_complete{};
    bool profile_compliant{};
    bool issues_truncated{};
    // The core receives read-only spans and never writes or retains corrected-copy bytes.
    bool source_data_mutated{};
};

// Validates bounded observations against a validated user-defined upload
// profile. Optional corrected-copy candidates are never written or returned as bytes. They are
// included as verified proposals only if a caller-provided independent verifier examines the
// exact candidate bytes, reports a valid SHA-256 digest and bounded facts, and those facts satisfy
// the same profile. The verifier is a trust boundary; the core does not implement file parsers.
[[nodiscard]] OperationResult<UploadDoctorReport>
inspect_upload_requirements(const UploadDoctorProfile& profile, const UploadDoctorFacts& facts,
                            std::span<const UploadDoctorCorrectionCandidate> correction_candidates = {},
                            const UploadDoctorOutputVerifier& output_verifier = {},
                            const UploadDoctorOptions& options = {},
                            std::stop_token cancellation = {});

// Inspects a caller-selected file extension and bounded local bytes without writing or retaining
// them. PDF structure, page boxes, Info/XMP presence, signature structure, encryption, and font
// resource evidence use the existing qpdf and PDF font-auditor paths. Digital-signature counts
// describe signed fields and ByteRange structure only; cryptographic validity and trust are never
// evaluated. ZIP magic is reported using the existing office_zip category but package contents are
// not validated. Metadata sensitivity is based only on known property names, never field values.
// Cancellation is checked before and between parser calls; an active qpdf parse is not interruptible.
[[nodiscard]] OperationResult<UploadDoctorFacts>
inspect_upload_file(std::span<const std::byte> file_bytes, std::string_view selected_extension,
                    const UploadDoctorInspectionOptions& options = {},
                    std::stop_token cancellation = {});

// Proposes byte-for-byte copies under profile-allowed extensions only when the explicitly
// selected file's detected signature is accepted and its current extension is unacceptable or
// conflicts with its signature. Every candidate is independently re-inspected using its proposed
// extension, checked against the complete profile, and hashed from the exact bytes. Only
// extension/signature pairs understood by the bounded local inspector are offered. The planner
// never writes or retains the bytes and refuses to truncate an ambiguous choice set.
[[nodiscard]] OperationResult<UploadDoctorExtensionCopyPlan>
plan_upload_extension_copies(const UploadDoctorProfile& profile,
                             std::span<const std::byte> source_bytes,
                             std::string_view selected_extension,
                             const UploadDoctorInspectionOptions& inspection_options = {},
                             const UploadDoctorOptions& options = {},
                             std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(UploadObservationState state) noexcept;
[[nodiscard]] std::string_view to_string(UploadFileSignature signature) noexcept;
[[nodiscard]] std::string_view to_string(UploadDoctorFactKind fact) noexcept;
[[nodiscard]] std::string_view to_string(UploadDoctorIssueKind issue) noexcept;
[[nodiscard]] std::string_view to_string(UploadDoctorIssueSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(UploadCorrectionAction action) noexcept;

} // namespace nudglet::diagnostics
