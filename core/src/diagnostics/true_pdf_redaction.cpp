// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/true_pdf_redaction.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <exception>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::array<TruePdfRedactionSurface, kTruePdfRedactionMaximumSurfaces> kSurfaces{
    TruePdfRedactionSurface::rendered_page_appearance,
    TruePdfRedactionSurface::extracted_text,
    TruePdfRedactionSurface::hidden_text,
    TruePdfRedactionSurface::annotations,
    TruePdfRedactionSurface::metadata,
    TruePdfRedactionSurface::embedded_attachments,
    TruePdfRedactionSurface::content_streams};

constexpr std::array<TruePdfRedactionSelectionKind, 6U> kSelectionKinds{
    TruePdfRedactionSelectionKind::text, TruePdfRedactionSelectionKind::image_region,
    TruePdfRedactionSelectionKind::annotation, TruePdfRedactionSelectionKind::metadata_field,
    TruePdfRedactionSelectionKind::embedded_attachment, TruePdfRedactionSelectionKind::hidden_content};

constexpr std::size_t kCancellationInterval = 128U;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError permission_denied(std::string message) {
    return {OperationErrorCode::permission_denied, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "PDF redaction was cancelled before verified output could be returned."};
}

[[nodiscard]] OperationError verification_error() {
    return {OperationErrorCode::unsupported,
            "Independent PDF redaction verification was incomplete, inconsistent, or found residual content."};
}

[[nodiscard]] OperationError callback_error() {
    // Callback messages are deliberately not forwarded: they can contain document text or paths.
    return {OperationErrorCode::io_error, "A local PDF redaction callback failed; no output was returned."};
}

[[nodiscard]] bool valid_safe_id(std::string_view value, std::size_t maximum) noexcept {
    if (value.empty() || value.size() > maximum) {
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

[[nodiscard]] bool valid_sha256(std::string_view value) noexcept {
    if (value.size() != 64U) {
        return false;
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f') ||
              (byte >= 'A' && byte <= 'F'))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string lowercase_hex(std::string value) {
    for (char& character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'F') {
            character = static_cast<char>(byte + ('a' - 'A'));
        }
    }
    return value;
}

[[nodiscard]] bool known_surface(TruePdfRedactionSurface surface) noexcept {
    return std::find(kSurfaces.begin(), kSurfaces.end(), surface) != kSurfaces.end();
}

[[nodiscard]] bool known_kind(TruePdfRedactionSelectionKind kind) noexcept {
    return std::find(kSelectionKinds.begin(), kSelectionKinds.end(), kind) != kSelectionKinds.end();
}

[[nodiscard]] bool page_based_surface(TruePdfRedactionSurface surface) noexcept {
    return surface == TruePdfRedactionSurface::rendered_page_appearance ||
           surface == TruePdfRedactionSurface::extracted_text ||
           surface == TruePdfRedactionSurface::hidden_text;
}

[[nodiscard]] bool inventory_has(const std::vector<TruePdfRedactionSurfaceInventory>& inventory,
                                 TruePdfRedactionSurface surface,
                                 TruePdfRedactionSurfacePresence expected_presence) noexcept {
    const auto found = std::find_if(inventory.begin(), inventory.end(), [surface](const auto& item) {
        return item.surface == surface;
    });
    return found != inventory.end() && found->presence == expected_presence;
}

[[nodiscard]] bool required_source_surfaces_present(const TruePdfRedactionSelection& selection,
                                                    const TruePdfRedactionSourceFacts& facts) noexcept {
    constexpr auto appearance = TruePdfRedactionSurface::rendered_page_appearance;
    constexpr auto text = TruePdfRedactionSurface::extracted_text;
    constexpr auto hidden = TruePdfRedactionSurface::hidden_text;
    constexpr auto annotations = TruePdfRedactionSurface::annotations;
    constexpr auto metadata = TruePdfRedactionSurface::metadata;
    constexpr auto attachments = TruePdfRedactionSurface::embedded_attachments;
    constexpr auto streams = TruePdfRedactionSurface::content_streams;
    switch (selection.kind) {
    case TruePdfRedactionSelectionKind::text:
        return inventory_has(facts.surfaces, text, TruePdfRedactionSurfacePresence::present) &&
               inventory_has(facts.surfaces, streams, TruePdfRedactionSurfacePresence::present);
    case TruePdfRedactionSelectionKind::image_region:
        return inventory_has(facts.surfaces, appearance, TruePdfRedactionSurfacePresence::present) &&
               inventory_has(facts.surfaces, streams, TruePdfRedactionSurfacePresence::present);
    case TruePdfRedactionSelectionKind::annotation:
        return inventory_has(facts.surfaces, annotations, TruePdfRedactionSurfacePresence::present) &&
               inventory_has(facts.surfaces, appearance, TruePdfRedactionSurfacePresence::present) &&
               inventory_has(facts.surfaces, streams, TruePdfRedactionSurfacePresence::present);
    case TruePdfRedactionSelectionKind::metadata_field:
        return inventory_has(facts.surfaces, metadata, TruePdfRedactionSurfacePresence::present);
    case TruePdfRedactionSelectionKind::embedded_attachment:
        return inventory_has(facts.surfaces, attachments, TruePdfRedactionSurfacePresence::present);
    case TruePdfRedactionSelectionKind::hidden_content:
        return inventory_has(facts.surfaces, hidden, TruePdfRedactionSurfacePresence::present) &&
               inventory_has(facts.surfaces, streams, TruePdfRedactionSurfacePresence::present);
    }
    return false;
}

[[nodiscard]] bool valid_region(const TruePdfNormalizedRegion& region) noexcept {
    return std::isfinite(region.x) && std::isfinite(region.y) && std::isfinite(region.width) &&
           std::isfinite(region.height) && region.x >= 0.0 && region.y >= 0.0 && region.width > 0.0 &&
           region.height > 0.0 && region.x <= 1.0 && region.y <= 1.0 && region.width <= 1.0 &&
           region.height <= 1.0 && region.x + region.width <= 1.0 && region.y + region.height <= 1.0;
}

[[nodiscard]] OperationResult<bool> validate_request(const TruePdfRedactionRequest& request,
                                                     const TruePdfRedactionWriter& writer,
                                                     const TruePdfRedactionOutputVerifier& verifier,
                                                     const TruePdfRedactionOptions& options,
                                                     std::stop_token cancellation) {
    if (request.source_pdf_bytes.empty() ||
        request.source_pdf_bytes.size() > kTruePdfRedactionMaximumInputBytes) {
        return invalid_input("Source PDF is empty or exceeds the supported input size limit.");
    }
    if (!request.source_facts.structurally_valid || !valid_sha256(request.source_facts.source_sha256_hex) ||
        request.source_facts.page_count == 0U ||
        request.source_facts.page_count > kTruePdfRedactionMaximumPages) {
        return invalid_input("Source PDF preflight facts are missing, malformed, or outside supported bounds.");
    }
    if (request.source_facts.encrypted && !request.source_facts.decryption_authorized) {
        return permission_denied("Encrypted source requires explicit authorization to decrypt and modify.");
    }
    if (!request.source_facts.modification_permission_known || !request.source_facts.modification_allowed) {
        return permission_denied("Source PDF modification permission is unknown or not allowed.");
    }
    if (request.source_facts.digital_signature_count != 0U && !options.acknowledge_signature_invalidation) {
        return permission_denied("Redaction would invalidate existing digital signatures; explicit acknowledgement is required.");
    }
    if (options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kTruePdfRedactionMaximumOutputBytes) {
        return invalid_input("Output-size limit is outside the supported range.");
    }
    if (request.source_facts.surfaces.size() != kTruePdfRedactionMaximumSurfaces) {
        return unsupported("Source preflight must classify all supported PDF content surfaces.");
    }

    std::array<bool, kTruePdfRedactionMaximumSurfaces> seen_surfaces{};
    for (std::size_t index = 0U; index < request.source_facts.surfaces.size(); ++index) {
        if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto& item = request.source_facts.surfaces[index];
        if (!known_surface(item.surface) || item.presence == TruePdfRedactionSurfacePresence::unknown) {
            return unsupported("Every supported PDF surface must be explicitly classified as present or absent.");
        }
        const auto surface_index = static_cast<std::size_t>(item.surface);
        if (surface_index >= seen_surfaces.size() || seen_surfaces[surface_index]) {
            return invalid_input("Source surface inventory contains duplicate or invalid entries.");
        }
        seen_surfaces[surface_index] = true;
        if (item.presence == TruePdfRedactionSurfacePresence::absent && item.source_units != 0U) {
            return invalid_input("An absent source surface cannot report source units.");
        }
        if (item.presence == TruePdfRedactionSurfacePresence::present && item.source_units == 0U) {
            return invalid_input("A present source surface must report at least one inventoried unit.");
        }
        if (page_based_surface(item.surface) && item.presence == TruePdfRedactionSurfacePresence::present &&
            item.source_units != request.source_facts.page_count) {
            return unsupported("Page-based source evidence must inventory every page.");
        }
    }
    if (std::find(seen_surfaces.begin(), seen_surfaces.end(), false) != seen_surfaces.end()) {
        return unsupported("Source preflight omitted a supported PDF surface.");
    }

    if (request.selections.empty() || request.selections.size() > kTruePdfRedactionMaximumSelections) {
        return invalid_input("Select between one and the supported maximum number of redaction targets.");
    }
    std::set<std::string> selection_ids;
    std::set<std::string> evidence_ids;
    for (std::size_t index = 0U; index < request.selections.size(); ++index) {
        if ((index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto& selection = request.selections[index];
        if (!valid_safe_id(selection.id, kTruePdfRedactionMaximumSelectionIdBytes) ||
            !valid_safe_id(selection.selector_evidence_id, kTruePdfRedactionMaximumSelectionIdBytes) ||
            selection.selector_value.empty() ||
            selection.selector_value.size() > kTruePdfRedactionMaximumSelectorBytes ||
            selection.selector_value.find('\0') != std::string::npos || !known_kind(selection.kind) ||
            !selection_ids.insert(selection.id).second || !evidence_ids.insert(selection.selector_evidence_id).second) {
            return invalid_input("Redaction selection identifiers or selector evidence are malformed or duplicated.");
        }
        if (selection.page_number.has_value() &&
            (*selection.page_number == 0U || *selection.page_number > request.source_facts.page_count)) {
            return invalid_input("A selected page number is outside the source document.");
        }
        if (selection.region.has_value() &&
            (!selection.page_number.has_value() || !valid_region(*selection.region))) {
            return invalid_input("A selected region requires a valid page and normalized page bounds.");
        }
        if (selection.kind == TruePdfRedactionSelectionKind::image_region &&
            (!selection.region.has_value() || !selection.page_number.has_value())) {
            return invalid_input("Image redaction requires an explicit bounded page region.");
        }
        if (!required_source_surfaces_present(selection, request.source_facts)) {
            return unsupported("Selected content is not covered by the source preflight surface inventory.");
        }
    }

    if (!valid_safe_id(writer.capabilities.writer_id, kTruePdfRedactionMaximumSelectionIdBytes) ||
        !writer.write || !writer.capabilities.configured_for_local_only ||
        !writer.capabilities.performs_secure_content_removal ||
        !writer.capabilities.removes_selected_objects_from_reachability ||
        !writer.capabilities.rebuilds_affected_content_streams) {
        return unsupported("A locally configured writer with secure removal and stream-rebuild capabilities is required.");
    }
    if (writer.capabilities.supported_surfaces.size() != kTruePdfRedactionMaximumSurfaces) {
        return unsupported("The writer must declare support for every PDF surface checked by this operation.");
    }
    std::array<bool, kTruePdfRedactionMaximumSurfaces> writer_surfaces{};
    for (const auto surface : writer.capabilities.supported_surfaces) {
        if (!known_surface(surface)) {
            return invalid_input("Writer capability inventory contains an invalid surface.");
        }
        const auto surface_index = static_cast<std::size_t>(surface);
        if (writer_surfaces[surface_index]) {
            return invalid_input("Writer capability inventory contains duplicate surfaces.");
        }
        writer_surfaces[surface_index] = true;
    }
    if (std::find(writer_surfaces.begin(), writer_surfaces.end(), false) != writer_surfaces.end()) {
        return unsupported("Writer does not declare every supported PDF surface.");
    }
    for (const auto& selection : request.selections) {
        if (std::find(writer.capabilities.supported_selection_kinds.begin(),
                      writer.capabilities.supported_selection_kinds.end(), selection.kind) ==
            writer.capabilities.supported_selection_kinds.end()) {
            return unsupported("Writer does not declare support for a selected content kind.");
        }
    }
    if (!valid_safe_id(verifier.verifier_id, kTruePdfRedactionMaximumSelectionIdBytes) ||
        !verifier.verify || verifier.verifier_id == writer.capabilities.writer_id) {
        return unsupported("An independently identified local output verifier is required.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_verification(
    const TruePdfRedactionVerificationEvidence& evidence, const TruePdfRedactionRequest& request,
    const TruePdfRedactionWriter& writer, const TruePdfRedactionOutputVerifier& verifier,
    std::span<const std::byte> output_bytes) {
    if (!evidence.independent_of_writer || evidence.verifier_id != verifier.verifier_id ||
        evidence.verifier_id == writer.capabilities.writer_id ||
        !valid_sha256(evidence.source_sha256_hex) || !valid_sha256(evidence.output_sha256_hex) ||
        lowercase_hex(evidence.source_sha256_hex) != lowercase_hex(request.source_facts.source_sha256_hex) ||
        evidence.source_page_count != request.source_facts.page_count ||
        evidence.output_page_count != request.source_facts.page_count ||
        !evidence.source_pdf_structurally_valid || !evidence.output_pdf_structurally_valid ||
        evidence.source_encrypted != request.source_facts.encrypted ||
        evidence.source_decryption_authorized != request.source_facts.decryption_authorized ||
        evidence.source_modification_permission_known != request.source_facts.modification_permission_known ||
        evidence.source_modification_allowed != request.source_facts.modification_allowed ||
        evidence.source_digital_signature_count != request.source_facts.digital_signature_count ||
        evidence.output_digital_signature_count != 0U) {
        return verification_error();
    }

    if (evidence.output_coverage.size() != kTruePdfRedactionMaximumSurfaces) {
        return verification_error();
    }
    std::array<bool, kTruePdfRedactionMaximumSurfaces> coverage_seen{};
    for (const auto& coverage : evidence.output_coverage) {
        if (!known_surface(coverage.surface)) {
            return verification_error();
        }
        const auto surface_index = static_cast<std::size_t>(coverage.surface);
        if (coverage_seen[surface_index] || coverage.state != TruePdfRedactionCoverageState::complete ||
            coverage.output_units != coverage.examined_units) {
            return verification_error();
        }
        coverage_seen[surface_index] = true;
        if (page_based_surface(coverage.surface) && coverage.output_units != request.source_facts.page_count) {
            return verification_error();
        }
    }
    if (std::find(coverage_seen.begin(), coverage_seen.end(), false) != coverage_seen.end()) {
        return verification_error();
    }

    if (evidence.selection_checks.size() != request.selections.size() || !evidence.residual_findings.empty()) {
        return verification_error();
    }
    std::set<std::string> checked_ids;
    for (const auto& check : evidence.selection_checks) {
        if (!valid_safe_id(check.selection_id, kTruePdfRedactionMaximumSelectionIdBytes) ||
            !checked_ids.insert(check.selection_id).second || !check.exact_source_selection_confirmed ||
            !check.absent_from_output || !check.source_objects_unreachable_from_output ||
            !check.affected_content_streams_rebuilt) {
            return verification_error();
        }
        const auto requested = std::find_if(request.selections.begin(), request.selections.end(),
                                            [&check](const auto& selection) {
                                                return selection.id == check.selection_id;
                                            });
        if (requested == request.selections.end()) {
            return verification_error();
        }
        if (requested->region.has_value() &&
            (!check.rendered_region_check_performed || !check.rendered_region_sanitized)) {
            return verification_error();
        }
    }
    for (const auto& selection : request.selections) {
        if (!checked_ids.contains(selection.id)) {
            return verification_error();
        }
    }

    if (!valid_sha256(evidence.output_sha256_hex) || output_bytes.empty()) {
        return verification_error();
    }
    return true;
}

} // namespace

OperationResult<TruePdfRedactionReport> redact_pdf_true(
    const TruePdfRedactionRequest& request, const TruePdfRedactionWriter& writer,
    const TruePdfRedactionOutputVerifier& verifier, const TruePdfRedactionOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    const auto valid = validate_request(request, writer, verifier, options, cancellation);
    if (std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(valid);
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    std::vector<std::byte> output_bytes;
    try {
        auto writer_result = writer.write(request.source_pdf_bytes, request.selections, options, cancellation);
        if (std::holds_alternative<OperationError>(writer_result)) {
            return callback_error();
        }
        output_bytes = std::move(std::get<std::vector<std::byte>>(writer_result));
    } catch (const std::exception&) {
        return callback_error();
    } catch (...) {
        return callback_error();
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (output_bytes.empty() || output_bytes.size() > options.maximum_output_bytes) {
        return invalid_input("Writer output is empty or exceeds the configured output-size limit.");
    }

    OperationResult<TruePdfRedactionVerificationEvidence> verification_result = verification_error();
    try {
        verification_result = verifier.verify(request.source_pdf_bytes, output_bytes, request.source_facts,
                                              request.selections, cancellation);
    } catch (const std::exception&) {
        return callback_error();
    } catch (...) {
        return callback_error();
    }
    if (std::holds_alternative<OperationError>(verification_result)) {
        return verification_error();
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    const auto& evidence = std::get<TruePdfRedactionVerificationEvidence>(verification_result);
    const auto verified = validate_verification(evidence, request, writer, verifier, output_bytes);
    if (std::holds_alternative<OperationError>(verified)) {
        return std::get<OperationError>(verified);
    }

    TruePdfRedactionReport report;
    report.redacted_pdf_bytes = std::move(output_bytes);
    report.source_sha256_hex = lowercase_hex(evidence.source_sha256_hex);
    report.output_sha256_hex = lowercase_hex(evidence.output_sha256_hex);
    report.writer_id = writer.capabilities.writer_id;
    report.verifier_id = evidence.verifier_id;
    report.source_bytes = request.source_pdf_bytes.size();
    report.output_bytes = report.redacted_pdf_bytes.size();
    report.page_count = evidence.output_page_count;
    report.selection_count = request.selections.size();
    report.verified_surface_count = kTruePdfRedactionMaximumSurfaces;
    report.invalidated_source_signature_count = evidence.source_digital_signature_count;
    report.output_signature_count = evidence.output_digital_signature_count;
    report.all_declared_surfaces_complete = true;
    report.zero_residual_findings = true;
    report.all_selected_content_removed = true;
    report.source_data_mutated = false;
    report.limitations =
        "Verification is limited to the independent local verifier's declared checks on the exact byte spans. "
        "This core has no PDF parser, renderer, OCR engine, decryptor, or writer; it cannot preserve or create "
        "digital signatures and does not enforce PDF permissions.";
    return report;
}

std::string_view to_string(TruePdfRedactionSurface surface) noexcept {
    switch (surface) {
    case TruePdfRedactionSurface::rendered_page_appearance: return "rendered_page_appearance";
    case TruePdfRedactionSurface::extracted_text: return "extracted_text";
    case TruePdfRedactionSurface::hidden_text: return "hidden_text";
    case TruePdfRedactionSurface::annotations: return "annotations";
    case TruePdfRedactionSurface::metadata: return "metadata";
    case TruePdfRedactionSurface::embedded_attachments: return "embedded_attachments";
    case TruePdfRedactionSurface::content_streams: return "content_streams";
    }
    return "unknown";
}

std::string_view to_string(TruePdfRedactionSelectionKind kind) noexcept {
    switch (kind) {
    case TruePdfRedactionSelectionKind::text: return "text";
    case TruePdfRedactionSelectionKind::image_region: return "image_region";
    case TruePdfRedactionSelectionKind::annotation: return "annotation";
    case TruePdfRedactionSelectionKind::metadata_field: return "metadata_field";
    case TruePdfRedactionSelectionKind::embedded_attachment: return "embedded_attachment";
    case TruePdfRedactionSelectionKind::hidden_content: return "hidden_content";
    }
    return "unknown";
}

std::string_view to_string(TruePdfRedactionSurfacePresence presence) noexcept {
    switch (presence) {
    case TruePdfRedactionSurfacePresence::present: return "present";
    case TruePdfRedactionSurfacePresence::absent: return "absent";
    case TruePdfRedactionSurfacePresence::unknown: return "unknown";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
