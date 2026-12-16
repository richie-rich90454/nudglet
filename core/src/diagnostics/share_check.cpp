// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/share_check.h"

#include "nudglet/diagnostics/text_secret_scrubber.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kCategoryCount = 12U;
constexpr std::size_t kMetadataValueMaximumBytes = 64U << 10U;
constexpr std::size_t kMetadataNameMaximumBytes = 256U;
constexpr std::size_t kMaximumStructuralAttachments = 4'096U;

void wipe_sensitive_text(std::string& text) noexcept {
    volatile char* bytes = text.data();
    for (std::size_t index = 0U; index < text.size(); ++index) bytes[index] = '\0';
    text.clear();
}

class OcrTextBlocksWiper final {
  public:
    explicit OcrTextBlocksWiper(std::vector<std::string>& blocks) noexcept : blocks_(blocks) {}
    ~OcrTextBlocksWiper() {
        for (auto& block : blocks_) wipe_sensitive_text(block);
    }
    OcrTextBlocksWiper(const OcrTextBlocksWiper&) = delete;
    OcrTextBlocksWiper& operator=(const OcrTextBlocksWiper&) = delete;

  private:
    std::vector<std::string>& blocks_;
};

[[nodiscard]] OperationError fail(OperationErrorCode code, const char* message) {
    return OperationError{code, message};
}

[[nodiscard]] std::size_t category_index(ShareCheckFindingCategory category) noexcept {
    return static_cast<std::size_t>(category);
}

struct Occurrence {
    std::size_t count{};
    std::optional<std::size_t> offset;
    std::optional<std::size_t> length;
};

struct Accumulator {
    std::array<Occurrence, kCategoryCount> occurrences{};

    void add(ShareCheckFindingCategory category, std::size_t count = 1U,
             std::optional<std::size_t> offset = {}, std::optional<std::size_t> length = {}) noexcept {
        auto& occurrence = occurrences[category_index(category)];
        occurrence.count += count;
        if (!occurrence.offset.has_value() && offset.has_value()) {
            occurrence.offset = offset;
            occurrence.length = length;
        }
    }
};

[[nodiscard]] bool safe_token(std::string_view value) noexcept {
    if (value.empty() || value.size() > kShareCheckMaximumIdBytes) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '_' || character == '-' || character == '.';
    });
}

[[nodiscard]] bool valid_text_source(ShareCheckTextSource source) noexcept {
    switch (source) {
    case ShareCheckTextSource::document_text:
    case ShareCheckTextSource::comment:
    case ShareCheckTextSource::annotation:
    case ShareCheckTextSource::hidden_text:
    case ShareCheckTextSource::metadata_text:
    case ShareCheckTextSource::embedded_attachment: return true;
    }
    return false;
}

[[nodiscard]] ShareCheckFindingSource finding_source(ShareCheckTextSource source) noexcept {
    switch (source) {
    case ShareCheckTextSource::document_text: return ShareCheckFindingSource::document_text;
    case ShareCheckTextSource::comment: return ShareCheckFindingSource::comment;
    case ShareCheckTextSource::annotation: return ShareCheckFindingSource::annotation;
    case ShareCheckTextSource::hidden_text: return ShareCheckFindingSource::hidden_text;
    case ShareCheckTextSource::metadata_text: return ShareCheckFindingSource::metadata;
    case ShareCheckTextSource::embedded_attachment:
        return ShareCheckFindingSource::embedded_attachment_content;
    }
    return ShareCheckFindingSource::document_text;
}

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] bool contains_ascii_case_insensitive(std::string_view text, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > text.size()) return false;
    for (std::size_t start = 0U; start <= text.size() - needle.size(); ++start) {
        std::size_t index = 0U;
        for (; index < needle.size(); ++index) {
            if (ascii_lower(static_cast<unsigned char>(text[start + index])) !=
                ascii_lower(static_cast<unsigned char>(needle[index]))) break;
        }
        if (index == needle.size()) return true;
    }
    return false;
}

[[nodiscard]] bool gps_metadata_name(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 8U> terms{{
        "gps", "latitude", "longitude", "geolocation", "geotag", "coordinates", "altitude", "location",
    }};
    return std::any_of(terms.begin(), terms.end(), [name](std::string_view term) {
        return contains_ascii_case_insensitive(name, term);
    });
}

[[nodiscard]] bool comment_metadata_name(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 6U> terms{{
        "comment", "description", "caption", "annotation", "usernote", "subject",
    }};
    return std::any_of(terms.begin(), terms.end(), [name](std::string_view term) {
        return contains_ascii_case_insensitive(name, term);
    });
}

[[nodiscard]] bool ascii_digit(unsigned char character) noexcept {
    return character >= '0' && character <= '9';
}

[[nodiscard]] bool ascii_word(unsigned char character) noexcept {
    return ascii_digit(character) || (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') || character == '_';
}

[[nodiscard]] bool equals_ascii_case_insensitive(std::string_view text, std::size_t start,
                                                 std::string_view expected) noexcept {
    if (start > text.size() || expected.size() > text.size() - start) return false;
    for (std::size_t index = 0U; index < expected.size(); ++index) {
        if (ascii_lower(static_cast<unsigned char>(text[start + index])) !=
            ascii_lower(static_cast<unsigned char>(expected[index]))) return false;
    }
    return true;
}

struct AddressScanResult {
    bool cancelled{};
};

[[nodiscard]] AddressScanResult scan_street_addresses(std::string_view text, Accumulator& findings,
                                                      std::stop_token cancellation) noexcept {
    constexpr std::array<std::string_view, 18U> suffixes{{
        "street", "st", "avenue", "ave", "road", "rd", "boulevard", "blvd", "lane", "ln",
        "drive", "dr", "court", "ct", "way", "highway", "hwy", "place",
    }};
    constexpr std::array<std::string_view, 3U> final_suffixes{{"terrace", "trail", "parkway"}};
    std::size_t line_start = 0U;
    while (line_start < text.size()) {
        if (cancellation.stop_requested()) return {true};
        const auto newline = text.find_first_of("\r\n", line_start);
        const auto line_end = newline == std::string_view::npos ? text.size() : newline;
        std::size_t first = line_start;
        while (first < line_end && (text[first] == ' ' || text[first] == '\t')) ++first;
        std::size_t number_end = first;
        while (number_end < line_end && ascii_digit(static_cast<unsigned char>(text[number_end])) &&
               number_end - first < 7U) ++number_end;
        const auto digit_count = number_end - first;
        if (digit_count >= 1U && digit_count <= 6U && number_end < line_end &&
            (text[number_end] == ' ' || text[number_end] == '\t')) {
            bool has_name = false;
            std::size_t cursor = number_end;
            for (; cursor < line_end; ++cursor) {
                if (cancellation.stop_requested()) return {true};
                const auto character = static_cast<unsigned char>(text[cursor]);
                if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z')) {
                    has_name = true;
                }
                if (!has_name || (cursor > number_end && text[cursor - 1U] != ' ' && text[cursor - 1U] != '\t')) {
                    continue;
                }
                bool matched = false;
                const auto try_suffix = [&](std::string_view suffix) {
                    if (matched || !equals_ascii_case_insensitive(text, cursor, suffix)) return;
                    const auto end = cursor + suffix.size();
                    if (end == line_end || !ascii_word(static_cast<unsigned char>(text[end]))) matched = true;
                };
                for (const auto suffix : suffixes) try_suffix(suffix);
                for (const auto suffix : final_suffixes) try_suffix(suffix);
                if (matched) {
                    findings.add(ShareCheckFindingCategory::street_address, 1U, line_start, line_end - line_start);
                    break;
                }
            }
        }
        if (line_end == text.size()) break;
        line_start = line_end + 1U;
        if (text[line_end] == '\r' && line_start < text.size() && text[line_start] == '\n') ++line_start;
    }
    return {};
}

[[nodiscard]] bool add_secret_findings(std::string_view text, Accumulator& accumulator,
                                       std::stop_token cancellation) {
    const auto result = scrub_text_secrets(text, {}, cancellation);
    if (std::holds_alternative<OperationError>(result)) {
        const auto& error = std::get<OperationError>(result);
        if (error.code == OperationErrorCode::cancelled) return false;
        return false;
    }
    const auto& scrubbed = std::get<TextSecretScrubberReport>(result);
    for (const auto& finding : scrubbed.findings) {
        for (const auto kind : finding.kinds) {
            switch (kind) {
            case SecretKind::api_key:
                accumulator.add(ShareCheckFindingCategory::api_key, 1U, finding.start_byte,
                                finding.end_byte - finding.start_byte);
                break;
            case SecretKind::access_token:
            case SecretKind::credential:
            case SecretKind::private_key:
            case SecretKind::password:
                accumulator.add(ShareCheckFindingCategory::credential, 1U, finding.start_byte,
                                finding.end_byte - finding.start_byte);
                break;
            case SecretKind::email_address:
                accumulator.add(ShareCheckFindingCategory::email_address, 1U, finding.start_byte,
                                finding.end_byte - finding.start_byte);
                break;
            case SecretKind::telephone_number:
                accumulator.add(ShareCheckFindingCategory::telephone_number, 1U, finding.start_byte,
                                finding.end_byte - finding.start_byte);
                break;
            case SecretKind::custom_pattern: break;
            }
        }
    }
    return true;
}

[[nodiscard]] bool append_findings(ShareCheckReport& report, const ShareCheckOptions& options,
                                   std::string_view file_id, std::string_view source_id,
                                   ShareCheckFindingSource source, const Accumulator& accumulator) {
    for (std::size_t category = 0U; category < accumulator.occurrences.size(); ++category) {
        const auto& occurrence = accumulator.occurrences[category];
        if (occurrence.count == 0U) continue;
        if (report.findings.size() >= options.maximum_findings) return false;
        ShareCheckFinding finding;
        finding.finding_id = report.findings.size() + 1U;
        finding.file_id = file_id;
        finding.source_id = source_id;
        finding.source = source;
        finding.category = static_cast<ShareCheckFindingCategory>(category);
        finding.occurrence_count = occurrence.count;
        finding.first_byte_offset = occurrence.offset;
        finding.first_byte_length = occurrence.length;
        finding.disposition = ShareCheckDisposition::needs_review;
        report.findings.push_back(std::move(finding));
    }
    return true;
}

[[nodiscard]] OperationError scan_failure(std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
    return fail(OperationErrorCode::invalid_input, "Share Check text is invalid or outside supported bounds.");
}

[[nodiscard]] bool scan_text(std::string_view text, ShareCheckTextSource source, Accumulator& accumulator,
                             std::stop_token cancellation) {
    if (source == ShareCheckTextSource::comment) {
        accumulator.add(ShareCheckFindingCategory::comment, 1U, 0U, text.size());
    } else if (source == ShareCheckTextSource::hidden_text) {
        accumulator.add(ShareCheckFindingCategory::hidden_text, 1U, 0U, text.size());
    }
    if (!add_secret_findings(text, accumulator, cancellation)) return false;
    const auto address_result = scan_street_addresses(text, accumulator, cancellation);
    return !address_result.cancelled;
}

[[nodiscard]] bool valid_image(const ShareCheckRasterView& image, std::size_t& byte_count) noexcept {
    if (!safe_token(image.image_id) || image.width == 0U || image.height == 0U ||
        image.width > kShareCheckMaximumImageDimension || image.height > kShareCheckMaximumImageDimension ||
        static_cast<std::size_t>(image.width) > kShareCheckMaximumImagePixels / image.height ||
        static_cast<std::size_t>(image.width) > std::numeric_limits<std::size_t>::max() / 3U) return false;
    const auto minimum_stride = static_cast<std::size_t>(image.width) * 3U;
    if (image.row_stride < minimum_stride ||
        static_cast<std::size_t>(image.height) > std::numeric_limits<std::size_t>::max() / image.row_stride) return false;
    byte_count = image.row_stride * static_cast<std::size_t>(image.height);
    return image.rgb24.size() >= byte_count;
}

[[nodiscard]] bool valid_options(const ShareCheckOptions& options) noexcept {
    return options.maximum_text_bytes > 0U && options.maximum_text_bytes <= kShareCheckMaximumTextBytes &&
           options.maximum_metadata_fields > 0U && options.maximum_metadata_fields <= kShareCheckMaximumMetadataFields &&
           options.maximum_text_surfaces > 0U && options.maximum_text_surfaces <= kShareCheckMaximumTextSurfaces &&
           options.maximum_images > 0U && options.maximum_images <= kShareCheckMaximumImages &&
           options.maximum_image_pixels > 0U && options.maximum_image_pixels <= kShareCheckMaximumImagePixels &&
           options.maximum_image_bytes > 0U && options.maximum_image_bytes <= kShareCheckMaximumImageBytes &&
           options.maximum_findings > 0U && options.maximum_findings <= kShareCheckMaximumFindings;
}

} // namespace

OperationResult<ShareCheckReport>
inspect_for_sharing(std::span<const ShareCheckFileView> files,
                    const ShareCheckImageAnalysisCallback& image_analysis,
                    const ShareCheckOptions& options, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
    if (files.empty() || files.size() > kShareCheckMaximumFiles || !valid_options(options)) {
        return fail(OperationErrorCode::invalid_input, "Share Check file selection or limits are outside supported bounds.");
    }

    ShareCheckReport report;
    report.selected_file_count = files.size();
    report.source_data_mutated = false;
    std::unordered_set<std::string_view> seen_file_ids;
    seen_file_ids.reserve(files.size());
    std::size_t aggregate_text_bytes = 0U;
    std::size_t aggregate_metadata_fields = 0U;
    std::size_t aggregate_text_surfaces = 0U;
    std::size_t aggregate_images = 0U;
    std::size_t aggregate_image_pixels = 0U;
    std::size_t aggregate_image_bytes = 0U;

    for (const auto& file : files) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        if (!safe_token(file.file_id) || !seen_file_ids.insert(file.file_id).second ||
            aggregate_metadata_fields > options.maximum_metadata_fields -
                std::min(options.maximum_metadata_fields, file.metadata.size()) ||
            aggregate_text_surfaces > options.maximum_text_surfaces -
                std::min(options.maximum_text_surfaces, file.text_surfaces.size())) {
            return fail(OperationErrorCode::invalid_input, "Share Check identifiers or aggregate counts exceed configured bounds.");
        }
        aggregate_metadata_fields += file.metadata.size();
        aggregate_text_surfaces += file.text_surfaces.size();
        if (file.metadata.size() > options.maximum_metadata_fields ||
            file.text_surfaces.size() > options.maximum_text_surfaces ||
            file.images.size() > options.maximum_images ||
            aggregate_images > options.maximum_images - std::min(options.maximum_images, file.images.size()) ||
            file.structure.embedded_attachment_count > kMaximumStructuralAttachments) {
            return fail(OperationErrorCode::invalid_input, "Share Check file contents exceed configured bounds.");
        }
        aggregate_images += file.images.size();

        ShareCheckFileCoverage coverage;
        coverage.file_id = file.file_id;
        coverage.metadata_complete = file.structure.metadata_inspection_complete;
        coverage.structure_complete = file.structure.structure_inspection_complete;
        coverage.text_complete = file.structure.text_extraction_complete;
        if (!file.images.empty() && !image_analysis) {
            coverage.ocr_complete = false;
            coverage.qr_analysis_complete = false;
            coverage.face_analysis_complete = false;
        }

        for (const auto& surface : file.text_surfaces) {
            if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
            if (!safe_token(surface.surface_id) || !valid_text_source(surface.source) ||
                surface.utf8_text.size() > kShareCheckMaximumTextSurfaceBytes ||
                surface.utf8_text.size() > options.maximum_text_bytes -
                    std::min(options.maximum_text_bytes, aggregate_text_bytes)) {
                return fail(OperationErrorCode::invalid_input, "Share Check text surface exceeds configured bounds.");
            }
            aggregate_text_bytes += surface.utf8_text.size();
            Accumulator findings;
            if (!scan_text(surface.utf8_text, surface.source, findings, cancellation)) return scan_failure(cancellation);
            if (!append_findings(report, options, file.file_id, surface.surface_id,
                                 finding_source(surface.source), findings)) {
                return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
            }
        }

        for (const auto& field : file.metadata) {
            if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
            if (!safe_token(field.field_id) || field.name.empty() || field.name.size() > kMetadataNameMaximumBytes ||
                field.value.size() > kMetadataValueMaximumBytes ||
                field.name.size() > options.maximum_text_bytes - std::min(options.maximum_text_bytes, aggregate_text_bytes) ||
                field.value.size() > options.maximum_text_bytes - std::min(options.maximum_text_bytes,
                                                                            aggregate_text_bytes + field.name.size())) {
                return fail(OperationErrorCode::invalid_input, "Share Check metadata exceeds configured bounds.");
            }
            aggregate_text_bytes += field.name.size() + field.value.size();
            Accumulator findings;
            if (gps_metadata_name(field.name)) findings.add(ShareCheckFindingCategory::gps_metadata);
            if (comment_metadata_name(field.name)) findings.add(ShareCheckFindingCategory::comment);
            if (field.hidden) findings.add(ShareCheckFindingCategory::hidden_metadata);
            if (!field.value.empty()) {
                if (field.value.size() > kTextSecretScrubberMaximumInputBytes ||
                    !scan_text(field.value, ShareCheckTextSource::metadata_text, findings, cancellation)) {
                    return scan_failure(cancellation);
                }
            }
            if (!append_findings(report, options, file.file_id, field.field_id,
                                 ShareCheckFindingSource::metadata, findings)) {
                return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
            }
        }

        Accumulator structural;
        if (file.structure.gps_metadata_present) structural.add(ShareCheckFindingCategory::gps_metadata);
        if (file.structure.comments_present) structural.add(ShareCheckFindingCategory::comment);
        if (file.structure.hidden_metadata_present) structural.add(ShareCheckFindingCategory::hidden_metadata);
        if (file.structure.hidden_text_present) structural.add(ShareCheckFindingCategory::hidden_text);
        if (file.structure.embedded_attachment_count > 0U) {
            structural.add(ShareCheckFindingCategory::embedded_attachment,
                           file.structure.embedded_attachment_count);
        }
        if (!append_findings(report, options, file.file_id, "_structure", ShareCheckFindingSource::structure,
                             structural)) {
            return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
        }

        for (const auto& image : file.images) {
            if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
            std::size_t image_bytes{};
            const auto image_pixels = static_cast<std::size_t>(image.width) * image.height;
            if (!valid_image(image, image_bytes) || image_bytes > options.maximum_image_bytes ||
                image_pixels > options.maximum_image_pixels || aggregate_image_bytes > options.maximum_image_bytes -
                    std::min(options.maximum_image_bytes, image_bytes) ||
                aggregate_image_pixels > options.maximum_image_pixels -
                    std::min(options.maximum_image_pixels, image_pixels)) {
                return fail(OperationErrorCode::invalid_input, "Share Check raster input exceeds configured bounds.");
            }
            aggregate_image_bytes += image_bytes;
            aggregate_image_pixels += image_pixels;
            if (!image_analysis) continue;

            OperationResult<ShareCheckImageAnalysis> analysis_result =
                fail(OperationErrorCode::internal_error, "Local image analysis failed.");
            try {
                analysis_result = image_analysis(image, cancellation);
            } catch (...) {
                coverage.ocr_complete = false;
                coverage.qr_analysis_complete = false;
                coverage.face_analysis_complete = false;
                continue;
            }
            if (std::holds_alternative<OperationError>(analysis_result)) {
                if (std::get<OperationError>(analysis_result).code == OperationErrorCode::cancelled ||
                    cancellation.stop_requested()) {
                    return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                }
                coverage.ocr_complete = false;
                coverage.qr_analysis_complete = false;
                coverage.face_analysis_complete = false;
                continue;
            }

            auto& analysis = std::get<ShareCheckImageAnalysis>(analysis_result);
            OcrTextBlocksWiper wipe_ocr_blocks(analysis.ocr_text_blocks);
            coverage.ocr_complete = coverage.ocr_complete && analysis.ocr_complete;
            coverage.qr_analysis_complete = coverage.qr_analysis_complete && analysis.qr_analysis_complete;
            coverage.face_analysis_complete = coverage.face_analysis_complete && analysis.face_analysis_complete;
            if (analysis.ocr_text_blocks.size() > kShareCheckMaximumOcrBlocksPerImage ||
                analysis.qr_code_count > options.maximum_findings || analysis.face_count > options.maximum_findings) {
                return fail(OperationErrorCode::invalid_input, "Local image-analysis results exceed configured bounds.");
            }
            if (analysis.qr_code_count > 0U) {
                Accumulator qr;
                qr.add(ShareCheckFindingCategory::qr_code, analysis.qr_code_count);
                if (!append_findings(report, options, file.file_id, image.image_id,
                                     ShareCheckFindingSource::qr_analysis, qr)) {
                    return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
                }
            }
            if (analysis.face_count > 0U) {
                Accumulator faces;
                faces.add(ShareCheckFindingCategory::face, analysis.face_count);
                if (!append_findings(report, options, file.file_id, image.image_id,
                                     ShareCheckFindingSource::face_analysis, faces)) {
                    return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
                }
            }

            for (std::size_t block = 0U; block < analysis.ocr_text_blocks.size(); ++block) {
                if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                const auto& text = analysis.ocr_text_blocks[block];
                if (text.size() > kShareCheckMaximumTextSurfaceBytes ||
                    text.size() > options.maximum_text_bytes - std::min(options.maximum_text_bytes, aggregate_text_bytes)) {
                    coverage.ocr_complete = false;
                    break;
                }
                aggregate_text_bytes += text.size();
                Accumulator ocr;
                if (!scan_text(text, ShareCheckTextSource::document_text, ocr, cancellation)) return scan_failure(cancellation);
                const auto ocr_id = std::string(image.image_id) + ".ocr." + std::to_string(block);
                if (!append_findings(report, options, file.file_id, ocr_id,
                                     ShareCheckFindingSource::ocr_text, ocr)) {
                    return fail(OperationErrorCode::invalid_input, "Share Check produced more findings than the configured limit.");
                }
            }
        }
        report.file_coverage.push_back(std::move(coverage));
    }

    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
    report.finding_count = report.findings.size();
    report.inspection_complete = std::all_of(report.file_coverage.begin(), report.file_coverage.end(),
        [](const ShareCheckFileCoverage& coverage) {
            return coverage.metadata_complete && coverage.structure_complete && coverage.text_complete &&
                   coverage.ocr_complete && coverage.qr_analysis_complete && coverage.face_analysis_complete;
        });
    report.all_findings_reviewed = report.findings.empty();
    return report;
}

bool set_share_check_disposition(ShareCheckReport& report, std::size_t finding_id,
                                 ShareCheckDisposition disposition) noexcept {
    if (disposition != ShareCheckDisposition::needs_review &&
        disposition != ShareCheckDisposition::approved_for_disclosure &&
        disposition != ShareCheckDisposition::exclude_before_sharing &&
        disposition != ShareCheckDisposition::false_positive) return false;
    const auto found = std::find_if(report.findings.begin(), report.findings.end(), [finding_id](const auto& finding) {
        return finding.finding_id == finding_id;
    });
    if (found == report.findings.end()) return false;
    found->disposition = disposition;
    report.all_findings_reviewed = std::all_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.disposition != ShareCheckDisposition::needs_review;
    });
    return true;
}

std::string_view to_string(ShareCheckFindingCategory category) noexcept {
    switch (category) {
    case ShareCheckFindingCategory::street_address: return "street_address";
    case ShareCheckFindingCategory::email_address: return "email_address";
    case ShareCheckFindingCategory::telephone_number: return "telephone_number";
    case ShareCheckFindingCategory::qr_code: return "qr_code";
    case ShareCheckFindingCategory::credential: return "credential";
    case ShareCheckFindingCategory::api_key: return "api_key";
    case ShareCheckFindingCategory::gps_metadata: return "gps_metadata";
    case ShareCheckFindingCategory::face: return "face";
    case ShareCheckFindingCategory::comment: return "comment";
    case ShareCheckFindingCategory::embedded_attachment: return "embedded_attachment";
    case ShareCheckFindingCategory::hidden_metadata: return "hidden_metadata";
    case ShareCheckFindingCategory::hidden_text: return "hidden_text";
    }
    return "unknown";
}

std::string_view to_string(ShareCheckFindingSource source) noexcept {
    switch (source) {
    case ShareCheckFindingSource::document_text: return "document_text";
    case ShareCheckFindingSource::comment: return "comment";
    case ShareCheckFindingSource::annotation: return "annotation";
    case ShareCheckFindingSource::hidden_text: return "hidden_text";
    case ShareCheckFindingSource::metadata: return "metadata";
    case ShareCheckFindingSource::structure: return "structure";
    case ShareCheckFindingSource::embedded_attachment_content: return "embedded_attachment_content";
    case ShareCheckFindingSource::ocr_text: return "ocr_text";
    case ShareCheckFindingSource::qr_analysis: return "qr_analysis";
    case ShareCheckFindingSource::face_analysis: return "face_analysis";
    }
    return "unknown";
}

std::string_view to_string(ShareCheckDisposition disposition) noexcept {
    switch (disposition) {
    case ShareCheckDisposition::needs_review: return "needs_review";
    case ShareCheckDisposition::approved_for_disclosure: return "approved_for_disclosure";
    case ShareCheckDisposition::exclude_before_sharing: return "exclude_before_sharing";
    case ShareCheckDisposition::false_positive: return "false_positive";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
