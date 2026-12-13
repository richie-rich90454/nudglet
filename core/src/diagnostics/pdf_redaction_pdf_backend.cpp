// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_redaction_pdf_backend.h"

#include "nudglet/platform/private_temporary_workspace.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

std::atomic<std::uint64_t> g_request_sequence{};

[[nodiscard]] std::string request_id(std::string_view operation, std::uint32_t page_index = 0U) {
    const auto sequence = g_request_sequence.fetch_add(1U, std::memory_order_relaxed);
    return "pdf-redaction-" + std::string(operation) + "-" + std::to_string(page_index) + "-" +
           std::to_string(sequence);
}

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Local PDF redaction evidence extraction was cancelled."};
}

[[nodiscard]] bool is_cancelled(const OperationResult<workers::PdfiumDocumentInfo>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    return error != nullptr && error->code == OperationErrorCode::cancelled;
}

[[nodiscard]] bool is_cancelled(const OperationResult<workers::PdfiumPageText>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    return error != nullptr && error->code == OperationErrorCode::cancelled;
}

[[nodiscard]] bool is_cancelled(const OperationResult<workers::PdfiumRenderedPage>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    return error != nullptr && error->code == OperationErrorCode::cancelled;
}

[[nodiscard]] bool is_cancelled(const OperationResult<workers::TesseractOcrWorkerAvailability>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    return error != nullptr && error->code == OperationErrorCode::cancelled;
}

[[nodiscard]] bool is_cancelled(const OperationResult<SearchablePdfOcrPage>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    return error != nullptr && error->code == OperationErrorCode::cancelled;
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute()) return false;
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    return !error && absolute.lexically_normal() == path.lexically_normal();
}

[[nodiscard]] PdfSurfaceCoverage* find_coverage(PdfRedactionVerifierInput& input,
                                                PdfRedactionSurface surface) {
    const auto found = std::find_if(input.coverage.begin(), input.coverage.end(), [surface](const auto& item) {
        return item.surface == surface;
    });
    return found == input.coverage.end() ? nullptr : &*found;
}

void add_coverage(PdfRedactionVerifierInput& input, PdfRedactionSurface surface, PdfCoverageState state,
                  std::size_t expected, std::size_t examined) {
    input.coverage.push_back({surface, state, expected, examined});
}

void replace_coverage(PdfRedactionVerifierInput& input, const PdfSurfaceCoverage& replacement) {
    if (auto* coverage = find_coverage(input, replacement.surface)) *coverage = replacement;
    else input.coverage.push_back(replacement);
}

[[nodiscard]] OperationResult<std::vector<std::byte>> read_bounded_pdf_snapshot(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status)) {
        return OperationError{OperationErrorCode::unsupported,
                              "qpdf could not read a regular local source snapshot."};
    }
    const auto byte_count = std::filesystem::file_size(path, error);
    if (error || byte_count == 0U || byte_count > maximum_bytes ||
        byte_count > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max())) {
        return OperationError{OperationErrorCode::unsupported,
                              "The source exceeds the bounded qpdf evidence snapshot limit."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return OperationError{OperationErrorCode::io_error,
                              "The bounded qpdf source snapshot could not be opened."};
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(byte_count));
    std::size_t offset = 0U;
    constexpr std::size_t chunk_bytes = 64U << 10U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) return cancelled();
        const auto chunk = std::min(chunk_bytes, bytes.size() - offset);
        input.read(reinterpret_cast<char*>(bytes.data() + offset), static_cast<std::streamsize>(chunk));
        if (input.gcount() != static_cast<std::streamsize>(chunk)) {
            return OperationError{OperationErrorCode::io_error,
                                  "The bounded qpdf source snapshot changed or could not be read completely."};
        }
        offset += chunk;
    }
    const bool complete = input.peek() == std::char_traits<char>::eof();
    if (!complete) {
        return OperationError{OperationErrorCode::io_error,
                              "The bounded qpdf source snapshot changed or could not be read completely."};
    }
    if (cancellation.stop_requested()) return cancelled();
    return bytes;
}

[[nodiscard]] OperationResult<bool> source_matches_snapshot(
    const std::filesystem::path& path, std::span<const std::byte> snapshot,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status)) return false;
    if (std::filesystem::file_size(path, error) != snapshot.size() || error) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::array<std::byte, 64U << 10U> chunk{};
    std::size_t offset = 0U;
    while (offset < snapshot.size()) {
        if (cancellation.stop_requested()) return cancelled();
        const auto length = std::min(chunk.size(), snapshot.size() - offset);
        input.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(length));
        if (input.gcount() != static_cast<std::streamsize>(length) ||
            !std::equal(chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(length),
                        snapshot.begin() + static_cast<std::ptrdiff_t>(offset))) return false;
        offset += length;
    }
    return input.peek() == std::char_traits<char>::eof();
}

void fail_qpdf_surface_coverage(PdfRedactionVerifierInput& input, std::size_t page_count) {
    replace_coverage(input, {PdfRedactionSurface::hidden_text, PdfCoverageState::failed, page_count, 0U});
    replace_coverage(input, {PdfRedactionSurface::metadata, PdfCoverageState::failed, 0U, 0U});
    replace_coverage(input, {PdfRedactionSurface::annotations, PdfCoverageState::failed, 0U, 0U});
    replace_coverage(input, {PdfRedactionSurface::embedded_attachments, PdfCoverageState::failed, 0U, 0U});
    replace_coverage(input, {PdfRedactionSurface::content_streams, PdfCoverageState::failed, 0U, 0U});
}

[[nodiscard]] bool append_evidence(PdfRedactionVerifierInput& input, PdfRedactionSurface surface,
                                   PdfEvidenceRepresentation representation,
                                   std::uint32_t page_number, std::string content,
                                   std::size_t maximum_records, std::size_t maximum_bytes,
                                   std::size_t& accumulated_bytes) {
    if (content.empty()) return true;
    if (content.size() > kPdfRedactionVerifierMaximumEvidenceRecordBytes ||
        input.evidence.size() >= maximum_records || content.size() > maximum_bytes - accumulated_bytes) {
        return false;
    }
    accumulated_bytes += content.size();
    input.evidence.push_back({surface, representation, page_number, std::move(content)});
    return true;
}

struct AttachmentCollection {
    PdfEmbeddedAttachmentInventory inventory;
    bool was_cancelled{};
};

// Reads only descriptor values from a file specification. Payload bytes are never requested,
// decoded, or copied; an embedded file stream is recorded by presence, size, and filter names.
void describe_embedded_file(const QPDFObjectHandle& file_spec, PdfEmbeddedAttachment& attachment) {
    const auto embedded = file_spec.getKey("/EF");
    if (embedded.isNull()) return;
    if (!embedded.isDictionary()) {
        attachment.malformed = true;
        return;
    }
    auto stream = embedded.getKey("/F");
    if (stream.isNull()) stream = embedded.getKey("/UF");
    if (stream.isNull()) return;
    if (!stream.isStream()) {
        attachment.malformed = true;
        return;
    }
    attachment.stream_payload_present = true;
    const auto dictionary = stream.getDict();
    const auto declared = dictionary.getKey("/Params").getKeyIfDict("/Size");
    if (declared.isInteger()) {
        const auto value = declared.getIntValue();
        if (value >= 0) attachment.declared_size = static_cast<std::uint64_t>(value);
    }
    const auto filter = dictionary.getKey("/Filter");
    if (filter.isName()) {
        const auto name = filter.getName();
        if (name.size() > kPdfRedactionVerifierMaximumAttachmentFilterNameBytes)
            attachment.filter_names_truncated = true;
        else
            attachment.filter_names.push_back(name);
    } else if (filter.isArray()) {
        const int count = filter.getArrayNItems();
        for (int index = 0; index < count; ++index) {
            if (attachment.filter_names.size() >= kPdfRedactionVerifierMaximumAttachmentFilterNames) {
                attachment.filter_names_truncated = true;
                break;
            }
            const auto item = filter.getArrayItem(index);
            if (!item.isName()) {
                attachment.filter_names_truncated = true;
                continue;
            }
            const auto name = item.getName();
            if (name.size() > kPdfRedactionVerifierMaximumAttachmentFilterNameBytes) {
                attachment.filter_names_truncated = true;
                continue;
            }
            attachment.filter_names.push_back(name);
        }
    } else if (!filter.isNull()) {
        attachment.filter_names_truncated = true;
    }
}

[[nodiscard]] std::string filespec_attachment_name(const QPDFObjectHandle& file_spec) {
    for (const auto* key : {"/UF", "/F", "/Desc"}) {
        const auto value = file_spec.getKey(key);
        if (value.isString()) return value.getUTF8Value();
    }
    return {};
}

struct AttachmentWalk {
    PdfEmbeddedAttachmentInventory& inventory;
    std::stop_token cancellation;
    std::set<std::string>& name_tree_keys;
    std::size_t nodes{};
    bool complete{true};
    bool cancelled{false};

    void walk(const QPDFObjectHandle& node, std::size_t depth) {
        if (cancelled) return;
        if (cancellation.stop_requested()) {
            cancelled = true;
            return;
        }
        if (node.isNull()) return;
        inventory.name_tree_depth = std::max(inventory.name_tree_depth, depth);
        if (depth > kPdfRedactionVerifierMaximumAttachmentNameTreeDepth) {
            inventory.name_tree_depth = kPdfRedactionVerifierMaximumAttachmentNameTreeDepth + 1U;
            complete = false;
            return;
        }
        if (++nodes > 50'000U) {
            complete = false;
            return;
        }
        if (!node.isDictionary()) {
            inventory.malformed_tree = true;
            complete = false;
            return;
        }
        const auto names = node.getKey("/Names");
        const auto kids = node.getKey("/Kids");
        if (names.isNull() && kids.isNull()) {
            inventory.malformed_tree = true;
            complete = false;
            return;
        }
        if (!names.isNull()) {
            if (!names.isArray() || (names.getArrayNItems() & 1) != 0) {
                inventory.malformed_tree = true;
                complete = false;
            } else {
                const int count = names.getArrayNItems();
                for (int index = 0; index < count; index += 2) {
                    if (cancellation.stop_requested()) {
                        cancelled = true;
                        return;
                    }
                    if (inventory.attachments.size() >= kPdfRedactionVerifierMaximumAttachments) {
                        complete = false;
                        break;
                    }
                    const auto key = names.getArrayItem(index);
                    const auto file_spec = names.getArrayItem(index + 1);
                    if (!key.isString() || !file_spec.isDictionary()) {
                        inventory.malformed_tree = true;
                        complete = false;
                        continue;
                    }
                    PdfEmbeddedAttachment attachment;
                    attachment.source = PdfEmbeddedAttachmentSource::name_tree;
                    const auto name = key.getUTF8Value();
                    if (name.size() > kPdfRedactionVerifierMaximumAttachmentNameBytes) {
                        attachment.name_over_limit = true;
                    } else {
                        attachment.name = name;
                        if (!name_tree_keys.insert(attachment.name).second)
                            inventory.duplicate_name_keys = true;
                    }
                    describe_embedded_file(file_spec, attachment);
                    inventory.attachments.push_back(std::move(attachment));
                }
            }
        }
        if (!kids.isNull()) {
            if (!kids.isArray()) {
                inventory.malformed_tree = true;
                complete = false;
                return;
            }
            const int count = kids.getArrayNItems();
            for (int index = 0; index < count; ++index) {
                if (cancelled) return;
                walk(kids.getArrayItem(index), depth + 1U);
            }
        }
    }
};

[[nodiscard]] bool collect_attachment_annotations(
    QPDF& pdf, const TruePdfRedactionQpdfBackendOptions& options,
    PdfEmbeddedAttachmentInventory& inventory, std::stop_token cancellation, bool& was_cancelled) {
    const auto pages = QPDFPageDocumentHelper::get(pdf).getAllPages();
    const std::size_t page_limit = std::min(
        {pages.size(), static_cast<std::size_t>(options.pdfium.maximum_pages),
         kTruePdfRedactionQpdfMaximumPages});
    bool complete = pages.size() <= page_limit;
    std::size_t annotations = 0U;
    for (std::size_t page_index = 0U; page_index < page_limit; ++page_index) {
        if (cancellation.stop_requested()) {
            was_cancelled = true;
            return false;
        }
        const auto annots = pages[page_index].getObjectHandle().getKey("/Annots");
        if (annots.isNull()) continue;
        if (!annots.isArray()) {
            inventory.malformed_tree = true;
            complete = false;
            continue;
        }
        const int count = annots.getArrayNItems();
        for (int index = 0; index < count; ++index) {
            if (cancellation.stop_requested()) {
                was_cancelled = true;
                return false;
            }
            if (++annotations > options.maximum_objects) {
                complete = false;
                break;
            }
            const auto annotation = annots.getArrayItem(index);
            if (!annotation.isDictionary()) continue;
            if (!annotation.getKey("/Subtype").isNameAndEquals("/FileAttachment")) continue;
            if (inventory.attachments.size() >= kPdfRedactionVerifierMaximumAttachments) {
                complete = false;
                break;
            }
            const auto file_spec = annotation.getKey("/FS");
            if (!file_spec.isDictionary()) {
                inventory.malformed_tree = true;
                complete = false;
                continue;
            }
            PdfEmbeddedAttachment attachment;
            attachment.source = PdfEmbeddedAttachmentSource::file_attachment_annotation;
            const auto name = filespec_attachment_name(file_spec);
            if (name.size() > kPdfRedactionVerifierMaximumAttachmentNameBytes)
                attachment.name_over_limit = true;
            else
                attachment.name = name;
            describe_embedded_file(file_spec, attachment);
            inventory.attachments.push_back(std::move(attachment));
        }
    }
    return complete;
}

// Enumerates attachment descriptors from the /Names /EmbeddedFiles name tree and file attachment
// annotations. A parse failure, warning, bound hit, or malformed node leaves enumeration incomplete
// so the verifier reports partial attachment coverage instead of a clear result.
[[nodiscard]] AttachmentCollection collect_embedded_attachments(
    std::span<const std::byte> snapshot, const TruePdfRedactionQpdfBackendOptions& options,
    std::stop_token cancellation) {
    AttachmentCollection result;
    auto& inventory = result.inventory;
    inventory.reported = true;
    if (cancellation.stop_requested()) {
        result.was_cancelled = true;
        return result;
    }
    QPDF pdf;
    try {
        pdf.setSuppressWarnings(true);
        pdf.setMaxWarnings(1'000U);
        pdf.setAttemptRecovery(false);
        const auto* data = reinterpret_cast<const char*>(snapshot.data());
        const char* password =
            options.decryption_password.empty() ? nullptr : options.decryption_password.c_str();
        pdf.processMemoryFile("Nudglet local PDF attachment inventory", data, snapshot.size(), password);
        const auto object_count = pdf.getObjectCount();
        if (object_count < 0 || static_cast<std::size_t>(object_count) > options.maximum_objects) {
            inventory.enumeration_complete = false;
            return result;
        }
        const auto root = pdf.getRoot();
        if (!root.isDictionary()) {
            inventory.malformed_tree = true;
            return result;
        }
        const auto names = root.getKey("/Names");
        if (!names.isNull() && !names.isDictionary()) inventory.malformed_tree = true;
        std::set<std::string> name_tree_keys;
        AttachmentWalk walk{inventory, cancellation, name_tree_keys};
        const auto tree = names.getKeyIfDict("/EmbeddedFiles");
        if (!tree.isNull()) walk.walk(tree, 0U);
        if (walk.cancelled) {
            result.was_cancelled = true;
            return result;
        }
        inventory.enumeration_complete =
            walk.complete && !inventory.malformed_tree && pdf.getWarnings().empty();
        bool annotations_cancelled = false;
        const bool annotations_complete = collect_attachment_annotations(
            pdf, options, inventory, cancellation, annotations_cancelled);
        if (annotations_cancelled) {
            result.was_cancelled = true;
            return result;
        }
        inventory.enumeration_complete = inventory.enumeration_complete && annotations_complete;
    } catch (...) {
        if (cancellation.stop_requested()) {
            result.was_cancelled = true;
            return result;
        }
        inventory.enumeration_complete = false;
        inventory.malformed_tree = true;
    }
    return result;
}

[[nodiscard]] bool valid_ocr_options(const PdfRedactionPdfBackendOcrOptions& options,
                                     std::uint32_t pdfium_max_dpi) {
    if (!valid_path(options.tessdata_directory) || !valid_path(options.private_temporary_root) ||
        options.selected_languages.empty() ||
        options.selected_languages.size() > workers::kTesseractOcrWorkerMaximumLanguages ||
        options.dpi < workers::kPdfiumWorkerMinimumDpi || options.dpi > pdfium_max_dpi) {
        return false;
    }
    for (std::size_t index = 0U; index < options.selected_languages.size(); ++index) {
        const auto& language = options.selected_languages[index];
        if (language.empty() || language.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes ||
            !std::all_of(language.begin(), language.end(), [](char character) {
                const auto byte = static_cast<unsigned char>(character);
                return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                       (byte >= '0' && byte <= '9') || byte == '_' || byte == '-';
            }) || std::find(options.selected_languages.begin(), options.selected_languages.begin() +
                              static_cast<std::ptrdiff_t>(index), language) !=
                     options.selected_languages.begin() + static_cast<std::ptrdiff_t>(index)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string join_ocr_text(const SearchablePdfOcrPage& page) {
    std::string text;
    for (const auto& block : page.blocks) {
        if (block.text.empty()) continue;
        if (!text.empty()) text.push_back('\n');
        text.append(block.text);
    }
    return text;
}

[[nodiscard]] bool is_complete_ocr_page(const SearchablePdfOcrPage& page) noexcept {
    return page.state == SearchablePdfOcrPageState::complete ||
           page.state == SearchablePdfOcrPageState::no_text;
}

[[nodiscard]] OperationResult<PdfRedactionPdfBackendReport> finalize_report(
    PdfRedactionVerifierInput input, PdfRedactionPdfBackendReport report,
    const PdfRedactionPdfBackendOptions& options, std::stop_token cancellation) {
    PdfRedactionVerifierOptions verifier_options;
    verifier_options.maximum_evidence_records = options.maximum_evidence_records;
    verifier_options.maximum_evidence_bytes = options.maximum_evidence_bytes;
    const auto verification = verify_pdf_redaction_evidence(input, verifier_options, cancellation);
    if (const auto* result = std::get_if<PdfRedactionVerificationReport>(&verification)) {
        report.verification = *result;
    } else {
        const auto& error = std::get<OperationError>(verification);
        if (error.code == OperationErrorCode::cancelled) return error;
        report.verification.status = PdfRedactionVerificationStatus::incomplete_evidence;
        report.verification.document_id = input.document.document_id;
        report.verification.scope_notice =
            "PDF evidence extraction did not produce a valid verification report; no redaction proof is implied.";
        report.limitations.push_back(
            "The collected PDF evidence exceeded verifier validation limits and remains inconclusive.");
    }
    return report;
}

} // namespace

OperationResult<PdfRedactionPdfBackendReport> verify_pdf_file_redaction_evidence(
    const std::filesystem::path& input_pdf, std::string document_id,
    const std::vector<PdfRedactionTarget>& targets,
    const PdfRedactionPdfBackendOptions& options,
    const PdfRedactionPdfBackendProvider* provider,
    std::stop_token cancellation) {
    if (!valid_path(input_pdf) || options.maximum_pages == 0U ||
        options.maximum_pages > kPdfRedactionPdfBackendMaximumPages ||
        options.maximum_pages > workers::kPdfiumWorkerMaximumPages ||
        options.maximum_page_text_bytes == 0U ||
        options.maximum_page_text_bytes > kPdfRedactionPdfBackendMaximumPageTextBytes ||
        options.maximum_evidence_bytes == 0U ||
        options.maximum_evidence_bytes > kPdfRedactionVerifierMaximumEvidenceBytes ||
        options.maximum_evidence_records == 0U ||
        options.maximum_evidence_records > kPdfRedactionVerifierMaximumEvidenceRecords) {
        return invalid("PDF extraction path or configured evidence bounds are outside supported limits.");
    }
    if (options.ocr && !valid_ocr_options(*options.ocr, workers::kPdfiumWorkerMaximumDpi)) {
        return invalid("Optional PDF OCR requires explicit local paths, languages, and bounded rendering settings.");
    }
    if (targets.empty() || targets.size() > kPdfRedactionVerifierMaximumTargets) {
        return invalid("PDF redaction target count is outside the supported bounds.");
    }
    std::size_t target_bytes = 0U;
    for (const auto& target : targets) {
        if (target.id.size() > 80U || target.value.size() > kPdfRedactionVerifierMaximumTargetBytes ||
            target.value.size() > kPdfRedactionVerifierMaximumTotalTargetBytes - target_bytes) {
            return invalid("PDF redaction targets exceed the supported byte limits.");
        }
        target_bytes += target.value.size();
    }
    if (cancellation.stop_requested()) return cancelled();

    PdfRedactionVerifierInput target_validation;
    target_validation.document.document_id = document_id;
    target_validation.targets = targets;
    const auto valid_targets = verify_pdf_redaction_evidence(target_validation, {}, cancellation);
    if (const auto* error = std::get_if<OperationError>(&valid_targets)) return *error;

    nudglet::workers::PdfiumWorkerClientOptions pdfium_options = options.pdfium;
    pdfium_options.maximum_pages = static_cast<std::uint32_t>(
        std::min<std::size_t>(pdfium_options.maximum_pages, options.maximum_pages));
    pdfium_options.maximum_text_bytes = std::min(pdfium_options.maximum_text_bytes,
                                                  options.maximum_page_text_bytes);
    if (pdfium_options.maximum_pages == 0U || pdfium_options.maximum_text_bytes == 0U) {
        return invalid("PDFium page and text limits must be nonzero.");
    }
    auto qpdf_options = options.qpdf;
    qpdf_options.maximum_input_bytes = std::min(qpdf_options.maximum_input_bytes,
                                                 pdfium_options.maximum_input_bytes);
    qpdf_options.pdfium.maximum_pages = static_cast<std::uint32_t>(
        std::min<std::size_t>({qpdf_options.pdfium.maximum_pages, options.maximum_pages,
                               kTruePdfRedactionQpdfMaximumPages}));
    nudglet::workers::PdfiumWorkerClient default_pdfium(pdfium_options);
    const auto inspect = [&](const std::filesystem::path& path, std::string id, std::stop_token stop) {
        if (provider != nullptr && provider->inspect) return provider->inspect(path, std::move(id), stop);
        return default_pdfium.inspect_document(path, std::move(id), stop);
    };
    const auto extract = [&](const std::filesystem::path& path, std::uint32_t page, std::string id,
                             std::stop_token stop) {
        if (provider != nullptr && provider->extract_page_text)
            return provider->extract_page_text(path, page, std::move(id), stop);
        return default_pdfium.extract_page_text(path, page, std::move(id), stop);
    };
    const auto render = [&](const std::filesystem::path& path, std::uint32_t page, std::uint32_t dpi,
                            const std::filesystem::path& artifact, std::string id, std::stop_token stop) {
        if (provider != nullptr && provider->render_page_rgb24)
            return provider->render_page_rgb24(path, page, dpi, artifact, std::move(id), stop);
        return default_pdfium.render_page_rgb24(path, page, dpi, artifact, std::move(id), stop);
    };

    PdfRedactionVerifierInput verifier_input;
    verifier_input.document.document_id = std::move(document_id);
    verifier_input.targets = targets;
    PdfRedactionPdfBackendReport report;
    report.page_count_cross_checked = true;
    report.input_size_cross_checked = true;
    std::optional<std::vector<std::byte>> qpdf_source_snapshot;
    auto source_snapshot = read_bounded_pdf_snapshot(input_pdf, qpdf_options.maximum_input_bytes, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_snapshot)) {
        if (error->code == OperationErrorCode::cancelled) return *error;
        report.limitations.push_back(
            "qpdf evidence is unavailable because a bounded source snapshot could not be read.");
    } else {
        qpdf_source_snapshot.emplace(std::get<std::vector<std::byte>>(std::move(source_snapshot)));
    }

    if (qpdf_source_snapshot) {
        auto attachments = collect_embedded_attachments(*qpdf_source_snapshot, qpdf_options, cancellation);
        if (attachments.was_cancelled) return cancelled();
        verifier_input.attachments = std::move(attachments.inventory);
    } else {
        // Without the bounded snapshot the attachment inventory cannot be enumerated, so the
        // embedded-attachment surface must stay incomplete rather than appear clear.
        verifier_input.attachments.reported = true;
        verifier_input.attachments.enumeration_complete = false;
        verifier_input.attachments.malformed_tree = true;
        report.limitations.push_back(
            "Embedded attachment descriptors could not be enumerated without a bounded source snapshot.");
    }

    auto inspected = inspect(input_pdf, request_id("inspect"), cancellation);
    if (const auto* error = std::get_if<OperationError>(&inspected)) {
        if (error->code == OperationErrorCode::cancelled) return *error;
        if (error->code == OperationErrorCode::invalid_input || error->code == OperationErrorCode::permission_denied)
            return *error;
        report.page_count_cross_checked = false;
        report.input_size_cross_checked = false;
        add_coverage(verifier_input, PdfRedactionSurface::extracted_text, PdfCoverageState::failed, 0U, 0U);
        add_coverage(verifier_input, PdfRedactionSurface::rendered_page_ocr,
                     options.ocr ? PdfCoverageState::failed : PdfCoverageState::unsupported, 0U, 0U);
        fail_qpdf_surface_coverage(verifier_input, 0U);
        report.limitations.push_back(
            "The isolated PDFium worker could not inspect this file; no PDF surface was considered clear.");
        if (options.ocr) {
            report.limitations.push_back("Rendered-page OCR was requested but could not start without PDF page geometry.");
        }
        return finalize_report(std::move(verifier_input), std::move(report), options, cancellation);
    }

    const auto& document_info = std::get<workers::PdfiumDocumentInfo>(inspected);
    if (document_info.page_count == 0U || document_info.page_count > options.maximum_pages ||
        document_info.pages.size() != document_info.page_count ||
        document_info.input_bytes > pdfium_options.maximum_input_bytes) {
        report.page_count = std::min<std::size_t>(document_info.page_count,
                                                  kPdfRedactionVerifierMaximumPages);
        report.source_bytes = document_info.input_bytes;
        report.page_count_cross_checked = false;
        report.input_size_cross_checked = false;
        if (document_info.page_count > 0U &&
            document_info.page_count <= kPdfRedactionVerifierMaximumPages) {
            verifier_input.document.page_count = document_info.page_count;
        }
        const auto expected = verifier_input.document.page_count.value_or(0U);
        add_coverage(verifier_input, PdfRedactionSurface::extracted_text, PdfCoverageState::failed,
                     expected, 0U);
        add_coverage(verifier_input, PdfRedactionSurface::rendered_page_ocr,
                     options.ocr ? PdfCoverageState::failed : PdfCoverageState::unsupported,
                     expected, 0U);
        fail_qpdf_surface_coverage(verifier_input, expected);
        report.limitations.push_back(
            "PDFium document metadata exceeded or contradicted configured bounds; no PDF surface was considered clear.");
        return finalize_report(std::move(verifier_input), std::move(report), options, cancellation);
    }
    report.page_count = document_info.page_count;
    report.source_bytes = document_info.input_bytes;
    verifier_input.document.page_count = document_info.page_count;

    bool text_complete = true;
    std::size_t text_examined = 0U;
    bool ocr_complete = options.ocr.has_value();
    std::size_t ocr_examined = 0U;
    bool evidence_limit_reached = false;
    std::size_t evidence_bytes = 0U;
    PdfCoverageState text_state = PdfCoverageState::complete;
    PdfCoverageState ocr_state = options.ocr ? PdfCoverageState::complete : PdfCoverageState::unsupported;

    std::optional<platform::PrivateTemporaryWorkspace> temporary_workspace;
    std::optional<workers::TesseractOcrWorkerClient> ocr_client;
    bool ocr_ready = false;
    if (options.ocr) {
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(options.ocr->private_temporary_root);
        if (std::holds_alternative<OperationError>(workspace_result)) {
            ocr_complete = false;
            ocr_state = PdfCoverageState::failed;
            report.limitations.push_back(
                "A private temporary workspace could not be prepared; rendered-page OCR remains inconclusive.");
        } else {
            temporary_workspace.emplace(std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result)));
            ocr_client.emplace(options.ocr->worker);
            auto availability = ocr_client->list_installed_languages(options.ocr->tessdata_directory,
                                                                      request_id("languages"), cancellation);
            if (is_cancelled(availability)) return std::get<OperationError>(availability);
            if (const auto* available = std::get_if<workers::TesseractOcrWorkerAvailability>(&availability)) {
                const bool languages_present = available->tessdata_directory_available &&
                    std::all_of(options.ocr->selected_languages.begin(), options.ocr->selected_languages.end(),
                                [&](const std::string& language) {
                                    return std::binary_search(available->installed_languages.begin(),
                                                              available->installed_languages.end(), language);
                                });
                if (languages_present) {
                    ocr_ready = true;
                } else {
                    ocr_complete = false;
                    ocr_state = PdfCoverageState::failed;
                    report.limitations.push_back(
                        "One or more explicitly selected local OCR languages are unavailable; OCR is incomplete.");
                }
            } else {
                ocr_complete = false;
                ocr_state = PdfCoverageState::failed;
                report.limitations.push_back(
                    "The local OCR worker or tessdata directory is unavailable; OCR is incomplete.");
            }
        }
    }

    for (std::uint32_t page_index = 0U; page_index < document_info.page_count; ++page_index) {
        if (cancellation.stop_requested()) return cancelled();

        if (!evidence_limit_reached) {
            auto extracted = extract(input_pdf, page_index, request_id("text", page_index), cancellation);
            if (is_cancelled(extracted)) return std::get<OperationError>(extracted);
            if (const auto* page_text = std::get_if<workers::PdfiumPageText>(&extracted)) {
                const bool page_index_matches = page_text->page_index == page_index;
                const bool page_count_matches = page_text->page_count == document_info.page_count;
                const bool input_size_matches = page_text->input_bytes == document_info.input_bytes;
                const bool text_within_bound = page_text->text_utf8.size() <= options.maximum_page_text_bytes;
                if (!page_index_matches || !text_within_bound) {
                    text_complete = false;
                    text_state = PdfCoverageState::failed;
                    report.page_count_cross_checked = report.page_count_cross_checked && page_count_matches;
                    report.input_size_cross_checked = report.input_size_cross_checked && input_size_matches;
                    report.limitations.push_back(
                        "PDFium returned an unexpected page or oversized text result; extracted-text coverage is incomplete.");
                } else {
                    ++text_examined;
                    if (!page_count_matches || !input_size_matches) {
                        text_complete = false;
                        text_state = PdfCoverageState::failed;
                        report.page_count_cross_checked = report.page_count_cross_checked && page_count_matches;
                        report.input_size_cross_checked = report.input_size_cross_checked && input_size_matches;
                        report.limitations.push_back(
                            "PDFium page count or input size changed during extraction; evidence remains inconclusive.");
                    }
                    if (page_text->truncated) {
                        text_complete = false;
                        if (text_state == PdfCoverageState::complete) text_state = PdfCoverageState::partial;
                        report.limitations.push_back(
                            "At least one page's embedded text was truncated by the configured local extraction limit.");
                    }
                    if (!append_evidence(verifier_input, PdfRedactionSurface::extracted_text,
                                         PdfEvidenceRepresentation::extracted_text, page_index + 1U,
                                         page_text->text_utf8, options.maximum_evidence_records,
                                         options.maximum_evidence_bytes, evidence_bytes)) {
                        evidence_limit_reached = true;
                        text_complete = false;
                        text_state = PdfCoverageState::partial;
                        report.limitations.push_back(
                            "The configured evidence record or byte limit was reached; later PDF pages were not fully collected.");
                    }
                }
            } else {
                text_complete = false;
                text_state = PdfCoverageState::failed;
                report.page_count_cross_checked = false;
                report.input_size_cross_checked = false;
                report.limitations.push_back(
                    "PDFium could not extract at least one page; embedded-text coverage is incomplete.");
            }
        }

        if (options.ocr && ocr_ready && ocr_client && temporary_workspace) {
            auto render_path_result = temporary_workspace->allocate_file_path(platform::TemporaryArtifactKind::opaque);
            if (std::holds_alternative<OperationError>(render_path_result)) {
                ocr_complete = false;
                ocr_state = PdfCoverageState::failed;
                report.limitations.push_back(
                    "A private page-render artifact could not be allocated; OCR coverage is incomplete.");
                continue;
            }
            const auto render_path = std::get<std::filesystem::path>(std::move(render_path_result));
            auto rendered = render(input_pdf, page_index, options.ocr->dpi, render_path,
                                   request_id("render", page_index), cancellation);
            if (is_cancelled(rendered)) return std::get<OperationError>(rendered);
            const auto* rendered_page = std::get_if<workers::PdfiumRenderedPage>(&rendered);
            if (rendered_page == nullptr || rendered_page->page_index != page_index ||
                rendered_page->page_count != document_info.page_count) {
                ocr_complete = false;
                ocr_state = PdfCoverageState::failed;
                report.page_count_cross_checked = false;
                report.limitations.push_back(
                    "PDFium could not render a page with matching document metadata; rendered OCR is incomplete.");
                continue;
            }
            const auto geometry = document_info.pages[page_index];
            SearchablePdfPageGeometry page_geometry{geometry.width_points, geometry.height_points, 0U};
            auto recognized = ocr_client->recognize_rgb24_page(
                rendered_page->artifact_path, rendered_page->width_pixels, rendered_page->height_pixels,
                rendered_page->row_stride_bytes, options.ocr->dpi, options.ocr->tessdata_directory,
                page_geometry, options.ocr->selected_languages, request_id("ocr", page_index), {}, cancellation);
            if (is_cancelled(recognized)) return std::get<OperationError>(recognized);
            std::error_code cleanup_error;
            const bool render_removed = std::filesystem::remove(render_path, cleanup_error) && !cleanup_error;
            if (!render_removed) {
                ocr_complete = false;
                ocr_state = PdfCoverageState::failed;
                report.limitations.push_back(
                    "A private rendered-page artifact could not be removed immediately; OCR coverage is incomplete.");
            }
            if (const auto* ocr_page = std::get_if<SearchablePdfOcrPage>(&recognized)) {
                ++ocr_examined;
                if (!is_complete_ocr_page(*ocr_page)) {
                    ocr_complete = false;
                    ocr_state = PdfCoverageState::partial;
                    report.limitations.push_back(
                        "At least one rendered page produced partial OCR; rendered-page evidence is inconclusive.");
                }
                auto text = join_ocr_text(*ocr_page);
                if (!append_evidence(verifier_input, PdfRedactionSurface::rendered_page_ocr,
                                     PdfEvidenceRepresentation::ocr_text, page_index + 1U, std::move(text),
                                     options.maximum_evidence_records, options.maximum_evidence_bytes,
                                     evidence_bytes)) {
                    ocr_complete = false;
                    ocr_state = PdfCoverageState::partial;
                    report.limitations.push_back(
                        "The configured evidence limit truncated rendered OCR coverage.");
                }
            } else {
                ocr_complete = false;
                ocr_state = PdfCoverageState::failed;
                report.limitations.push_back(
                    "Local OCR could not recognize at least one rendered page; rendered-page coverage is incomplete.");
            }
        }
    }

    if (qpdf_source_snapshot) {
        auto unchanged = source_matches_snapshot(input_pdf, *qpdf_source_snapshot, cancellation);
        if (const auto* error = std::get_if<OperationError>(&unchanged)) {
            if (error->code == OperationErrorCode::cancelled) return *error;
            report.limitations.push_back(
                "The PDF source could not be re-read after worker extraction; qpdf surfaces remain incomplete.");
            fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
        } else {
            const bool same_snapshot = std::get<bool>(unchanged) &&
                                       qpdf_source_snapshot->size() == document_info.input_bytes;
            if (!same_snapshot) {
                report.page_count_cross_checked = false;
                report.input_size_cross_checked = false;
                text_complete = false;
                text_state = PdfCoverageState::failed;
                // The attachment inventory came from the pre-change snapshot and no longer
                // describes the current source with confidence.
                verifier_input.attachments.enumeration_complete = false;
                if (options.ocr) {
                    ocr_complete = false;
                    ocr_state = PdfCoverageState::failed;
                }
                report.limitations.push_back(
                    "The source bytes changed during isolated worker extraction; PDF evidence remains inconclusive.");
                fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
            } else if (qpdf_options.pdfium.maximum_pages < document_info.page_count) {
                report.limitations.push_back(
                    "The qpdf page bound is below the PDFium page count; qpdf surfaces remain incomplete.");
                fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
            } else {
                const auto remaining_records = options.maximum_evidence_records - verifier_input.evidence.size();
                const auto remaining_bytes = options.maximum_evidence_bytes - evidence_bytes;
                if (remaining_records == 0U || remaining_bytes == 0U) {
                    report.limitations.push_back(
                        "The configured evidence limits left no room for qpdf metadata, annotation, attachment, or hidden-text evidence.");
                    fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
                } else {
                    auto qpdf_evidence = inspect_true_pdf_redaction_evidence(
                        *qpdf_source_snapshot, qpdf_options, remaining_records, remaining_bytes, cancellation);
                    if (const auto* error = std::get_if<OperationError>(&qpdf_evidence)) {
                        if (error->code == OperationErrorCode::cancelled) return *error;
                        report.limitations.push_back(
                            "The bounded qpdf parser could not extract every configured PDF surface.");
                        fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
                    } else {
                        auto evidence = std::get<TruePdfRedactionSurfaceEvidence>(std::move(qpdf_evidence));
                        if (evidence.page_count != document_info.page_count ||
                            evidence.source_bytes != document_info.input_bytes || !evidence.qpdf_warnings_free) {
                            if (evidence.page_count != document_info.page_count)
                                report.page_count_cross_checked = false;
                            if (evidence.source_bytes != document_info.input_bytes)
                                report.input_size_cross_checked = false;
                            report.limitations.push_back(
                                "qpdf and PDFium page-count, byte-count, or parser-warning results did not agree.");
                            fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
                        } else {
                            for (auto& item : evidence.evidence) {
                                evidence_bytes += item.content.size();
                                verifier_input.evidence.push_back(std::move(item));
                            }
                            for (const auto& item : evidence.coverage) replace_coverage(verifier_input, item);
                            report.limitations.insert(report.limitations.end(), evidence.limitations.begin(),
                                                      evidence.limitations.end());
                        }
                    }
                }
            }
        }
    } else {
        fail_qpdf_surface_coverage(verifier_input, document_info.page_count);
    }

    add_coverage(verifier_input, PdfRedactionSurface::extracted_text, text_state,
                 document_info.page_count, text_examined);
    add_coverage(verifier_input, PdfRedactionSurface::rendered_page_ocr,
                 options.ocr ? ocr_state : PdfCoverageState::unsupported,
                 options.ocr ? document_info.page_count : 0U, options.ocr ? ocr_examined : 0U);
    if (find_coverage(verifier_input, PdfRedactionSurface::hidden_text) == nullptr)
        add_coverage(verifier_input, PdfRedactionSurface::hidden_text, PdfCoverageState::failed,
                     document_info.page_count, 0U);
    if (find_coverage(verifier_input, PdfRedactionSurface::metadata) == nullptr)
        add_coverage(verifier_input, PdfRedactionSurface::metadata, PdfCoverageState::failed, 0U, 0U);
    if (find_coverage(verifier_input, PdfRedactionSurface::annotations) == nullptr)
        add_coverage(verifier_input, PdfRedactionSurface::annotations, PdfCoverageState::failed, 0U, 0U);
    if (find_coverage(verifier_input, PdfRedactionSurface::embedded_attachments) == nullptr)
        add_coverage(verifier_input, PdfRedactionSurface::embedded_attachments, PdfCoverageState::failed, 0U, 0U);
    if (find_coverage(verifier_input, PdfRedactionSurface::content_streams) == nullptr)
        add_coverage(verifier_input, PdfRedactionSurface::content_streams, PdfCoverageState::failed, 0U, 0U);

    if (!text_complete && text_state == PdfCoverageState::complete) text_state = PdfCoverageState::partial;
    if (options.ocr && !ocr_complete && ocr_state == PdfCoverageState::complete) ocr_state = PdfCoverageState::partial;
    if (auto* coverage = find_coverage(verifier_input, PdfRedactionSurface::extracted_text)) coverage->state = text_state;
    if (auto* coverage = find_coverage(verifier_input, PdfRedactionSurface::rendered_page_ocr)) coverage->state = ocr_state;

    if (!temporary_workspace.has_value() && options.ocr) {
        report.limitations.push_back("OCR evidence could not be collected in a private workspace.");
    }
    if (temporary_workspace) {
        auto cleanup = temporary_workspace->cleanup();
        if (std::holds_alternative<OperationError>(cleanup)) {
            return OperationError{OperationErrorCode::io_error,
                                  "Private PDF OCR artifacts could not be fully removed."};
        }
    }
    report.limitations.push_back(
        "The source was byte-compared before and after PDFium extraction, but a replacement that changes and restores the file between those checks cannot be ruled out.");
    if (!options.ocr) {
        report.limitations.push_back("Rendered-page OCR was not requested; image-based sensitive text remains unexamined.");
    }
    return finalize_report(std::move(verifier_input), std::move(report), options, cancellation);
}

} // namespace nudglet::diagnostics
