// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_redaction_verifier.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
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

constexpr std::array<PdfRedactionSurface, 7U> kRequiredSurfaces{{
    PdfRedactionSurface::extracted_text,
    PdfRedactionSurface::hidden_text,
    PdfRedactionSurface::rendered_page_ocr,
    PdfRedactionSurface::metadata,
    PdfRedactionSurface::annotations,
    PdfRedactionSurface::embedded_attachments,
    PdfRedactionSurface::content_streams,
}};
constexpr std::string_view kScopeNotice =
    "This report searches only caller-supplied evidence and coverage declarations. A no-match result "
    "does not prove that a PDF redaction succeeded or that all sensitive data was removed.";
constexpr std::size_t kCancellationInterval = 4'096U;

struct NormalizedTarget {
    std::string id;
    PdfSensitiveMatchMode mode{PdfSensitiveMatchMode::exact_bytes};
    std::string value;
    std::vector<std::size_t> prefix;
};

struct CoverageLookup {
    const PdfSurfaceCoverage* report{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF redaction evidence verification was cancelled."};
}

[[nodiscard]] bool valid_surface(PdfRedactionSurface surface) noexcept {
    return std::find(kRequiredSurfaces.begin(), kRequiredSurfaces.end(), surface) != kRequiredSurfaces.end();
}

[[nodiscard]] bool valid_match_mode(PdfSensitiveMatchMode mode) noexcept {
    return mode == PdfSensitiveMatchMode::exact_bytes ||
           mode == PdfSensitiveMatchMode::ascii_case_insensitive ||
           mode == PdfSensitiveMatchMode::ascii_case_and_whitespace_insensitive;
}

[[nodiscard]] bool valid_representation(PdfEvidenceRepresentation representation) noexcept {
    return representation == PdfEvidenceRepresentation::extracted_text ||
           representation == PdfEvidenceRepresentation::ocr_text ||
           representation == PdfEvidenceRepresentation::decoded_pdf_string ||
           representation == PdfEvidenceRepresentation::opaque_binary;
}

[[nodiscard]] bool valid_coverage_state(PdfCoverageState state) noexcept {
    return state == PdfCoverageState::complete || state == PdfCoverageState::partial ||
           state == PdfCoverageState::unsupported || state == PdfCoverageState::failed;
}

[[nodiscard]] std::size_t mode_index(PdfSensitiveMatchMode mode) noexcept {
    switch (mode) {
    case PdfSensitiveMatchMode::exact_bytes:
        return 0U;
    case PdfSensitiveMatchMode::ascii_case_insensitive:
        return 1U;
    case PdfSensitiveMatchMode::ascii_case_and_whitespace_insensitive:
        return 2U;
    }
    return 0U;
}

[[nodiscard]] bool is_ascii_space(unsigned char value) noexcept {
    return value == 0x20U || (value >= 0x09U && value <= 0x0DU);
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte);
}

[[nodiscard]] bool normalize_text(std::string_view input, PdfSensitiveMatchMode mode,
                                  std::string& output, std::stop_token cancellation) {
    output.clear();
    output.reserve(input.size());
    if (mode == PdfSensitiveMatchMode::exact_bytes) {
        for (std::size_t index = 0U; index < input.size(); ++index) {
            if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return false;
            }
            output.push_back(input[index]);
        }
        return true;
    }
    if (mode == PdfSensitiveMatchMode::ascii_case_insensitive) {
        for (std::size_t index = 0U; index < input.size(); ++index) {
            if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return false;
            }
            output.push_back(ascii_lower(input[index]));
        }
        return true;
    }
    bool pending_space = false;
    for (std::size_t index = 0U; index < input.size(); ++index) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto byte = static_cast<unsigned char>(input[index]);
        if (is_ascii_space(byte)) {
            pending_space = !output.empty();
            continue;
        }
        if (pending_space) {
            output.push_back(' ');
            pending_space = false;
        }
        output.push_back(ascii_lower(input[index]));
    }
    return true;
}

[[nodiscard]] std::vector<std::size_t> make_prefix_table(std::string_view pattern) {
    std::vector<std::size_t> prefix(pattern.size(), 0U);
    std::size_t matched = 0U;
    for (std::size_t index = 1U; index < pattern.size(); ++index) {
        while (matched > 0U && pattern[index] != pattern[matched]) {
            matched = prefix[matched - 1U];
        }
        if (pattern[index] == pattern[matched]) {
            ++matched;
        }
        prefix[index] = matched;
    }
    return prefix;
}

struct MatchCount {
    std::size_t count{};
    bool was_cancelled{};
};

[[nodiscard]] MatchCount count_occurrences(std::string_view text, std::string_view pattern,
                                           const std::vector<std::size_t>& prefix,
                                           std::stop_token cancellation) {
    MatchCount result;
    if (pattern.empty() || pattern.size() > text.size()) {
        return result;
    }
    std::size_t matched = 0U;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            result.was_cancelled = true;
            return result;
        }
        while (matched > 0U && text[index] != pattern[matched]) {
            matched = prefix[matched - 1U];
        }
        if (text[index] == pattern[matched]) {
            ++matched;
        }
        if (matched == pattern.size()) {
            ++result.count;
            matched = prefix[matched - 1U];
        }
    }
    return result;
}

[[nodiscard]] bool valid_identifier(std::string_view id) noexcept {
    if (id.empty() || id.size() > 80U) {
        return false;
    }
    for (const char character : id) {
        const auto byte = static_cast<unsigned char>(character);
        const bool valid = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                           (byte >= '0' && byte <= '9') || byte == '_' || byte == '-' || byte == '.';
        if (!valid) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool contains_non_space(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](char character) {
        return !is_ascii_space(static_cast<unsigned char>(character));
    });
}

[[nodiscard]] const PdfSurfaceCoverage* find_coverage(
    const std::array<CoverageLookup, kRequiredSurfaces.size()>& coverage,
    PdfRedactionSurface surface) noexcept {
    const auto found = std::find(kRequiredSurfaces.begin(), kRequiredSurfaces.end(), surface);
    return found == kRequiredSurfaces.end() ? nullptr : coverage[static_cast<std::size_t>(found - kRequiredSurfaces.begin())].report;
}

[[nodiscard]] bool is_page_surface(PdfRedactionSurface surface) noexcept {
    return surface == PdfRedactionSurface::extracted_text || surface == PdfRedactionSurface::hidden_text ||
           surface == PdfRedactionSurface::rendered_page_ocr;
}

void add_coverage_gap(PdfRedactionVerificationReport& report, PdfRedactionSurface surface,
                      PdfRedactionCoverageGapReason reason, const PdfSurfaceCoverage* coverage) {
    PdfRedactionCoverageGap gap;
    gap.surface = surface;
    gap.reason = reason;
    if (coverage != nullptr) {
        gap.reported_state = coverage->state;
        gap.expected_units = coverage->expected_units;
        gap.examined_units = coverage->examined_units;
    }
    report.coverage_gaps.push_back(std::move(gap));
}

[[nodiscard]] bool valid_attachment_source(PdfEmbeddedAttachmentSource source) noexcept {
    return source == PdfEmbeddedAttachmentSource::name_tree ||
           source == PdfEmbeddedAttachmentSource::file_attachment_annotation;
}

struct AttachmentInspection {
    PdfAttachmentInventoryReport report;
    bool was_cancelled{};
    bool invalid_source{};
};

// Validates caller-reported attachment descriptors without reading any payload. Names are only
// held transiently for matching and duplicate detection; they never reach the report.
[[nodiscard]] AttachmentInspection inspect_embedded_attachments(
    const PdfEmbeddedAttachmentInventory& inventory, const std::vector<NormalizedTarget>& targets,
    std::stop_token cancellation) {
    AttachmentInspection result;
    auto& report = result.report;
    if (!inventory.reported) {
        return result;
    }
    report.attachment_count = inventory.attachments.size();
    bool partial = !inventory.enumeration_complete || inventory.malformed_tree ||
                   inventory.duplicate_name_keys;
    report.malformed_tree = inventory.malformed_tree;
    report.duplicate_name_keys = inventory.duplicate_name_keys;
    if (inventory.name_tree_depth > kPdfRedactionVerifierMaximumAttachmentNameTreeDepth) {
        report.name_tree_depth_exceeded = true;
        partial = true;
    }
    const std::size_t entry_limit =
        std::min(inventory.attachments.size(), kPdfRedactionVerifierMaximumAttachments);
    std::vector<std::string> seen_names;
    seen_names.reserve(entry_limit);
    report.entries.reserve(entry_limit);
    for (std::size_t index = 0U; index < inventory.attachments.size(); ++index) {
        if (cancellation.stop_requested()) {
            result.was_cancelled = true;
            return result;
        }
        if (index >= entry_limit) {
            report.entries_truncated = true;
            partial = true;
            break;
        }
        const auto& attachment = inventory.attachments[index];
        if (!valid_attachment_source(attachment.source)) {
            result.invalid_source = true;
            return result;
        }
        PdfAttachmentInventoryEntry entry;
        entry.source = attachment.source;
        entry.declared_size = attachment.declared_size;
        entry.stream_payload_present = attachment.stream_payload_present;
        entry.malformed = attachment.malformed;
        if (attachment.malformed) {
            report.malformed_entries = true;
            partial = true;
        }
        if (attachment.name_over_limit ||
            attachment.name.size() > kPdfRedactionVerifierMaximumAttachmentNameBytes) {
            entry.name_over_limit = true;
            partial = true;
        }
        const std::size_t filter_limit = std::min(
            attachment.filter_names.size(), kPdfRedactionVerifierMaximumAttachmentFilterNames);
        if (attachment.filter_names_truncated ||
            attachment.filter_names.size() > kPdfRedactionVerifierMaximumAttachmentFilterNames) {
            entry.filter_names_truncated = true;
            partial = true;
        }
        entry.filter_names.reserve(filter_limit);
        for (std::size_t filter = 0U; filter < filter_limit; ++filter) {
            const auto& filter_name = attachment.filter_names[filter];
            if (filter_name.size() > kPdfRedactionVerifierMaximumAttachmentFilterNameBytes) {
                entry.filter_names_truncated = true;
                partial = true;
                continue;
            }
            entry.filter_names.push_back(filter_name);
        }
        if (attachment.source == PdfEmbeddedAttachmentSource::name_tree && !entry.name_over_limit &&
            !attachment.name.empty()) {
            if (std::find(seen_names.begin(), seen_names.end(), attachment.name) != seen_names.end()) {
                report.duplicate_name_keys = true;
                partial = true;
            } else {
                seen_names.push_back(attachment.name);
            }
        }
        if (!entry.name_over_limit && !attachment.name.empty()) {
            std::array<std::optional<std::string>, 3U> normalized_names;
            for (const auto& target : targets) {
                auto& normalized = normalized_names[mode_index(target.mode)];
                if (!normalized) {
                    normalized.emplace();
                    if (!normalize_text(attachment.name, target.mode, *normalized, cancellation)) {
                        result.was_cancelled = true;
                        return result;
                    }
                }
                const auto match =
                    count_occurrences(*normalized, target.value, target.prefix, cancellation);
                if (match.was_cancelled) {
                    result.was_cancelled = true;
                    return result;
                }
                if (match.count == 0U) {
                    continue;
                }
                ++report.name_matched_pairs;
                report.name_match_occurrences += match.count;
                entry.matched_target_ids.push_back(target.id);
            }
        }
        report.entries.push_back(std::move(entry));
    }
    report.entry_count = report.entries.size();
    report.scan_state = partial ? PdfAttachmentScanState::partial : PdfAttachmentScanState::complete;
    return result;
}

} // namespace

OperationResult<PdfRedactionVerificationReport>
verify_pdf_redaction_evidence(const PdfRedactionVerifierInput& input,
                             const PdfRedactionVerifierOptions& options,
                             std::stop_token cancellation) {
    if (!valid_identifier(input.document.document_id) ||
        (input.document.page_count &&
         (*input.document.page_count == 0U || *input.document.page_count > kPdfRedactionVerifierMaximumPages))) {
        return invalid_input("PDF document identifier or page count is outside the supported bounds.");
    }
    if (input.targets.empty() || input.targets.size() > kPdfRedactionVerifierMaximumTargets ||
        input.evidence.size() > options.maximum_evidence_records ||
        options.maximum_evidence_records == 0U ||
        options.maximum_evidence_records > kPdfRedactionVerifierMaximumEvidenceRecords ||
        options.maximum_evidence_bytes == 0U ||
        options.maximum_evidence_bytes > kPdfRedactionVerifierMaximumEvidenceBytes ||
        options.maximum_findings == 0U || options.maximum_findings > kPdfRedactionVerifierMaximumFindings ||
        options.maximum_match_work == 0U || options.maximum_match_work > kPdfRedactionVerifierMaximumMatchWork) {
        return invalid_input("PDF redaction targets or per-call limits exceed their supported bounds.");
    }

    std::vector<NormalizedTarget> targets;
    targets.reserve(input.targets.size());
    std::size_t target_bytes = 0U;
    std::array<bool, 3U> modes_used{{false, false, false}};
    for (const auto& target : input.targets) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        if (!valid_identifier(target.id) || target.value.empty() ||
            target.value.size() > kPdfRedactionVerifierMaximumTargetBytes || !valid_match_mode(target.match_mode) ||
            !contains_non_space(target.value)) {
            return invalid_input("A PDF redaction target has an invalid identifier, value, or match mode.");
        }
        for (const auto& previous : targets) {
            if (previous.id == target.id) {
                return invalid_input("PDF redaction target identifiers must be unique.");
            }
        }
        if (target.value.size() > kPdfRedactionVerifierMaximumTotalTargetBytes - target_bytes) {
            return invalid_input("Combined PDF redaction target values exceed the 64 KiB limit.");
        }
        target_bytes += target.value.size();
        NormalizedTarget normalized;
        normalized.id = target.id;
        normalized.mode = target.match_mode;
        if (!normalize_text(target.value, target.match_mode, normalized.value, cancellation)) {
            return cancelled();
        }
        if (normalized.value.empty()) {
            return invalid_input("A PDF redaction target normalizes to an empty value.");
        }
        normalized.prefix = make_prefix_table(normalized.value);
        modes_used[mode_index(target.match_mode)] = true;
        targets.push_back(std::move(normalized));
    }

    if (input.coverage.size() > kRequiredSurfaces.size()) {
        return invalid_input("Coverage may be reported at most once for each of the seven PDF evidence surfaces.");
    }
    std::array<CoverageLookup, kRequiredSurfaces.size()> coverage_lookup{};
    for (const auto& coverage : input.coverage) {
        if (!valid_surface(coverage.surface) || !valid_coverage_state(coverage.state) ||
            coverage.expected_units > kPdfRedactionVerifierMaximumPages ||
            coverage.examined_units > kPdfRedactionVerifierMaximumPages) {
            return invalid_input("A PDF coverage declaration contains an unsupported surface, state, or count.");
        }
        const auto found = std::find(kRequiredSurfaces.begin(), kRequiredSurfaces.end(), coverage.surface);
        const auto index = static_cast<std::size_t>(found - kRequiredSurfaces.begin());
        if (coverage_lookup[index].report != nullptr) {
            return invalid_input("Each PDF evidence surface must have at most one coverage declaration.");
        }
        coverage_lookup[index].report = &coverage;
    }

    std::size_t evidence_bytes = 0U;
    std::size_t searchable_records = 0U;
    std::array<bool, kRequiredSurfaces.size()> opaque_surface{};
    for (const auto& evidence : input.evidence) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        if (!valid_surface(evidence.surface) || !valid_representation(evidence.representation) ||
            evidence.content.size() > kPdfRedactionVerifierMaximumEvidenceRecordBytes ||
            (evidence.page_number && (*evidence.page_number == 0U ||
                                     *evidence.page_number > kPdfRedactionVerifierMaximumPages)) ||
            (evidence.page_number && input.document.page_count &&
             *evidence.page_number > *input.document.page_count)) {
            return invalid_input("A PDF evidence record contains unsupported values or exceeds its bounds.");
        }
        if (evidence.content.size() > options.maximum_evidence_bytes - evidence_bytes) {
            return invalid_input("Combined PDF redaction evidence exceeds the configured byte limit.");
        }
        evidence_bytes += evidence.content.size();
        const auto surface = std::find(kRequiredSurfaces.begin(), kRequiredSurfaces.end(), evidence.surface);
        const auto surface_index = static_cast<std::size_t>(surface - kRequiredSurfaces.begin());
        if (evidence.representation == PdfEvidenceRepresentation::opaque_binary) {
            opaque_surface[surface_index] = true;
        } else {
            ++searchable_records;
        }
    }
    if (searchable_records != 0U && evidence_bytes > options.maximum_match_work / targets.size()) {
        return invalid_input("PDF evidence and target count exceed the configured bounded match-work limit.");
    }

    auto attachment_inspection = inspect_embedded_attachments(input.attachments, targets, cancellation);
    if (attachment_inspection.was_cancelled) {
        return cancelled();
    }
    if (attachment_inspection.invalid_source) {
        return invalid_input("An embedded attachment descriptor has an unsupported source.");
    }

    PdfRedactionVerificationReport report;
    report.document_id = input.document.document_id;
    report.evidence_record_count = input.evidence.size();
    report.searchable_record_count = searchable_records;
    report.evidence_bytes = evidence_bytes;
    report.attachments = std::move(attachment_inspection.report);
    report.scope_notice = std::string(kScopeNotice);
    report.findings.reserve(std::min(options.maximum_findings, input.evidence.size()));

    for (const auto surface : kRequiredSurfaces) {
        const auto* coverage = find_coverage(coverage_lookup, surface);
        if (coverage == nullptr) {
            add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::coverage_not_reported, nullptr);
        } else {
            if (coverage->state != PdfCoverageState::complete) {
                add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::coverage_not_complete, coverage);
            }
            if (coverage->expected_units != coverage->examined_units) {
                add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::examined_unit_count_mismatch,
                                 coverage);
            }
            if (is_page_surface(surface) &&
                (!input.document.page_count || coverage->expected_units != *input.document.page_count ||
                 coverage->examined_units != *input.document.page_count)) {
                add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::page_coverage_mismatch,
                                 coverage);
            }
        }
        const auto surface_index = static_cast<std::size_t>(
            std::find(kRequiredSurfaces.begin(), kRequiredSurfaces.end(), surface) - kRequiredSurfaces.begin());
        if (opaque_surface[surface_index]) {
            add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::opaque_evidence_present, coverage);
        }
        if (surface == PdfRedactionSurface::embedded_attachments && input.attachments.reported) {
            if (report.attachments.attachment_count > 0U) {
                add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::attachment_payload_not_scanned,
                                 coverage);
            }
            if (report.attachments.scan_state != PdfAttachmentScanState::complete) {
                add_coverage_gap(report, surface, PdfRedactionCoverageGapReason::attachment_inventory_incomplete,
                                 coverage);
            }
        }
    }

    std::size_t match_pairs = 0U;
    std::size_t occurrences = 0U;
    for (std::size_t evidence_index = 0U; evidence_index < input.evidence.size(); ++evidence_index) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        const auto& evidence = input.evidence[evidence_index];
        if (evidence.representation == PdfEvidenceRepresentation::opaque_binary) {
            continue;
        }
        std::array<std::optional<std::string>, 3U> normalized_texts;
        for (std::size_t mode = 0U; mode < modes_used.size(); ++mode) {
            if (!modes_used[mode]) {
                continue;
            }
            normalized_texts[mode].emplace();
            if (!normalize_text(evidence.content, static_cast<PdfSensitiveMatchMode>(mode),
                                *normalized_texts[mode], cancellation)) {
                return cancelled();
            }
        }
        for (const auto& target : targets) {
            const auto& text = *normalized_texts[mode_index(target.mode)];
            const auto match = count_occurrences(text, target.value, target.prefix, cancellation);
            if (match.was_cancelled || cancellation.stop_requested()) {
                return cancelled();
            }
            if (match.count == 0U) {
                continue;
            }
            ++match_pairs;
            occurrences += match.count;
            if (report.findings.size() < options.maximum_findings) {
                report.findings.push_back({target.id, evidence.surface, evidence.page_number,
                                           evidence_index, match.count});
            } else {
                report.findings_truncated = true;
            }
        }
    }
    report.matched_target_record_pairs = match_pairs;
    report.total_occurrences = occurrences;
    report.coverage_complete = report.coverage_gaps.empty();
    if (match_pairs > 0U || report.attachments.name_matched_pairs > 0U) {
        report.status = PdfRedactionVerificationStatus::sensitive_content_found;
    } else if (report.coverage_complete) {
        report.status = PdfRedactionVerificationStatus::no_match_in_declared_complete_evidence;
    } else {
        report.status = PdfRedactionVerificationStatus::incomplete_evidence;
    }
    return report;
}

std::string_view to_string(PdfRedactionSurface surface) noexcept {
    switch (surface) {
    case PdfRedactionSurface::extracted_text:
        return "extracted_text";
    case PdfRedactionSurface::hidden_text:
        return "hidden_text";
    case PdfRedactionSurface::rendered_page_ocr:
        return "rendered_page_ocr";
    case PdfRedactionSurface::metadata:
        return "metadata";
    case PdfRedactionSurface::annotations:
        return "annotations";
    case PdfRedactionSurface::embedded_attachments:
        return "embedded_attachments";
    case PdfRedactionSurface::content_streams:
        return "content_streams";
    }
    return "unknown";
}

std::string_view to_string(PdfEvidenceRepresentation representation) noexcept {
    switch (representation) {
    case PdfEvidenceRepresentation::extracted_text:
        return "extracted_text";
    case PdfEvidenceRepresentation::ocr_text:
        return "ocr_text";
    case PdfEvidenceRepresentation::decoded_pdf_string:
        return "decoded_pdf_string";
    case PdfEvidenceRepresentation::opaque_binary:
        return "opaque_binary";
    }
    return "unknown";
}

std::string_view to_string(PdfCoverageState state) noexcept {
    switch (state) {
    case PdfCoverageState::complete:
        return "complete";
    case PdfCoverageState::partial:
        return "partial";
    case PdfCoverageState::unsupported:
        return "unsupported";
    case PdfCoverageState::failed:
        return "failed";
    }
    return "unknown";
}

std::string_view to_string(PdfSensitiveMatchMode mode) noexcept {
    switch (mode) {
    case PdfSensitiveMatchMode::exact_bytes:
        return "exact_bytes";
    case PdfSensitiveMatchMode::ascii_case_insensitive:
        return "ascii_case_insensitive";
    case PdfSensitiveMatchMode::ascii_case_and_whitespace_insensitive:
        return "ascii_case_and_whitespace_insensitive";
    }
    return "unknown";
}

std::string_view to_string(PdfRedactionVerificationStatus status) noexcept {
    switch (status) {
    case PdfRedactionVerificationStatus::sensitive_content_found:
        return "sensitive_content_found";
    case PdfRedactionVerificationStatus::incomplete_evidence:
        return "incomplete_evidence";
    case PdfRedactionVerificationStatus::no_match_in_declared_complete_evidence:
        return "no_match_in_declared_complete_evidence";
    }
    return "unknown";
}

std::string_view to_string(PdfRedactionCoverageGapReason reason) noexcept {
    switch (reason) {
    case PdfRedactionCoverageGapReason::coverage_not_reported:
        return "coverage_not_reported";
    case PdfRedactionCoverageGapReason::coverage_not_complete:
        return "coverage_not_complete";
    case PdfRedactionCoverageGapReason::examined_unit_count_mismatch:
        return "examined_unit_count_mismatch";
    case PdfRedactionCoverageGapReason::page_coverage_mismatch:
        return "page_coverage_mismatch";
    case PdfRedactionCoverageGapReason::opaque_evidence_present:
        return "opaque_evidence_present";
    case PdfRedactionCoverageGapReason::attachment_payload_not_scanned:
        return "attachment_payload_not_scanned";
    case PdfRedactionCoverageGapReason::attachment_inventory_incomplete:
        return "attachment_inventory_incomplete";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
