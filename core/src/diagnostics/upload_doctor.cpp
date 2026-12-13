// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/upload_doctor.h"
#include "nudglet/diagnostics/pdf_font_glyph_auditor.h"
#include "nudglet/diagnostics/pdf_submission_preflight.h"

#include <openssl/evp.h>
#include <qpdf/QPDF.hh>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::array<UploadDoctorFactKind, 14U> kFactKinds{{
    UploadDoctorFactKind::extension,
    UploadDoctorFactKind::signature,
    UploadDoctorFactKind::file_size,
    UploadDoctorFactKind::page_count,
    UploadDoctorFactKind::page_dimensions,
    UploadDoctorFactKind::pdf_version,
    UploadDoctorFactKind::encryption,
    UploadDoctorFactKind::unembedded_fonts,
    UploadDoctorFactKind::unmapped_fonts,
    UploadDoctorFactKind::digital_signatures,
    UploadDoctorFactKind::invalid_digital_signatures,
    UploadDoctorFactKind::metadata_fields,
    UploadDoctorFactKind::sensitive_metadata_fields,
    UploadDoctorFactKind::structural_validity,
}};

constexpr std::size_t kCancellationInterval = 256U;
constexpr std::uint32_t kMaximumCountFact = 1'000'000U;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "Upload Doctor analysis was cancelled."};
}

[[nodiscard]] bool valid_state(UploadObservationState state) noexcept {
    return state == UploadObservationState::observed || state == UploadObservationState::partial ||
           state == UploadObservationState::unavailable || state == UploadObservationState::failed;
}

template <typename T>
[[nodiscard]] bool observation_shape_is_valid(const UploadObservation<T>& observation) noexcept {
    if (!valid_state(observation.state)) {
        return false;
    }
    const bool carries_value = observation.state == UploadObservationState::observed ||
                               observation.state == UploadObservationState::partial;
    return carries_value == observation.value.has_value();
}

[[nodiscard]] bool valid_signature(UploadFileSignature value) noexcept {
    switch (value) {
    case UploadFileSignature::pdf:
    case UploadFileSignature::jpeg:
    case UploadFileSignature::png:
    case UploadFileSignature::tiff:
    case UploadFileSignature::office_zip:
    case UploadFileSignature::plain_text:
    case UploadFileSignature::unknown:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_structural_validity(UploadStructuralValidity value) noexcept {
    return value == UploadStructuralValidity::valid || value == UploadStructuralValidity::invalid ||
           value == UploadStructuralValidity::incomplete;
}

[[nodiscard]] bool valid_encryption_policy(UploadEncryptionPolicy value) noexcept {
    return value == UploadEncryptionPolicy::unrestricted ||
           value == UploadEncryptionPolicy::require_unencrypted ||
           value == UploadEncryptionPolicy::require_encrypted;
}

[[nodiscard]] bool valid_correction_action(UploadCorrectionAction value) noexcept {
    switch (value) {
    case UploadCorrectionAction::change_extension:
    case UploadCorrectionAction::reduce_file_size:
    case UploadCorrectionAction::convert_pdf_version:
    case UploadCorrectionAction::remove_encryption:
    case UploadCorrectionAction::embed_fonts:
    case UploadCorrectionAction::add_font_mappings:
    case UploadCorrectionAction::adjust_page_dimensions:
    case UploadCorrectionAction::add_or_repair_signature:
    case UploadCorrectionAction::remove_metadata:
    case UploadCorrectionAction::repair_structure:
    case UploadCorrectionAction::other:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_safe_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > kUploadDoctorMaximumIdBytes) {
        return false;
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || character == '_' || character == '-' || character == '.')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte);
}

[[nodiscard]] bool normalize_extension(std::string_view value, std::string& result) {
    if (value.size() > 17U) {
        return false;
    }
    if (!value.empty() && value.front() == '.') {
        value.remove_prefix(1U);
    }
    if (value.empty() || value.size() > 16U) {
        return false;
    }
    result.clear();
    result.reserve(value.size());
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9'))) {
            return false;
        }
        result.push_back(ascii_lower(character));
    }
    return true;
}

[[nodiscard]] bool valid_pdf_version(std::string_view value) noexcept {
    return value == "1.0" || value == "1.1" || value == "1.2" || value == "1.3" ||
           value == "1.4" || value == "1.5" || value == "1.6" || value == "1.7" || value == "2.0";
}

[[nodiscard]] bool valid_facts(const UploadDoctorFacts& facts, std::stop_token cancellation = {}) {
    if (!observation_shape_is_valid(facts.extension) || !observation_shape_is_valid(facts.signature) ||
        !observation_shape_is_valid(facts.file_size_bytes) || !observation_shape_is_valid(facts.page_count) ||
        !observation_shape_is_valid(facts.page_dimensions) || !observation_shape_is_valid(facts.pdf_version) ||
        !observation_shape_is_valid(facts.encrypted) ||
        !observation_shape_is_valid(facts.unembedded_font_count) ||
        !observation_shape_is_valid(facts.unmapped_font_count) ||
        !observation_shape_is_valid(facts.digital_signature_count) ||
        !observation_shape_is_valid(facts.invalid_digital_signature_count) ||
        !observation_shape_is_valid(facts.metadata_field_count) ||
        !observation_shape_is_valid(facts.sensitive_metadata_field_count) ||
        !observation_shape_is_valid(facts.structural_validity)) {
        return false;
    }

    if (facts.extension.value) {
        std::string normalized;
        if (!normalize_extension(*facts.extension.value, normalized)) {
            return false;
        }
    }
    if (facts.signature.value && !valid_signature(*facts.signature.value)) {
        return false;
    }
    if (facts.file_size_bytes.value && *facts.file_size_bytes.value > kUploadDoctorMaximumFileSizeBytes) {
        return false;
    }
    if (facts.page_count.value && *facts.page_count.value > kUploadDoctorMaximumPages) {
        return false;
    }
    if (facts.page_dimensions.value) {
        if (facts.page_dimensions.value->size() > kUploadDoctorMaximumPageDimensions) {
            return false;
        }
        for (std::size_t index = 0U; index < facts.page_dimensions.value->size(); ++index) {
            if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
                return false;
            }
            const auto& dimensions = (*facts.page_dimensions.value)[index];
            if (!std::isfinite(dimensions.width_points) || !std::isfinite(dimensions.height_points) ||
                dimensions.width_points <= 0.0 || dimensions.height_points <= 0.0 ||
                dimensions.width_points > kUploadDoctorMaximumPageDimensionPoints ||
                dimensions.height_points > kUploadDoctorMaximumPageDimensionPoints) {
                return false;
            }
        }
        if (facts.page_count.state == UploadObservationState::observed && facts.page_count.value &&
            facts.page_dimensions.state == UploadObservationState::observed &&
            facts.page_dimensions.value->size() != *facts.page_count.value) {
            return false;
        }
        if (facts.page_count.state == UploadObservationState::observed && facts.page_count.value &&
            facts.page_dimensions.value->size() > *facts.page_count.value) {
            return false;
        }
    }
    if (facts.pdf_version.value && !valid_pdf_version(*facts.pdf_version.value)) {
        return false;
    }

    const auto count_is_bounded = [](const auto& observation) {
        return !observation.value || *observation.value <= kMaximumCountFact;
    };
    if (!count_is_bounded(facts.unembedded_font_count) || !count_is_bounded(facts.unmapped_font_count) ||
        !count_is_bounded(facts.digital_signature_count) ||
        !count_is_bounded(facts.invalid_digital_signature_count) ||
        !count_is_bounded(facts.metadata_field_count) ||
        !count_is_bounded(facts.sensitive_metadata_field_count)) {
        return false;
    }
    if (facts.invalid_digital_signature_count.state == UploadObservationState::observed &&
        facts.digital_signature_count.state == UploadObservationState::observed &&
        facts.invalid_digital_signature_count.value && facts.digital_signature_count.value &&
        *facts.invalid_digital_signature_count.value > *facts.digital_signature_count.value) {
        return false;
    }
    if (facts.sensitive_metadata_field_count.state == UploadObservationState::observed &&
        facts.metadata_field_count.state == UploadObservationState::observed &&
        facts.sensitive_metadata_field_count.value && facts.metadata_field_count.value &&
        *facts.sensitive_metadata_field_count.value > *facts.metadata_field_count.value) {
        return false;
    }
    return !facts.structural_validity.value || valid_structural_validity(*facts.structural_validity.value);
}

[[nodiscard]] bool valid_profile(const UploadDoctorProfile& profile) {
    if (!valid_safe_id(profile.profile_id) || !valid_encryption_policy(profile.encryption_policy)) {
        return false;
    }
    const std::size_t total_entries = profile.allowed_extensions.size() + profile.allowed_signatures.size() +
                                      profile.allowed_pdf_versions.size();
    if (total_entries > kUploadDoctorMaximumProfileEntries) {
        return false;
    }
    if (profile.minimum_file_size_bytes &&
        *profile.minimum_file_size_bytes > kUploadDoctorMaximumFileSizeBytes) {
        return false;
    }
    if (profile.maximum_file_size_bytes &&
        *profile.maximum_file_size_bytes > kUploadDoctorMaximumFileSizeBytes) {
        return false;
    }
    if (profile.minimum_file_size_bytes && profile.maximum_file_size_bytes &&
        *profile.minimum_file_size_bytes > *profile.maximum_file_size_bytes) {
        return false;
    }
    if (profile.minimum_page_count && *profile.minimum_page_count > kUploadDoctorMaximumPages) {
        return false;
    }
    if (profile.maximum_page_count && *profile.maximum_page_count > kUploadDoctorMaximumPages) {
        return false;
    }
    if (profile.minimum_page_count && profile.maximum_page_count &&
        *profile.minimum_page_count > *profile.maximum_page_count) {
        return false;
    }
    if (profile.page_dimension_bounds) {
        const auto& bounds = *profile.page_dimension_bounds;
        if (!std::isfinite(bounds.minimum_width_points) || !std::isfinite(bounds.maximum_width_points) ||
            !std::isfinite(bounds.minimum_height_points) || !std::isfinite(bounds.maximum_height_points) ||
            bounds.minimum_width_points <= 0.0 || bounds.minimum_height_points <= 0.0 ||
            bounds.maximum_width_points > kUploadDoctorMaximumPageDimensionPoints ||
            bounds.maximum_height_points > kUploadDoctorMaximumPageDimensionPoints ||
            bounds.minimum_width_points > bounds.maximum_width_points ||
            bounds.minimum_height_points > bounds.maximum_height_points) {
            return false;
        }
    }
    if (profile.maximum_unembedded_fonts && *profile.maximum_unembedded_fonts > kMaximumCountFact) {
        return false;
    }
    if (profile.maximum_unmapped_fonts && *profile.maximum_unmapped_fonts > kMaximumCountFact) {
        return false;
    }
    if (profile.minimum_digital_signatures && *profile.minimum_digital_signatures > kMaximumCountFact) {
        return false;
    }
    if (profile.maximum_metadata_fields && *profile.maximum_metadata_fields > kMaximumCountFact) {
        return false;
    }
    if (profile.maximum_sensitive_metadata_fields &&
        *profile.maximum_sensitive_metadata_fields > kMaximumCountFact) {
        return false;
    }

    std::vector<std::string> normalized_extensions;
    normalized_extensions.reserve(profile.allowed_extensions.size());
    for (const auto& extension : profile.allowed_extensions) {
        std::string normalized;
        if (!normalize_extension(extension, normalized) ||
            std::find(normalized_extensions.begin(), normalized_extensions.end(), normalized) !=
                normalized_extensions.end()) {
            return false;
        }
        normalized_extensions.push_back(std::move(normalized));
    }
    std::vector<UploadFileSignature> signatures;
    signatures.reserve(profile.allowed_signatures.size());
    for (const auto signature : profile.allowed_signatures) {
        if (!valid_signature(signature) || signature == UploadFileSignature::unknown ||
            std::find(signatures.begin(), signatures.end(), signature) != signatures.end()) {
            return false;
        }
        signatures.push_back(signature);
    }
    std::vector<std::string> versions;
    versions.reserve(profile.allowed_pdf_versions.size());
    for (const auto& version : profile.allowed_pdf_versions) {
        if (!valid_pdf_version(version) || std::find(versions.begin(), versions.end(), version) != versions.end()) {
            return false;
        }
        versions.push_back(version);
    }
    return true;
}

[[nodiscard]] bool valid_options(const UploadDoctorOptions& options) noexcept {
    return options.maximum_proposals <= kUploadDoctorMaximumProposals &&
           options.maximum_proposal_bytes > 0U &&
           options.maximum_proposal_bytes <= kUploadDoctorMaximumProposalBytes &&
           options.maximum_evidence_bytes > 0U &&
           options.maximum_evidence_bytes <= kUploadDoctorMaximumEvidenceBytes &&
           options.maximum_issues > 0U && options.maximum_issues <= kUploadDoctorMaximumIssues;
}

[[nodiscard]] std::size_t safe_size_add(std::size_t left, std::size_t right) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        return std::numeric_limits<std::size_t>::max();
    }
    return left + right;
}

[[nodiscard]] std::size_t estimate_facts_bytes(const UploadDoctorFacts& facts) noexcept {
    std::size_t result = sizeof(UploadDoctorFacts);
    if (facts.extension.value) {
        result = safe_size_add(result, facts.extension.value->size());
    }
    if (facts.pdf_version.value) {
        result = safe_size_add(result, facts.pdf_version.value->size());
    }
    if (facts.page_dimensions.value) {
        result = safe_size_add(result, facts.page_dimensions.value->size() * sizeof(UploadPageDimensions));
    }
    return result;
}

[[nodiscard]] std::size_t estimate_profile_bytes(const UploadDoctorProfile& profile) noexcept {
    std::size_t result = sizeof(UploadDoctorProfile) + profile.profile_id.size();
    for (const auto& extension : profile.allowed_extensions) {
        result = safe_size_add(result, extension.size());
    }
    for (const auto& version : profile.allowed_pdf_versions) {
        result = safe_size_add(result, version.size());
    }
    return result;
}

[[nodiscard]] std::optional<UploadFileSignature> expected_signature(std::string_view extension) noexcept {
    if (extension == "pdf") {
        return UploadFileSignature::pdf;
    }
    if (extension == "jpg" || extension == "jpeg") {
        return UploadFileSignature::jpeg;
    }
    if (extension == "png") {
        return UploadFileSignature::png;
    }
    if (extension == "tif" || extension == "tiff") {
        return UploadFileSignature::tiff;
    }
    if (extension == "docx" || extension == "docm" || extension == "dotx" || extension == "xlsx" ||
        extension == "xlsm" || extension == "xltx" || extension == "pptx" || extension == "pptm" ||
        extension == "potx" || extension == "odt" || extension == "ods" || extension == "odp") {
        return UploadFileSignature::office_zip;
    }
    if (extension == "txt" || extension == "csv" || extension == "md" || extension == "log") {
        return UploadFileSignature::plain_text;
    }
    return std::nullopt;
}

[[nodiscard]] std::string sha256_hex(std::span<const std::byte> bytes) {
    std::array<unsigned char, 32U> digest{};
    unsigned int digest_bytes{};
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_bytes, EVP_sha256(), nullptr) != 1 ||
        digest_bytes != digest.size()) {
        return {};
    }
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2U);
    for (const auto byte : digest) {
        result.push_back(digits[(byte >> 4U) & 0x0FU]);
        result.push_back(digits[byte & 0x0FU]);
    }
    return result;
}

[[nodiscard]] std::size_t fact_index(UploadDoctorFactKind fact) noexcept {
    const auto found = std::find(kFactKinds.begin(), kFactKinds.end(), fact);
    return found == kFactKinds.end() ? kFactKinds.size() : static_cast<std::size_t>(found - kFactKinds.begin());
}

struct Evaluation {
    bool checks_complete{true};
    bool compliant{true};
    bool issues_truncated{};
    std::vector<UploadDoctorIssue> issues;
};

void append_issue(Evaluation& evaluation, const UploadDoctorOptions& options, UploadDoctorIssueKind kind,
                  UploadDoctorIssueSeverity severity, UploadDoctorFactKind fact, std::string explanation,
                  std::string recommendation, std::optional<std::size_t> page_index = std::nullopt,
                  std::size_t occurrences = 1U) {
    if (evaluation.issues.size() >= options.maximum_issues) {
        evaluation.issues_truncated = true;
        evaluation.compliant = false;
        return;
    }
    evaluation.issues.push_back({kind, severity, fact, page_index, occurrences, std::move(explanation),
                                 std::move(recommendation)});
    if (severity == UploadDoctorIssueSeverity::error) {
        evaluation.compliant = false;
    }
}

[[nodiscard]] std::string state_explanation(UploadObservationState state, std::string_view fact_name) {
    switch (state) {
    case UploadObservationState::observed:
        return std::string(fact_name) + " is reported, but does not provide complete evidence for this check.";
    case UploadObservationState::partial:
        return std::string(fact_name) + " is only partially available, so the profile requirement cannot be fully checked.";
    case UploadObservationState::unavailable:
        return std::string(fact_name) + " was not available from the caller's inspection.";
    case UploadObservationState::failed:
        return std::string(fact_name) + " could not be read because the caller's inspection failed.";
    }
    return std::string(fact_name) + " has an unknown observation state.";
}

void add_unavailable_issue(Evaluation& evaluation, const UploadDoctorOptions& options,
                           UploadDoctorFactKind fact, UploadObservationState state,
                           std::string_view fact_name, std::string recommendation) {
    evaluation.checks_complete = false;
    append_issue(evaluation, options, UploadDoctorIssueKind::required_fact_unavailable,
                 UploadDoctorIssueSeverity::warning, fact, state_explanation(state, fact_name),
                 std::move(recommendation));
}

void add_numeric_constraint_issue(Evaluation& evaluation, const UploadDoctorOptions& options,
                                  UploadDoctorIssueKind kind, UploadDoctorFactKind fact,
                                  std::string explanation, std::string recommendation) {
    append_issue(evaluation, options, kind, UploadDoctorIssueSeverity::error, fact,
                 std::move(explanation), std::move(recommendation));
}

[[nodiscard]] Evaluation evaluate_profile(const UploadDoctorProfile& profile, const UploadDoctorFacts& facts,
                                          const UploadDoctorOptions& options, std::stop_token cancellation) {
    Evaluation evaluation;
    evaluation.issues.reserve(std::min<std::size_t>(options.maximum_issues, 32U));
    std::array<bool, 14U> missing_reported{};
    const auto require_observed = [&](UploadDoctorFactKind kind, UploadObservationState state,
                                      std::string_view label, std::string recommendation) {
        const std::size_t index = fact_index(kind);
        if (index >= missing_reported.size()) {
            return false;
        }
        if (state != UploadObservationState::observed) {
            if (!missing_reported[index]) {
                missing_reported[index] = true;
                add_unavailable_issue(evaluation, options, kind, state, label, std::move(recommendation));
            }
            return false;
        }
        return true;
    };

    if (!profile.allowed_extensions.empty()) {
        if (require_observed(UploadDoctorFactKind::extension, facts.extension.state, "file extension",
                             "Inspect the filename extension locally, then compare it with the portal's accepted formats.")) {
            std::string extension;
            (void)normalize_extension(*facts.extension.value, extension);
            bool allowed = false;
            for (const auto& item : profile.allowed_extensions) {
                std::string normalized;
                (void)normalize_extension(item, normalized);
                allowed = allowed || extension == normalized;
            }
            if (!allowed) {
                add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::extension_not_allowed,
                                              UploadDoctorFactKind::extension,
                                              "Observed extension ." + extension + " is not accepted by profile " +
                                                  profile.profile_id + ".",
                                              "Use a format the receiving portal accepts. Rename only when the file's actual format is already correct; otherwise convert a working copy.");
            }
        }
    }
    if (!profile.allowed_signatures.empty()) {
        if (require_observed(UploadDoctorFactKind::signature, facts.signature.state, "file signature",
                             "Run a trusted local signature check on the file bytes; do not rely on the extension alone.")) {
            if (*facts.signature.value == UploadFileSignature::unknown) {
                evaluation.checks_complete = false;
                append_issue(evaluation, options, UploadDoctorIssueKind::unknown_file_signature,
                             UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::signature,
                             "The file signature is unknown, so it cannot be matched to the profile's accepted formats.",
                             "Use a format-aware local inspector to identify the file type before converting or renaming it.");
            } else if (std::find(profile.allowed_signatures.begin(), profile.allowed_signatures.end(),
                                 *facts.signature.value) == profile.allowed_signatures.end()) {
                add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::signature_not_allowed,
                                              UploadDoctorFactKind::signature,
                                              "Observed signature " + std::string(to_string(*facts.signature.value)) +
                                                  " is not accepted by profile " + profile.profile_id + ".",
                                              "Convert a working copy to a format accepted by the receiving portal. Changing only the file extension will not change its contents.");
            }
        }
    } else if (facts.signature.state == UploadObservationState::observed && facts.signature.value &&
               *facts.signature.value == UploadFileSignature::unknown) {
        append_issue(evaluation, options, UploadDoctorIssueKind::unknown_file_signature,
                     UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::signature,
                     "The caller could not identify the file signature.",
                     "Use a format-aware local inspector to identify the file type before converting or renaming it.");
    }

    if (facts.extension.state == UploadObservationState::observed && facts.signature.state == UploadObservationState::observed &&
        facts.extension.value && facts.signature.value) {
        std::string extension;
        (void)normalize_extension(*facts.extension.value, extension);
        const auto expected = expected_signature(extension);
        if (expected && *facts.signature.value != UploadFileSignature::unknown && *expected != *facts.signature.value) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::extension_signature_mismatch,
                                          UploadDoctorFactKind::signature,
                                          "Extension ." + extension + " normally identifies " +
                                              std::string(to_string(*expected)) + " data, but the observed signature is " +
                                              std::string(to_string(*facts.signature.value)) + ".",
                                          "Do not rename or alter the source. A new byte-for-byte copy with an independently checked, profile-allowed extension may be offered only when its detected signature and every configured profile check pass.");
        }
    }

    const bool needs_size = profile.minimum_file_size_bytes || profile.maximum_file_size_bytes;
    if (needs_size && require_observed(UploadDoctorFactKind::file_size, facts.file_size_bytes.state, "file size",
                                       "Measure the exact local file size in bytes before applying the upload profile.")) {
        const auto value = *facts.file_size_bytes.value;
        if (profile.minimum_file_size_bytes && value < *profile.minimum_file_size_bytes) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::file_size_below_minimum,
                                          UploadDoctorFactKind::file_size,
                                          "Observed size " + std::to_string(value) + " bytes is below the profile minimum of " +
                                              std::to_string(*profile.minimum_file_size_bytes) + " bytes.",
                                          "Check whether the portal requires a minimum payload size; add content only if that requirement is intentional.");
        }
        if (profile.maximum_file_size_bytes && value > *profile.maximum_file_size_bytes) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::file_size_above_maximum,
                                          UploadDoctorFactKind::file_size,
                                          "Observed size " + std::to_string(value) + " bytes exceeds the profile maximum of " +
                                              std::to_string(*profile.maximum_file_size_bytes) + " bytes.",
                                          "Reduce the size of a working copy with a format-aware export or compression setting, then recheck its exact size.");
        }
    }

    const bool needs_pages = profile.minimum_page_count || profile.maximum_page_count;
    if (needs_pages && require_observed(UploadDoctorFactKind::page_count, facts.page_count.state, "page count",
                                        "Inspect the document with a format-aware local parser and report the complete page count.")) {
        const auto value = *facts.page_count.value;
        if (profile.minimum_page_count && value < *profile.minimum_page_count) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::page_count_below_minimum,
                                          UploadDoctorFactKind::page_count,
                                          "Observed page count " + std::to_string(value) + " is below the profile minimum of " +
                                              std::to_string(*profile.minimum_page_count) + ".",
                                          "Check whether the portal requires additional pages and export a complete document copy if needed.");
        }
        if (profile.maximum_page_count && value > *profile.maximum_page_count) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::page_count_above_maximum,
                                          UploadDoctorFactKind::page_count,
                                          "Observed page count " + std::to_string(value) + " exceeds the profile maximum of " +
                                              std::to_string(*profile.maximum_page_count) + ".",
                                          "Split or shorten a working copy only if the portal accepts separate documents; otherwise ask the recipient how to submit the full content.");
        }
    }

    if (profile.page_dimension_bounds) {
        const bool complete_dimensions = require_observed(
            UploadDoctorFactKind::page_dimensions, facts.page_dimensions.state, "page dimensions",
            "Inspect every page and report dimensions in points; partial page coverage cannot establish profile compliance.");
        if (facts.page_dimensions.value) {
            const auto& bounds = *profile.page_dimension_bounds;
            std::size_t violating = 0U;
            std::optional<std::size_t> first_page;
            for (std::size_t index = 0U; index < facts.page_dimensions.value->size(); ++index) {
                if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
                    return evaluation;
                }
                const auto& dimensions = (*facts.page_dimensions.value)[index];
                if (dimensions.width_points < bounds.minimum_width_points ||
                    dimensions.width_points > bounds.maximum_width_points ||
                    dimensions.height_points < bounds.minimum_height_points ||
                    dimensions.height_points > bounds.maximum_height_points) {
                    if (!first_page) {
                        first_page = index;
                    }
                    ++violating;
                }
            }
            if (violating > 0U) {
                append_issue(evaluation, options, UploadDoctorIssueKind::page_dimensions_out_of_range,
                             UploadDoctorIssueSeverity::error, UploadDoctorFactKind::page_dimensions,
                             std::to_string(violating) + " observed page(s) fall outside the profile's page-dimension bounds.",
                             "Set an allowed page size in a format-aware document editor, then inspect every exported page again.",
                             first_page, violating);
            }
        }
        (void)complete_dimensions;
    }

    if (!profile.allowed_pdf_versions.empty() &&
        require_observed(UploadDoctorFactKind::pdf_version, facts.pdf_version.state, "PDF version",
                         "Read the PDF version with a trusted local PDF parser; do not infer it from the file extension.")) {
        if (std::find(profile.allowed_pdf_versions.begin(), profile.allowed_pdf_versions.end(),
                      *facts.pdf_version.value) == profile.allowed_pdf_versions.end()) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::pdf_version_not_allowed,
                                          UploadDoctorFactKind::pdf_version,
                                          "Observed PDF version " + *facts.pdf_version.value + " is not accepted by profile " +
                                              profile.profile_id + ".",
                                          "Export a working copy using a PDF version accepted by the recipient, then recheck its structure and signatures.");
        }
    }

    if (profile.encryption_policy != UploadEncryptionPolicy::unrestricted &&
        require_observed(UploadDoctorFactKind::encryption, facts.encrypted.state, "encryption status",
                         "Inspect encryption status locally with a format-aware parser.")) {
        const bool required = profile.encryption_policy == UploadEncryptionPolicy::require_encrypted;
        if (*facts.encrypted.value != required) {
            append_issue(evaluation, options, UploadDoctorIssueKind::encryption_policy_mismatch,
                         UploadDoctorIssueSeverity::error, UploadDoctorFactKind::encryption,
                         std::string("Observed file is ") + (*facts.encrypted.value ? "encrypted" : "not encrypted") +
                             ", but the profile requires it to be " + (required ? "encrypted." : "unencrypted."),
                         required ? "Apply encryption using a method accepted by the recipient and verify that the intended recipient can open the result."
                                  : "Create an unencrypted working copy only when the recipient's handling rules allow it.");
        }
    }

    const auto check_max_count = [&](std::optional<std::uint32_t> limit, const UploadObservation<std::uint32_t>& value,
                                     UploadDoctorFactKind fact, std::string_view label,
                                     UploadDoctorIssueKind issue, std::string recommendation) {
        if (!limit) {
            return;
        }
        if (require_observed(fact, value.state, label, "Inspect this property with a trusted local parser.")) {
            if (*value.value > *limit) {
                add_numeric_constraint_issue(evaluation, options, issue, fact,
                                             "Observed " + std::string(label) + " count " + std::to_string(*value.value) +
                                                 " exceeds the profile maximum of " + std::to_string(*limit) + ".",
                                             std::move(recommendation));
            }
        }
    };
    check_max_count(profile.maximum_unembedded_fonts, facts.unembedded_font_count,
                    UploadDoctorFactKind::unembedded_fonts, "unembedded font", UploadDoctorIssueKind::too_many_unembedded_fonts,
                    "Embed permitted fonts in a working copy, then verify the exported document with a format-aware parser.");
    check_max_count(profile.maximum_unmapped_fonts, facts.unmapped_font_count,
                    UploadDoctorFactKind::unmapped_fonts, "unmapped font", UploadDoctorIssueKind::too_many_unmapped_fonts,
                    "Add or repair font mappings using a document editor, then verify text rendering on every affected page.");

    if (profile.minimum_digital_signatures &&
        require_observed(UploadDoctorFactKind::digital_signatures, facts.digital_signature_count.state,
                         "digital-signature count", "Inspect signatures locally with a signature-aware document parser.")) {
        if (*facts.digital_signature_count.value < *profile.minimum_digital_signatures) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::too_few_digital_signatures,
                                          UploadDoctorFactKind::digital_signatures,
                                          "Observed digital-signature count " + std::to_string(*facts.digital_signature_count.value) +
                                              " is below the profile minimum of " +
                                              std::to_string(*profile.minimum_digital_signatures) + ".",
                                          "Obtain the required signature through an authorized signing workflow; modifying a signed file can invalidate existing signatures.");
        }
    }
    if (profile.require_all_signatures_valid) {
        if (require_observed(UploadDoctorFactKind::digital_signatures, facts.digital_signature_count.state,
                             "digital-signature count", "Inspect all signatures with a signature-aware local validator.") &&
            require_observed(UploadDoctorFactKind::invalid_digital_signatures,
                             facts.invalid_digital_signature_count.state, "signature validation results",
                             "Validate every digital signature with a trusted local signature validator.")) {
            if (*facts.invalid_digital_signature_count.value != 0U) {
                add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::invalid_digital_signatures,
                                              UploadDoctorFactKind::invalid_digital_signatures,
                                              "The caller reports " + std::to_string(*facts.invalid_digital_signature_count.value) +
                                                  " invalid digital signature(s).",
                                              "Ask the signer or recipient to resolve the signature validation failure. Do not edit a signed file to conceal the result.");
            }
        }
    } else if (facts.invalid_digital_signature_count.state == UploadObservationState::observed &&
               facts.invalid_digital_signature_count.value && *facts.invalid_digital_signature_count.value != 0U) {
        append_issue(evaluation, options, UploadDoctorIssueKind::invalid_digital_signatures,
                     UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::invalid_digital_signatures,
                     "The caller reports " + std::to_string(*facts.invalid_digital_signature_count.value) +
                         " invalid digital signature(s).",
                     "Ask the signer or recipient to resolve the signature validation failure. Do not edit a signed file to conceal the result.");
    }

    check_max_count(profile.maximum_metadata_fields, facts.metadata_field_count,
                    UploadDoctorFactKind::metadata_fields, "metadata field", UploadDoctorIssueKind::too_many_metadata_fields,
                    "Review metadata fields locally and remove only fields the recipient does not require.");
    if (profile.maximum_sensitive_metadata_fields &&
        require_observed(UploadDoctorFactKind::sensitive_metadata_fields,
                         facts.sensitive_metadata_field_count.state, "sensitive metadata",
                         "Inspect metadata locally and report the count of privacy-sensitive fields.")) {
        if (*facts.sensitive_metadata_field_count.value > *profile.maximum_sensitive_metadata_fields) {
            add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::sensitive_metadata_present,
                                          UploadDoctorFactKind::sensitive_metadata_fields,
                                          "Observed sensitive-metadata count " +
                                              std::to_string(*facts.sensitive_metadata_field_count.value) +
                                              " exceeds the profile maximum of " +
                                              std::to_string(*profile.maximum_sensitive_metadata_fields) + ".",
                                          "Review sensitive metadata locally and remove only fields the recipient does not require; verify the saved copy afterward.");
        }
    } else if (!profile.maximum_sensitive_metadata_fields &&
               facts.sensitive_metadata_field_count.state == UploadObservationState::observed &&
               facts.sensitive_metadata_field_count.value && *facts.sensitive_metadata_field_count.value != 0U) {
        append_issue(evaluation, options, UploadDoctorIssueKind::sensitive_metadata_present,
                     UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::sensitive_metadata_fields,
                     "The caller reports " + std::to_string(*facts.sensitive_metadata_field_count.value) +
                         " privacy-sensitive metadata field(s).",
                     "Review sensitive metadata locally and remove only fields the recipient does not require.");
    }

    if (profile.require_structurally_valid) {
        if (require_observed(UploadDoctorFactKind::structural_validity, facts.structural_validity.state,
                             "structural-validity result", "Validate document structure with a format-aware local parser.")) {
            if (*facts.structural_validity.value == UploadStructuralValidity::invalid) {
                add_numeric_constraint_issue(evaluation, options, UploadDoctorIssueKind::invalid_document_structure,
                                              UploadDoctorFactKind::structural_validity,
                                              "The caller's structural inspection reports that the document is invalid.",
                                              "Repair or re-export a working copy with a format-aware tool, then run structural validation again.");
            } else if (*facts.structural_validity.value == UploadStructuralValidity::incomplete) {
                evaluation.checks_complete = false;
                append_issue(evaluation, options, UploadDoctorIssueKind::incomplete_document_structure,
                             UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::structural_validity,
                             "Structural inspection was incomplete, so document validity cannot be established.",
                             "Complete the format-aware structural inspection before relying on this profile result.");
            }
        }
    } else if (facts.structural_validity.state == UploadObservationState::observed && facts.structural_validity.value) {
        if (*facts.structural_validity.value == UploadStructuralValidity::invalid) {
            append_issue(evaluation, options, UploadDoctorIssueKind::invalid_document_structure,
                         UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::structural_validity,
                         "The caller's structural inspection reports that the document is invalid.",
                         "Repair or re-export a working copy with a format-aware tool, then run structural validation again.");
        } else if (*facts.structural_validity.value == UploadStructuralValidity::incomplete) {
            append_issue(evaluation, options, UploadDoctorIssueKind::incomplete_document_structure,
                         UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::structural_validity,
                         "Structural inspection was incomplete, so document validity cannot be established.",
                         "Complete the format-aware structural inspection before relying on this report.");
        }
    }

    if (cancellation.stop_requested()) {
        evaluation.checks_complete = false;
        evaluation.compliant = false;
    }
    return evaluation;
}

[[nodiscard]] bool valid_sha256(std::string_view digest) noexcept {
    if (digest.size() != 64U) {
        return false;
    }
    for (const char character : digest) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f') ||
              (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<UploadDoctorAvailability> availability_for(const UploadDoctorFacts& facts) {
    return {
        {UploadDoctorFactKind::extension, facts.extension.state},
        {UploadDoctorFactKind::signature, facts.signature.state},
        {UploadDoctorFactKind::file_size, facts.file_size_bytes.state},
        {UploadDoctorFactKind::page_count, facts.page_count.state},
        {UploadDoctorFactKind::page_dimensions, facts.page_dimensions.state},
        {UploadDoctorFactKind::pdf_version, facts.pdf_version.state},
        {UploadDoctorFactKind::encryption, facts.encrypted.state},
        {UploadDoctorFactKind::unembedded_fonts, facts.unembedded_font_count.state},
        {UploadDoctorFactKind::unmapped_fonts, facts.unmapped_font_count.state},
        {UploadDoctorFactKind::digital_signatures, facts.digital_signature_count.state},
        {UploadDoctorFactKind::invalid_digital_signatures, facts.invalid_digital_signature_count.state},
        {UploadDoctorFactKind::metadata_fields, facts.metadata_field_count.state},
        {UploadDoctorFactKind::sensitive_metadata_fields, facts.sensitive_metadata_field_count.state},
        {UploadDoctorFactKind::structural_validity, facts.structural_validity.state},
    };
}

[[nodiscard]] bool duplicate_proposal_ids(std::span<const UploadDoctorCorrectionCandidate> candidates) {
    for (std::size_t index = 0U; index < candidates.size(); ++index) {
        for (std::size_t other = index + 1U; other < candidates.size(); ++other) {
            if (candidates[index].proposal_id == candidates[other].proposal_id) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool valid_inspection_options(const UploadDoctorInspectionOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kUploadDoctorMaximumInspectionBytes &&
           options.maximum_pages > 0U &&
           options.maximum_pages <= kUploadDoctorMaximumInspectionPages &&
           options.maximum_tree_nodes > 0U &&
           options.maximum_tree_nodes <= kUploadDoctorMaximumInspectionTreeNodes;
}

[[nodiscard]] unsigned char byte_at(std::span<const std::byte> bytes, std::size_t index) noexcept {
    return std::to_integer<unsigned char>(bytes[index]);
}

[[nodiscard]] bool has_bytes(std::span<const std::byte> bytes, std::span<const unsigned char> expected) noexcept {
    if (expected.size() > bytes.size()) return false;
    for (std::size_t index = 0U; index < expected.size(); ++index) {
        if (byte_at(bytes, index) != expected[index]) return false;
    }
    return true;
}

[[nodiscard]] bool is_utf8_plain_text(std::span<const std::byte> bytes) noexcept {
    std::size_t index = 0U;
    while (index < bytes.size()) {
        const auto first = byte_at(bytes, index);
        if (first <= 0x7fU) {
            if ((first < 0x20U && first != '\t' && first != '\n' && first != '\r') || first == 0x7fU) {
                return false;
            }
            ++index;
            continue;
        }
        std::size_t length = 0U;
        std::uint32_t codepoint = 0U;
        if (first >= 0xc2U && first <= 0xdfU) {
            length = 2U;
            codepoint = first & 0x1fU;
        } else if (first >= 0xe0U && first <= 0xefU) {
            length = 3U;
            codepoint = first & 0x0fU;
        } else if (first >= 0xf0U && first <= 0xf4U) {
            length = 4U;
            codepoint = first & 0x07U;
        } else {
            return false;
        }
        if (length > bytes.size() - index) return false;
        for (std::size_t continuation = 1U; continuation < length; ++continuation) {
            const auto next = byte_at(bytes, index + continuation);
            if ((next & 0xc0U) != 0x80U) return false;
            codepoint = (codepoint << 6U) | (next & 0x3fU);
        }
        if ((length == 3U && codepoint < 0x800U) || (length == 4U && codepoint < 0x10000U) ||
            (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU ||
            (codepoint >= 0x80U && codepoint <= 0x9fU)) {
            return false;
        }
        index += length;
    }
    return !bytes.empty();
}

[[nodiscard]] UploadFileSignature detect_signature(std::span<const std::byte> bytes) noexcept {
    constexpr std::array<unsigned char, 5U> pdf{{'%', 'P', 'D', 'F', '-'}};
    constexpr std::array<unsigned char, 3U> jpeg{{0xffU, 0xd8U, 0xffU}};
    constexpr std::array<unsigned char, 8U> png{{0x89U, 'P', 'N', 'G', 0x0dU, 0x0aU, 0x1aU, 0x0aU}};
    constexpr std::array<unsigned char, 4U> tiff_le{{'I', 'I', 0x2aU, 0x00U}};
    constexpr std::array<unsigned char, 4U> tiff_be{{'M', 'M', 0x00U, 0x2aU}};
    constexpr std::array<unsigned char, 8U> big_tiff_le{{'I', 'I', 0x2bU, 0x00U, 0x08U, 0x00U, 0x00U, 0x00U}};
    constexpr std::array<unsigned char, 8U> big_tiff_be{{'M', 'M', 0x00U, 0x2bU, 0x00U, 0x08U, 0x00U, 0x00U}};
    constexpr std::array<unsigned char, 4U> zip_local{{'P', 'K', 0x03U, 0x04U}};
    constexpr std::array<unsigned char, 4U> zip_empty{{'P', 'K', 0x05U, 0x06U}};
    constexpr std::array<unsigned char, 4U> zip_spanned{{'P', 'K', 0x07U, 0x08U}};
    if (has_bytes(bytes, pdf)) return UploadFileSignature::pdf;
    if (has_bytes(bytes, jpeg)) return UploadFileSignature::jpeg;
    if (has_bytes(bytes, png)) return UploadFileSignature::png;
    if (has_bytes(bytes, tiff_le) || has_bytes(bytes, tiff_be) ||
        has_bytes(bytes, big_tiff_le) || has_bytes(bytes, big_tiff_be)) {
        return UploadFileSignature::tiff;
    }
    if (has_bytes(bytes, zip_local) || has_bytes(bytes, zip_empty) || has_bytes(bytes, zip_spanned)) {
        return UploadFileSignature::office_zip;
    }
    if (is_utf8_plain_text(bytes)) return UploadFileSignature::plain_text;
    return UploadFileSignature::unknown;
}

[[nodiscard]] bool is_sensitive_metadata_name(std::string_view name) {
    constexpr std::array<std::string_view, 13U> sensitive_names{{
        "author", "creator", "lastmodifiedby", "company", "manager", "contact", "email",
        "owner", "user", "gps", "location", "subject", "title"}};
    if (!name.empty() && name.front() == '/') name.remove_prefix(1U);
    std::string normalized;
    normalized.reserve(name.size());
    for (const char character : name) normalized.push_back(ascii_lower(character));
    return std::find(sensitive_names.begin(), sensitive_names.end(), normalized) != sensitive_names.end();
}

[[nodiscard]] OperationError inspection_cancelled() {
    return {OperationErrorCode::cancelled, "Upload Doctor file inspection was cancelled."};
}

} // namespace

OperationResult<UploadDoctorReport>
inspect_upload_requirements(const UploadDoctorProfile& profile, const UploadDoctorFacts& facts,
                            std::span<const UploadDoctorCorrectionCandidate> correction_candidates,
                            const UploadDoctorOutputVerifier& output_verifier,
                            const UploadDoctorOptions& options, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (!valid_options(options)) {
        return invalid_input("Upload Doctor options exceed the supported limits or contain a zero capacity.");
    }
    if (!valid_profile(profile)) {
        return invalid_input("Upload Doctor profile is malformed or exceeds the supported profile limits.");
    }
    if (!valid_facts(facts, cancellation)) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        return invalid_input("Upload Doctor facts are malformed or exceed the supported evidence limits.");
    }
    if (correction_candidates.size() > options.maximum_proposals) {
        return invalid_input("Correction candidate count exceeds the configured limit.");
    }
    if (!correction_candidates.empty() && duplicate_proposal_ids(correction_candidates)) {
        return invalid_input("Correction proposal identifiers must be unique.");
    }
    std::size_t evidence_bytes = safe_size_add(estimate_profile_bytes(profile), estimate_facts_bytes(facts));
    if (evidence_bytes > options.maximum_evidence_bytes) {
        return invalid_input("Upload Doctor evidence exceeds the configured evidence-byte limit.");
    }
    for (const auto& candidate : correction_candidates) {
        if (!valid_safe_id(candidate.proposal_id) || !valid_safe_id(candidate.producer_id) ||
            !valid_correction_action(candidate.proposed_action) || candidate.corrected_copy_bytes.empty() ||
            candidate.corrected_copy_bytes.size() > options.maximum_proposal_bytes) {
            return invalid_input("A correction candidate has an invalid identifier, action, or byte size.");
        }
        evidence_bytes = safe_size_add(evidence_bytes, candidate.proposal_id.size());
        evidence_bytes = safe_size_add(evidence_bytes, candidate.producer_id.size());
        evidence_bytes = safe_size_add(evidence_bytes, candidate.corrected_copy_bytes.size());
        if (evidence_bytes > options.maximum_evidence_bytes) {
            return invalid_input("Correction candidate bytes exceed the configured total evidence-byte limit.");
        }
    }

    Evaluation source_evaluation = evaluate_profile(profile, facts, options, cancellation);
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    UploadDoctorReport report;
    report.profile_id = profile.profile_id;
    report.observed_facts = facts;
    report.fact_availability = availability_for(facts);
    report.issues = std::move(source_evaluation.issues);
    report.issues_truncated = source_evaluation.issues_truncated;
    report.profile_checks_complete = source_evaluation.checks_complete;
    report.profile_compliant = source_evaluation.compliant && source_evaluation.checks_complete &&
                               !source_evaluation.issues_truncated;
    report.source_data_mutated = false;
    report.verified_correction_proposals.reserve(correction_candidates.size());

    for (std::size_t index = 0U; index < correction_candidates.size(); ++index) {
        if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto& candidate = correction_candidates[index];
        if (!output_verifier) {
            ++report.unverified_correction_proposal_count;
            Evaluation rejected;
            append_issue(rejected, options, UploadDoctorIssueKind::corrected_copy_not_verified,
                         UploadDoctorIssueSeverity::warning, UploadDoctorFactKind::structural_validity,
                         "A proposed corrected copy was not included because no independent output verifier was supplied.",
                         "Run the exact corrected bytes through an independent format-aware verifier and recheck all profile requirements.");
            if (report.issues.size() < options.maximum_issues) {
                report.issues.push_back(std::move(rejected.issues.front()));
            } else {
                report.issues_truncated = true;
                report.profile_compliant = false;
            }
            continue;
        }

        std::optional<UploadDoctorVerifierEvidence> verifier_evidence;
        try {
            auto result = output_verifier(candidate.corrected_copy_bytes, cancellation);
            if (const auto* success = std::get_if<UploadDoctorVerifierEvidence>(&result)) {
                verifier_evidence = *success;
            }
        } catch (const std::exception&) {
            // A verifier is an untrusted caller-supplied boundary. Do not expose exception text.
        } catch (...) {
            // Keep diagnostics independent of arbitrary callback strings and exception payloads.
        }
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }

        bool accepted = false;
        bool profile_mismatch = false;
        if (verifier_evidence && valid_safe_id(verifier_evidence->verifier_id) &&
            verifier_evidence->independent_of_producer && verifier_evidence->verifier_id != candidate.producer_id &&
            valid_sha256(verifier_evidence->output_sha256_hex) && valid_facts(verifier_evidence->verified_facts, cancellation) &&
            verifier_evidence->verified_facts.file_size_bytes.state == UploadObservationState::observed &&
            verifier_evidence->verified_facts.file_size_bytes.value &&
            *verifier_evidence->verified_facts.file_size_bytes.value == candidate.corrected_copy_bytes.size()) {
            const std::size_t verifier_facts_size = estimate_facts_bytes(verifier_evidence->verified_facts);
            evidence_bytes = safe_size_add(evidence_bytes, verifier_facts_size);
            if (evidence_bytes <= options.maximum_evidence_bytes) {
                const Evaluation verification = evaluate_profile(profile, verifier_evidence->verified_facts,
                                                                 options, cancellation);
                if (cancellation.stop_requested()) {
                    return cancelled_error();
                }
                accepted = verification.compliant && verification.checks_complete && !verification.issues_truncated;
                profile_mismatch = !accepted;
            }
        }
        if (accepted && verifier_evidence) {
            report.verified_correction_proposals.push_back(
                {candidate.proposal_id, candidate.proposed_action, verifier_evidence->verifier_id,
                 verifier_evidence->output_sha256_hex, candidate.corrected_copy_bytes.size(), true});
        } else {
            ++report.unverified_correction_proposal_count;
            const auto issue_kind = profile_mismatch ? UploadDoctorIssueKind::corrected_copy_does_not_meet_profile
                                                     : UploadDoctorIssueKind::corrected_copy_not_verified;
            const std::string explanation = profile_mismatch
                                                ? "The independent verifier's facts do not show a complete, profile-compliant corrected copy."
                                                : "A proposed corrected copy was not included because independent verification evidence was missing, invalid, incomplete, or over the evidence limit.";
            const std::string recommendation = profile_mismatch
                                                   ? "Revise a working copy, then independently inspect the exact output bytes against every profile requirement."
                                                   : "Supply an independent verifier for the exact output bytes, including a valid SHA-256 digest, exact byte count, and complete facts required by the profile.";
            if (report.issues.size() < options.maximum_issues) {
                report.issues.push_back({issue_kind, UploadDoctorIssueSeverity::warning,
                                         UploadDoctorFactKind::structural_validity, std::nullopt, 1U,
                                         explanation, recommendation});
            } else {
                report.issues_truncated = true;
                report.profile_compliant = false;
            }
        }
    }

    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (report.issues_truncated) {
        report.profile_compliant = false;
    }
    return report;
}

OperationResult<UploadDoctorFacts>
inspect_upload_file(std::span<const std::byte> file_bytes, std::string_view selected_extension,
                    const UploadDoctorInspectionOptions& options, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return inspection_cancelled();
    if (!valid_inspection_options(options) || file_bytes.empty() ||
        file_bytes.size() > options.maximum_input_bytes ||
        file_bytes.size() > kUploadDoctorMaximumFileSizeBytes) {
        return invalid_input("Upload Doctor file bytes or inspection limits are outside supported bounds.");
    }

    UploadDoctorFacts facts;
    facts.file_size_bytes = {UploadObservationState::observed,
                             static_cast<std::uint64_t>(file_bytes.size())};
    facts.signature = {UploadObservationState::observed, detect_signature(file_bytes)};
    std::string normalized_extension;
    if (normalize_extension(selected_extension, normalized_extension)) {
        facts.extension = {UploadObservationState::observed, std::move(normalized_extension)};
    } else {
        facts.extension.state = UploadObservationState::failed;
    }
    if (*facts.signature.value != UploadFileSignature::pdf) return facts;
    if (cancellation.stop_requested()) return inspection_cancelled();

    bool encryption_was_observed = false;
    bool encrypted = false;
    try {
        QPDF encryption_probe;
        encryption_probe.setSuppressWarnings(true);
        encryption_probe.setMaxWarnings(256U);
        encryption_probe.setAttemptRecovery(true);
        encryption_probe.processMemoryFile("Nudglet Upload Doctor encryption probe",
                                           reinterpret_cast<const char*>(file_bytes.data()), file_bytes.size());
        encrypted = encryption_probe.isEncrypted();
        encryption_was_observed = true;
    } catch (const std::exception&) {
        encryption_was_observed = false;
    } catch (...) {
        encryption_was_observed = false;
    }
    if (cancellation.stop_requested()) return inspection_cancelled();
    facts.encrypted.state = encryption_was_observed ? UploadObservationState::observed
                                                    : UploadObservationState::failed;
    if (encryption_was_observed) facts.encrypted.value = encrypted;

    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "upload-doctor-local-inspection";
    PdfSubmissionPreflightOptions preflight_options;
    preflight_options.maximum_input_bytes = options.maximum_input_bytes;
    preflight_options.maximum_pages = options.maximum_pages;
    preflight_options.maximum_tree_nodes = options.maximum_tree_nodes;
    const auto preflight_result = inspect_pdf_submission(file_bytes, profile, {}, preflight_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&preflight_result)) {
        if (error->code == OperationErrorCode::cancelled || cancellation.stop_requested()) {
            return inspection_cancelled();
        }
        facts.page_count.state = UploadObservationState::failed;
        facts.page_dimensions.state = UploadObservationState::failed;
        facts.pdf_version.state = UploadObservationState::failed;
        facts.digital_signature_count.state = UploadObservationState::failed;
        facts.invalid_digital_signature_count.state = UploadObservationState::failed;
        facts.metadata_field_count.state = UploadObservationState::failed;
        facts.sensitive_metadata_field_count.state = UploadObservationState::failed;
        facts.structural_validity = {UploadObservationState::failed, std::nullopt};
        facts.unembedded_font_count.state = UploadObservationState::failed;
        facts.unmapped_font_count.state = UploadObservationState::failed;
        return facts;
    }

    const auto& preflight = std::get<PdfSubmissionPreflightReport>(preflight_result);
    if (!preflight.parsing_completed) {
        facts.page_count.state = UploadObservationState::failed;
        facts.page_dimensions.state = UploadObservationState::failed;
        facts.pdf_version.state = UploadObservationState::failed;
        facts.digital_signature_count.state = UploadObservationState::failed;
        facts.invalid_digital_signature_count.state = UploadObservationState::failed;
        facts.metadata_field_count.state = UploadObservationState::failed;
        facts.sensitive_metadata_field_count.state = UploadObservationState::failed;
        facts.structural_validity = {UploadObservationState::observed, UploadStructuralValidity::invalid};
    } else {
        facts.pdf_version = preflight.pdf_version.empty()
                                ? UploadObservation<std::string>{UploadObservationState::unavailable, std::nullopt}
                                : UploadObservation<std::string>{UploadObservationState::observed,
                                                                 preflight.pdf_version};
        const auto page_state = preflight.page_tree_complete ? UploadObservationState::observed
                                                             : UploadObservationState::partial;
        facts.page_count = {page_state, static_cast<std::uint32_t>(preflight.page_count)};
        std::vector<UploadPageDimensions> dimensions;
        dimensions.reserve(preflight.pages.size());
        for (const auto& page : preflight.pages) {
            dimensions.push_back({page.width_points, page.height_points});
        }
        const bool all_dimensions_observed = preflight.page_tree_complete &&
                                             dimensions.size() == preflight.page_count;
        facts.page_dimensions = {all_dimensions_observed ? UploadObservationState::observed
                                                        : UploadObservationState::partial,
                                 std::move(dimensions)};

        if (preflight.signature_structure_inspected) {
            const auto structurally_invalid = preflight.signed_signature_count -
                                              std::min(preflight.signed_signature_count,
                                                       preflight.structurally_valid_signature_count);
            facts.digital_signature_count = {UploadObservationState::observed,
                                             static_cast<std::uint32_t>(preflight.signed_signature_count)};
            facts.invalid_digital_signature_count = {
                UploadObservationState::partial, static_cast<std::uint32_t>(structurally_invalid)};
        } else {
            const auto structurally_invalid = preflight.signed_signature_count -
                                              std::min(preflight.signed_signature_count,
                                                       preflight.structurally_valid_signature_count);
            facts.digital_signature_count = {UploadObservationState::partial,
                                             static_cast<std::uint32_t>(preflight.signed_signature_count)};
            facts.invalid_digital_signature_count = {
                UploadObservationState::partial, static_cast<std::uint32_t>(structurally_invalid)};
        }

        std::uint32_t sensitive_metadata_count = 0U;
        for (const auto& property_name : preflight.info_property_names) {
            if (is_sensitive_metadata_name(property_name)) ++sensitive_metadata_count;
        }
        const bool metadata_complete = preflight.info_dictionary_inspected && !preflight.xmp_metadata_present;
        const auto metadata_state = metadata_complete ? UploadObservationState::observed
                                                     : UploadObservationState::partial;
        facts.metadata_field_count = {
            metadata_state, static_cast<std::uint32_t>(preflight.info_property_names.size())};
        facts.sensitive_metadata_field_count = {metadata_state, sensitive_metadata_count};
        if (preflight.qpdf_warning_count == 0U && preflight.page_tree_complete &&
            preflight.info_dictionary_inspected && preflight.signature_structure_inspected) {
            facts.structural_validity = {UploadObservationState::observed, UploadStructuralValidity::valid};
        } else {
            facts.structural_validity = {UploadObservationState::partial, UploadStructuralValidity::incomplete};
        }
    }

    if (cancellation.stop_requested()) return inspection_cancelled();
    PdfFontAuditorOptions font_options;
    font_options.maximum_input_bytes = options.maximum_input_bytes;
    font_options.maximum_pages = std::min(options.maximum_pages, kPdfFontAuditorMaximumPages);
    font_options.maximum_tree_nodes = std::min(options.maximum_tree_nodes, kPdfFontAuditorMaximumTreeNodes);
    const auto font_result = inspect_pdf_fonts(file_bytes, font_options, cancellation);
    if (const auto* font_error = std::get_if<OperationError>(&font_result)) {
        if (font_error->code == OperationErrorCode::cancelled || cancellation.stop_requested()) {
            return inspection_cancelled();
        }
        facts.unembedded_font_count.state = UploadObservationState::failed;
        facts.unmapped_font_count.state = UploadObservationState::failed;
    } else {
        const auto& font_report = std::get<PdfFontAuditorReport>(font_result);
        std::uint32_t unembedded_count = 0U;
        std::uint32_t unmapped_count = 0U;
        std::size_t unknown_embedding_count = 0U;
        for (const auto& use : font_report.font_uses) {
            if (use.program_status == PdfFontProgramStatus::no_embedded_program_reference) {
                ++unembedded_count;
            } else if (use.program_status == PdfFontProgramStatus::unknown) {
                ++unknown_embedding_count;
            }
            if (use.unicode_map_status == PdfFontUnicodeMapStatus::absent ||
                use.unicode_map_status == PdfFontUnicodeMapStatus::invalid_reference) {
                ++unmapped_count;
            }
        }
        const bool font_list_complete = font_report.parsing_completed && font_report.page_tree_complete &&
                                        font_report.resource_traversal_complete &&
                                        !font_report.font_use_list_truncated;
        facts.unembedded_font_count = {
            font_list_complete && unknown_embedding_count == 0U ? UploadObservationState::observed
                                                                : UploadObservationState::partial,
            unembedded_count};
        facts.unmapped_font_count = {UploadObservationState::partial, unmapped_count};
    }
    if (cancellation.stop_requested()) return inspection_cancelled();
    return facts;
}

OperationResult<UploadDoctorExtensionCopyPlan>
plan_upload_extension_copies(const UploadDoctorProfile& profile,
                             std::span<const std::byte> source_bytes,
                             std::string_view selected_extension,
                             const UploadDoctorInspectionOptions& inspection_options,
                             const UploadDoctorOptions& options,
                             std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled_error();
    if (!valid_options(options) || !valid_inspection_options(inspection_options) ||
        source_bytes.empty() || source_bytes.size() > inspection_options.maximum_input_bytes ||
        source_bytes.size() > kUploadDoctorMaximumProposalBytes) {
        return invalid_input("Upload Doctor extension-copy input or limits are outside supported bounds.");
    }

    const auto source_result = inspect_upload_file(source_bytes, selected_extension,
                                                   inspection_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_result)) return *error;
    const auto& source_facts = std::get<UploadDoctorFacts>(source_result);
    const auto source_report = inspect_upload_requirements(profile, source_facts, {}, {}, options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_report)) return *error;
    if (cancellation.stop_requested()) return cancelled_error();

    UploadDoctorExtensionCopyPlan plan;
    if (source_facts.signature.state != UploadObservationState::observed || !source_facts.signature.value ||
        *source_facts.signature.value == UploadFileSignature::unknown) {
        plan.notice = "No extension copy is offered because the selected bytes do not have a supported, observed signature.";
        return plan;
    }
    const auto signature = *source_facts.signature.value;
    const bool signature_allowed = profile.allowed_signatures.empty() ||
        std::find(profile.allowed_signatures.begin(), profile.allowed_signatures.end(), signature) !=
            profile.allowed_signatures.end();
    if (!signature_allowed) {
        plan.notice = "No extension copy is offered because the detected file signature is not allowed by this profile.";
        return plan;
    }
    if (profile.allowed_extensions.empty()) {
        plan.notice = "No extension copy is needed because this profile does not restrict filename extensions.";
        return plan;
    }

    std::string current_extension;
    const bool has_observed_extension = source_facts.extension.state == UploadObservationState::observed &&
                                        source_facts.extension.value.has_value();
    if (has_observed_extension) {
        (void)normalize_extension(*source_facts.extension.value, current_extension);
    } else if (!selected_extension.empty()) {
        plan.notice = "No extension copy is offered because the selected filename extension is malformed.";
        return plan;
    }
    bool current_extension_allowed = false;
    for (const auto& allowed : profile.allowed_extensions) {
        std::string normalized;
        (void)normalize_extension(allowed, normalized);
        current_extension_allowed = current_extension_allowed || normalized == current_extension;
    }
    const auto current_expected_signature = expected_signature(current_extension);
    const bool current_pair_mismatches = current_expected_signature && *current_expected_signature != signature;
    if (has_observed_extension && current_extension_allowed && !current_pair_mismatches) {
        plan.notice = "No extension copy is needed; the current extension is allowed and matches the detected signature.";
        return plan;
    }

    std::vector<std::string> compatible_extensions;
    compatible_extensions.reserve(profile.allowed_extensions.size());
    for (std::size_t index = 0U; index < profile.allowed_extensions.size(); ++index) {
        if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) return cancelled_error();
        std::string normalized;
        if (!normalize_extension(profile.allowed_extensions[index], normalized)) continue;
        const auto mapped_signature = expected_signature(normalized);
        if (mapped_signature && *mapped_signature == signature && normalized != current_extension) {
            compatible_extensions.push_back(std::move(normalized));
        }
    }
    if (compatible_extensions.empty()) {
        plan.notice = "No extension copy is offered because none of the profile's allowed extensions has a supported pair with the detected signature.";
        return plan;
    }
    if (compatible_extensions.size() > options.maximum_proposals) {
        plan.notice = "The profile has more supported extension choices than the bounded proposal limit. No choice is offered because the full ambiguity set cannot be shown.";
        return plan;
    }

    std::vector<UploadDoctorExtensionCopyProposal> verified_proposals;
    verified_proposals.reserve(compatible_extensions.size());
    for (std::size_t index = 0U; index < compatible_extensions.size(); ++index) {
        if (cancellation.stop_requested()) return cancelled_error();
        const auto& extension = compatible_extensions[index];
        const std::string proposal_id = "extension-copy-" + std::to_string(index + 1U);
        const UploadDoctorCorrectionCandidate candidate{
            proposal_id, "upload-doctor-extension-copy", UploadCorrectionAction::change_extension,
            source_bytes};
        const auto verifier = [extension, inspection_options](
                                  std::span<const std::byte> exact_bytes,
                                  std::stop_token verify_cancellation)
                                  -> OperationResult<UploadDoctorVerifierEvidence> {
            const auto inspected = inspect_upload_file(exact_bytes, extension, inspection_options,
                                                       verify_cancellation);
            if (const auto* error = std::get_if<OperationError>(&inspected)) return *error;
            const auto digest = sha256_hex(exact_bytes);
            if (digest.empty()) {
                return OperationError{OperationErrorCode::internal_error,
                                      "The exact extension-copy bytes could not be hashed."};
            }
            return UploadDoctorVerifierEvidence{"upload-doctor-local-byte-inspector", true,
                                                digest, std::get<UploadDoctorFacts>(inspected)};
        };
        UploadDoctorOptions candidate_options = options;
        candidate_options.maximum_proposals = 1U;
        const auto checked = inspect_upload_requirements(profile, source_facts,
                                                         std::span<const UploadDoctorCorrectionCandidate>(&candidate, 1U),
                                                         verifier, candidate_options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&checked)) return *error;
        const auto& candidate_report = std::get<UploadDoctorReport>(checked);
        const auto found = std::find_if(candidate_report.verified_correction_proposals.begin(),
                                        candidate_report.verified_correction_proposals.end(),
                                        [&proposal_id](const auto& item) {
                                            return item.proposal_id == proposal_id && item.profile_compliant;
                                        });
        if (found != candidate_report.verified_correction_proposals.end()) {
            verified_proposals.push_back({found->proposal_id, extension, found->verifier_id,
                                          found->output_sha256_hex, found->output_bytes, true,
                                          compatible_extensions.size() > 1U});
        }
    }
    if (verified_proposals.empty()) {
        plan.notice = "No byte-for-byte extension copy is offered because independent inspection could not prove complete compliance with every configured profile requirement.";
        return plan;
    }
    plan.proposals = std::move(verified_proposals);
    plan.notice = plan.proposals.size() > 1U
        ? "More than one supported allowed extension matches the detected signature. The profile is ambiguous; review each verified choice and select the recipient's intended format."
        : "The proposed extension is supported by the detected signature and the exact bytes passed independent checks against every configured profile requirement.";
    return plan;
}

std::string_view to_string(UploadObservationState state) noexcept {
    switch (state) {
    case UploadObservationState::observed: return "observed";
    case UploadObservationState::partial: return "partial";
    case UploadObservationState::unavailable: return "unavailable";
    case UploadObservationState::failed: return "failed";
    }
    return "unknown";
}

std::string_view to_string(UploadFileSignature signature) noexcept {
    switch (signature) {
    case UploadFileSignature::pdf: return "PDF";
    case UploadFileSignature::jpeg: return "JPEG";
    case UploadFileSignature::png: return "PNG";
    case UploadFileSignature::tiff: return "TIFF";
    case UploadFileSignature::office_zip: return "Office ZIP";
    case UploadFileSignature::plain_text: return "plain text";
    case UploadFileSignature::unknown: return "unknown";
    }
    return "unknown";
}

std::string_view to_string(UploadDoctorFactKind fact) noexcept {
    switch (fact) {
    case UploadDoctorFactKind::extension: return "extension";
    case UploadDoctorFactKind::signature: return "signature";
    case UploadDoctorFactKind::file_size: return "file_size";
    case UploadDoctorFactKind::page_count: return "page_count";
    case UploadDoctorFactKind::page_dimensions: return "page_dimensions";
    case UploadDoctorFactKind::pdf_version: return "pdf_version";
    case UploadDoctorFactKind::encryption: return "encryption";
    case UploadDoctorFactKind::unembedded_fonts: return "unembedded_fonts";
    case UploadDoctorFactKind::unmapped_fonts: return "unmapped_fonts";
    case UploadDoctorFactKind::digital_signatures: return "digital_signatures";
    case UploadDoctorFactKind::invalid_digital_signatures: return "invalid_digital_signatures";
    case UploadDoctorFactKind::metadata_fields: return "metadata_fields";
    case UploadDoctorFactKind::sensitive_metadata_fields: return "sensitive_metadata_fields";
    case UploadDoctorFactKind::structural_validity: return "structural_validity";
    }
    return "unknown";
}

std::string_view to_string(UploadDoctorIssueKind issue) noexcept {
    switch (issue) {
    case UploadDoctorIssueKind::required_fact_unavailable: return "required_fact_unavailable";
    case UploadDoctorIssueKind::unknown_file_signature: return "unknown_file_signature";
    case UploadDoctorIssueKind::extension_not_allowed: return "extension_not_allowed";
    case UploadDoctorIssueKind::signature_not_allowed: return "signature_not_allowed";
    case UploadDoctorIssueKind::extension_signature_mismatch: return "extension_signature_mismatch";
    case UploadDoctorIssueKind::file_size_below_minimum: return "file_size_below_minimum";
    case UploadDoctorIssueKind::file_size_above_maximum: return "file_size_above_maximum";
    case UploadDoctorIssueKind::page_count_below_minimum: return "page_count_below_minimum";
    case UploadDoctorIssueKind::page_count_above_maximum: return "page_count_above_maximum";
    case UploadDoctorIssueKind::page_dimensions_out_of_range: return "page_dimensions_out_of_range";
    case UploadDoctorIssueKind::pdf_version_not_allowed: return "pdf_version_not_allowed";
    case UploadDoctorIssueKind::encryption_policy_mismatch: return "encryption_policy_mismatch";
    case UploadDoctorIssueKind::too_many_unembedded_fonts: return "too_many_unembedded_fonts";
    case UploadDoctorIssueKind::too_many_unmapped_fonts: return "too_many_unmapped_fonts";
    case UploadDoctorIssueKind::too_few_digital_signatures: return "too_few_digital_signatures";
    case UploadDoctorIssueKind::invalid_digital_signatures: return "invalid_digital_signatures";
    case UploadDoctorIssueKind::too_many_metadata_fields: return "too_many_metadata_fields";
    case UploadDoctorIssueKind::sensitive_metadata_present: return "sensitive_metadata_present";
    case UploadDoctorIssueKind::invalid_document_structure: return "invalid_document_structure";
    case UploadDoctorIssueKind::incomplete_document_structure: return "incomplete_document_structure";
    case UploadDoctorIssueKind::corrected_copy_not_verified: return "corrected_copy_not_verified";
    case UploadDoctorIssueKind::corrected_copy_does_not_meet_profile: return "corrected_copy_does_not_meet_profile";
    }
    return "unknown";
}

std::string_view to_string(UploadDoctorIssueSeverity severity) noexcept {
    switch (severity) {
    case UploadDoctorIssueSeverity::warning: return "warning";
    case UploadDoctorIssueSeverity::error: return "error";
    }
    return "unknown";
}

std::string_view to_string(UploadCorrectionAction action) noexcept {
    switch (action) {
    case UploadCorrectionAction::change_extension: return "change_extension";
    case UploadCorrectionAction::reduce_file_size: return "reduce_file_size";
    case UploadCorrectionAction::convert_pdf_version: return "convert_pdf_version";
    case UploadCorrectionAction::remove_encryption: return "remove_encryption";
    case UploadCorrectionAction::embed_fonts: return "embed_fonts";
    case UploadCorrectionAction::add_font_mappings: return "add_font_mappings";
    case UploadCorrectionAction::adjust_page_dimensions: return "adjust_page_dimensions";
    case UploadCorrectionAction::add_or_repair_signature: return "add_or_repair_signature";
    case UploadCorrectionAction::remove_metadata: return "remove_metadata";
    case UploadCorrectionAction::repair_structure: return "repair_structure";
    case UploadCorrectionAction::other: return "other";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
