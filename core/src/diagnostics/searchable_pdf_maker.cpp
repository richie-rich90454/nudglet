// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/searchable_pdf_maker.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kCancellationInterval = 256U;
constexpr double kGeometryTolerancePoints = 0.001;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "Searchable PDF creation was cancelled."};
}

[[nodiscard]] OperationError callback_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] bool valid_safe_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > kSearchablePdfMakerMaximumIdBytes) {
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

[[nodiscard]] char ascii_lower(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte);
}

[[nodiscard]] bool normalize_language_tag(std::string_view input, std::string& output) {
    if (input.empty() || input.size() > kSearchablePdfMakerMaximumLanguageTagBytes) {
        return false;
    }
    std::size_t segment_index = 0U;
    std::size_t segment_length = 0U;
    output.clear();
    output.reserve(input.size());
    for (std::size_t index = 0U; index < input.size(); ++index) {
        const char character = input[index];
        if (character == '-') {
            if ((segment_index == 0U && (segment_length < 2U || segment_length > 3U)) ||
                (segment_index != 0U && (segment_length == 0U || segment_length > 8U))) {
                return false;
            }
            ++segment_index;
            segment_length = 0U;
            output.push_back('-');
            continue;
        }
        const auto byte = static_cast<unsigned char>(character);
        const bool ascii_alpha = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
        const bool ascii_digit = byte >= '0' && byte <= '9';
        if ((segment_index == 0U && !ascii_alpha) || (segment_index != 0U && !ascii_alpha && !ascii_digit)) {
            return false;
        }
        ++segment_length;
        output.push_back(ascii_lower(character));
    }
    if ((segment_index == 0U && (segment_length < 2U || segment_length > 3U)) ||
        (segment_index != 0U && (segment_length == 0U || segment_length > 8U))) {
        return false;
    }
    return true;
}

[[nodiscard]] bool valid_utf8_text(std::string_view text, std::stop_token cancellation) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        if ((index % 4'096U) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto lead = static_cast<unsigned char>(text[index]);
        std::uint32_t code_point = 0U;
        std::size_t continuation_count = 0U;
        if (lead <= 0x7FU) {
            code_point = lead;
        } else if (lead >= 0xC2U && lead <= 0xDFU) {
            code_point = lead & 0x1FU;
            continuation_count = 1U;
        } else if (lead >= 0xE0U && lead <= 0xEFU) {
            code_point = lead & 0x0FU;
            continuation_count = 2U;
        } else if (lead >= 0xF0U && lead <= 0xF4U) {
            code_point = lead & 0x07U;
            continuation_count = 3U;
        } else {
            return false;
        }
        if (continuation_count > text.size() - index - 1U) {
            return false;
        }
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | (continuation & 0x3FU);
        }
        if ((continuation_count == 1U && code_point < 0x80U) ||
            (continuation_count == 2U && code_point < 0x800U) ||
            (continuation_count == 3U && code_point < 0x10000U) ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU) || code_point > 0x10FFFFU) {
            return false;
        }
        if (code_point < 0x20U || (code_point >= 0x7FU && code_point <= 0x9FU)) {
            return false;
        }
        index += continuation_count + 1U;
    }
    return true;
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

[[nodiscard]] std::string lowercase_hex(std::string value) {
    for (char& character : value) {
        character = ascii_lower(character);
    }
    return value;
}

[[nodiscard]] bool valid_geometry(const SearchablePdfPageGeometry& geometry) noexcept {
    const bool supported_rotation = geometry.rotation_degrees == 0U || geometry.rotation_degrees == 90U ||
                                    geometry.rotation_degrees == 180U || geometry.rotation_degrees == 270U;
    return supported_rotation && std::isfinite(geometry.display_width_points) &&
           std::isfinite(geometry.display_height_points) && geometry.display_width_points > 0.0 &&
           geometry.display_height_points > 0.0 &&
           geometry.display_width_points <= kSearchablePdfMakerMaximumPageDimensionPoints &&
           geometry.display_height_points <= kSearchablePdfMakerMaximumPageDimensionPoints;
}

[[nodiscard]] bool same_geometry(const SearchablePdfPageGeometry& left,
                                  const SearchablePdfPageGeometry& right) noexcept {
    return left.rotation_degrees == right.rotation_degrees &&
           std::abs(left.display_width_points - right.display_width_points) <= kGeometryTolerancePoints &&
           std::abs(left.display_height_points - right.display_height_points) <= kGeometryTolerancePoints;
}

struct NormalizedInput {
    std::vector<SearchablePdfOcrPage> pages;
    std::vector<std::string> languages;
    std::size_t block_count{};
    std::size_t no_text_page_count{};
    std::size_t ocr_text_bytes{};
    std::optional<double> minimum_confidence;
    std::optional<double> mean_confidence;
};

[[nodiscard]] OperationResult<NormalizedInput> validate_and_normalize(
    const SearchablePdfMakerRequest& request, const SearchablePdfMakerOptions& options,
    std::stop_token cancellation) {
    if (request.source_pdf_bytes.empty() || request.source_pdf_bytes.size() > kSearchablePdfMakerMaximumInputBytes) {
        return invalid_input("Source PDF is empty or exceeds the supported input size limit.");
    }
    if (request.source_page_geometry.empty() ||
        request.source_page_geometry.size() > kSearchablePdfMakerMaximumPages ||
        request.ocr_pages.size() != request.source_page_geometry.size()) {
        return invalid_input("Source page geometry and OCR results must cover the same bounded, nonempty page set.");
    }
    if (request.selected_languages.empty() ||
        request.selected_languages.size() > kSearchablePdfMakerMaximumLanguages) {
        return invalid_input("Select between one and the supported maximum number of OCR language tags.");
    }
    if (!std::isfinite(options.minimum_block_confidence) || options.minimum_block_confidence < 0.0 ||
        options.minimum_block_confidence > 1.0 || options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kSearchablePdfMakerMaximumOutputBytes) {
        return invalid_input("Searchable PDF options contain an invalid confidence threshold or output-size limit.");
    }

    std::size_t preflight_blocks = 0U;
    std::size_t preflight_text_bytes = 0U;
    for (std::size_t page_index = 0U; page_index < request.ocr_pages.size(); ++page_index) {
        if ((page_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto& page = request.ocr_pages[page_index];
        if (page.blocks.size() > kSearchablePdfMakerMaximumBlocksPerPage ||
            page.blocks.size() > kSearchablePdfMakerMaximumTotalBlocks - preflight_blocks) {
            return invalid_input("OCR block count exceeds the supported per-page or total limit.");
        }
        preflight_blocks += page.blocks.size();
        for (std::size_t block_index = 0U; block_index < page.blocks.size(); ++block_index) {
            if ((block_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto& block = page.blocks[block_index];
            if (block.block_id.size() > kSearchablePdfMakerMaximumIdBytes ||
                block.language_tag.size() > kSearchablePdfMakerMaximumLanguageTagBytes ||
                block.text.size() > kSearchablePdfMakerMaximumTextBytesPerBlock ||
                block.text.size() > kSearchablePdfMakerMaximumOcrTextBytes - preflight_text_bytes) {
                return invalid_input("OCR block identifiers, language tags, or text exceed supported byte limits.");
            }
            preflight_text_bytes += block.text.size();
        }
    }

    NormalizedInput normalized;
    normalized.languages.reserve(request.selected_languages.size());
    for (const auto& language : request.selected_languages) {
        std::string tag;
        if (!normalize_language_tag(language, tag) ||
            std::find(normalized.languages.begin(), normalized.languages.end(), tag) != normalized.languages.end()) {
            return invalid_input("Selected OCR language tags must be unique, bounded language identifiers.");
        }
        normalized.languages.push_back(std::move(tag));
    }

    for (const auto& geometry : request.source_page_geometry) {
        if (!valid_geometry(geometry)) {
            return invalid_input("Source page geometry is malformed or outside supported page bounds.");
        }
    }

    normalized.pages = request.ocr_pages;
    long double confidence_sum = 0.0L;
    for (std::size_t page_index = 0U; page_index < normalized.pages.size(); ++page_index) {
        if ((page_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        auto& page = normalized.pages[page_index];
        if (page.state == SearchablePdfOcrPageState::partial ||
            page.state == SearchablePdfOcrPageState::unavailable ||
            page.state == SearchablePdfOcrPageState::failed) {
            return invalid_input("OCR evidence must be complete for every page; partial, unavailable, or failed pages are not written.");
        }
        if (page.state != SearchablePdfOcrPageState::complete && page.state != SearchablePdfOcrPageState::no_text) {
            return invalid_input("OCR page evidence contains an unsupported state.");
        }
        if (page.blocks.size() > kSearchablePdfMakerMaximumBlocksPerPage) {
            return invalid_input("OCR block count for a page exceeds the supported limit.");
        }
        if (page.state == SearchablePdfOcrPageState::complete && page.blocks.empty()) {
            return invalid_input("A complete OCR page must contain text blocks; use the explicit no-text state for blank pages.");
        }
        if (page.state == SearchablePdfOcrPageState::no_text && !page.blocks.empty()) {
            return invalid_input("A no-text OCR page cannot contain text blocks.");
        }
        if (page.state == SearchablePdfOcrPageState::no_text) {
            ++normalized.no_text_page_count;
            continue;
        }

        const auto& geometry = request.source_page_geometry[page_index];
        std::set<std::string> block_ids;
        std::set<std::uint32_t> reading_orders;
        for (std::size_t block_index = 0U; block_index < page.blocks.size(); ++block_index) {
            if ((block_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            auto& block = page.blocks[block_index];
            if (!valid_safe_id(block.block_id) || !block_ids.insert(block.block_id).second ||
                !reading_orders.insert(block.reading_order).second) {
                return invalid_input("OCR block identifiers and reading-order values must be valid and unique within each page.");
            }
            if (block.text.empty() || block.text.size() > kSearchablePdfMakerMaximumTextBytesPerBlock ||
                !valid_utf8_text(block.text, cancellation)) {
                if (cancellation.stop_requested()) {
                    return cancelled_error();
                }
                return invalid_input("OCR text block is empty, malformed UTF-8, contains control characters, or exceeds its byte limit.");
            }
            if (block.text.size() > kSearchablePdfMakerMaximumOcrTextBytes - normalized.ocr_text_bytes) {
                return invalid_input("Total OCR text exceeds the supported byte limit.");
            }
            normalized.ocr_text_bytes += block.text.size();
            if (!std::isfinite(block.x_points) || !std::isfinite(block.y_points) ||
                !std::isfinite(block.width_points) || !std::isfinite(block.height_points) ||
                block.x_points < 0.0 || block.y_points < 0.0 || block.width_points <= 0.0 ||
                block.height_points <= 0.0 || block.x_points + block.width_points >
                    geometry.display_width_points + kGeometryTolerancePoints ||
                block.y_points + block.height_points > geometry.display_height_points + kGeometryTolerancePoints) {
                return invalid_input("OCR text block geometry falls outside its source page.");
            }
            if (!std::isfinite(block.confidence) || block.confidence < 0.0 || block.confidence > 1.0) {
                return invalid_input("OCR confidence must be a finite value from zero through one.");
            }
            if (block.confidence < options.minimum_block_confidence) {
                return invalid_input("An OCR text block is below the configured minimum confidence threshold.");
            }
            std::string language_tag;
            if (!normalize_language_tag(block.language_tag, language_tag) ||
                std::find(normalized.languages.begin(), normalized.languages.end(), language_tag) ==
                    normalized.languages.end()) {
                return invalid_input("Every OCR block must identify one of the selected supported languages.");
            }
            block.language_tag = std::move(language_tag);
            confidence_sum += static_cast<long double>(block.confidence);
            normalized.minimum_confidence = normalized.minimum_confidence
                                                ? std::min(*normalized.minimum_confidence, block.confidence)
                                                : block.confidence;
            ++normalized.block_count;
            if (normalized.block_count > kSearchablePdfMakerMaximumTotalBlocks) {
                return invalid_input("Total OCR block count exceeds the supported limit.");
            }
        }
        std::sort(page.blocks.begin(), page.blocks.end(), [](const auto& left, const auto& right) {
            return left.reading_order < right.reading_order;
        });
    }
    if (normalized.block_count != 0U) {
        normalized.mean_confidence = static_cast<double>(confidence_sum / normalized.block_count);
    }
    return normalized;
}

[[nodiscard]] bool validate_attestation(const SearchablePdfVerificationEvidence& evidence,
                                        const SearchablePdfMakerRequest& request,
                                        const NormalizedInput& normalized,
                                        const SearchablePdfWriter& writer,
                                        const SearchablePdfOutputVerifier& verifier,
                                        std::stop_token cancellation) {
    const std::size_t page_count = request.source_page_geometry.size();
    if (!valid_safe_id(evidence.verifier_id) || evidence.verifier_id != verifier.verifier_id ||
        evidence.verifier_id == writer.writer_id || !evidence.independent_of_writer ||
        !valid_sha256(evidence.source_sha256_hex) || !valid_sha256(evidence.output_sha256_hex) ||
        !evidence.source_pdf_structurally_valid || !evidence.output_pdf_structurally_valid ||
        !evidence.searchable_layer_structure_valid || !evidence.same_visual_rendering_method_and_settings ||
        evidence.source_page_count != page_count ||
        evidence.output_page_count != page_count || evidence.source_page_geometry.size() != page_count ||
        evidence.output_page_geometry.size() != page_count ||
        evidence.source_visual_sha256_by_page.size() != page_count ||
        evidence.output_visual_sha256_by_page.size() != page_count ||
        evidence.searchable_block_ids_by_page.size() != page_count) {
        return false;
    }
    for (std::size_t page_index = 0U; page_index < page_count; ++page_index) {
        if ((page_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
            return false;
        }
        if (!valid_geometry(evidence.source_page_geometry[page_index]) ||
            !valid_geometry(evidence.output_page_geometry[page_index]) ||
            !same_geometry(evidence.source_page_geometry[page_index], request.source_page_geometry[page_index]) ||
            !same_geometry(evidence.output_page_geometry[page_index], request.source_page_geometry[page_index]) ||
            !valid_sha256(evidence.source_visual_sha256_by_page[page_index]) ||
            !valid_sha256(evidence.output_visual_sha256_by_page[page_index]) ||
            lowercase_hex(evidence.source_visual_sha256_by_page[page_index]) !=
                lowercase_hex(evidence.output_visual_sha256_by_page[page_index])) {
            return false;
        }
        const auto& expected_blocks = normalized.pages[page_index].blocks;
        const auto& verified_block_ids = evidence.searchable_block_ids_by_page[page_index];
        if (verified_block_ids.size() != expected_blocks.size()) {
            return false;
        }
        for (std::size_t block_index = 0U; block_index < expected_blocks.size(); ++block_index) {
            if ((block_index % kCancellationInterval) == 0U && cancellation.stop_requested()) {
                return false;
            }
            if (!valid_safe_id(verified_block_ids[block_index]) ||
                verified_block_ids[block_index] != expected_blocks[block_index].block_id) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

OperationResult<SearchablePdfMakerReport>
make_searchable_pdf(const SearchablePdfMakerRequest& request, const SearchablePdfWriter& writer,
                    const SearchablePdfOutputVerifier& verifier, const SearchablePdfMakerOptions& options,
                    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (!writer.write || !verifier.verify) {
        return unsupported("A configured local PDF writer and an independent output verifier are required.");
    }
    if (!valid_safe_id(writer.writer_id) || !valid_safe_id(verifier.verifier_id) ||
        writer.writer_id == verifier.verifier_id) {
        return invalid_input("Writer and verifier identifiers must be valid and distinct.");
    }

    auto validation = validate_and_normalize(request, options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&validation)) {
        return *error;
    }
    NormalizedInput normalized = std::get<NormalizedInput>(std::move(validation));
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    std::vector<std::byte> output_bytes;
    try {
        auto write_result = writer.write(request.source_pdf_bytes, normalized.pages, options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&write_result)) {
            (void)error;
            return callback_error("The configured PDF writer did not produce an output.");
        }
        output_bytes = std::get<std::vector<std::byte>>(std::move(write_result));
    } catch (const std::exception&) {
        return callback_error("The configured PDF writer failed.");
    } catch (...) {
        return callback_error("The configured PDF writer failed.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (output_bytes.empty() || output_bytes.size() > options.maximum_output_bytes) {
        return callback_error("The configured PDF writer returned empty output or exceeded the output-size limit.");
    }
    if (output_bytes.size() > std::numeric_limits<std::size_t>::max() - request.source_pdf_bytes.size() ||
        output_bytes.size() + request.source_pdf_bytes.size() >
            kSearchablePdfMakerMaximumInputBytes + kSearchablePdfMakerMaximumOutputBytes) {
        return invalid_input("Combined source and output bytes exceed the supported processing limit.");
    }

    std::optional<SearchablePdfVerificationEvidence> evidence;
    try {
        auto verify_result = verifier.verify(request.source_pdf_bytes, output_bytes,
                                             request.source_page_geometry, normalized.pages, cancellation);
        if (auto* success = std::get_if<SearchablePdfVerificationEvidence>(&verify_result)) {
            evidence = std::move(*success);
        } else {
            return unsupported("The independent verifier did not provide required output evidence.");
        }
    } catch (const std::exception&) {
        return callback_error("The independent PDF verifier failed.");
    } catch (...) {
        return callback_error("The independent PDF verifier failed.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (!evidence || !validate_attestation(*evidence, request, normalized, writer, verifier, cancellation)) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        return unsupported("Output was withheld because independent verification did not prove valid structure, complete searchable text, unchanged geometry, and preserved page visuals.");
    }

    SearchablePdfMakerReport report;
    report.source_sha256_hex = lowercase_hex(evidence->source_sha256_hex);
    report.output_sha256_hex = lowercase_hex(evidence->output_sha256_hex);
    report.verifier_id = evidence->verifier_id;
    report.source_bytes = request.source_pdf_bytes.size();
    report.output_bytes = output_bytes.size();
    report.page_count = request.source_page_geometry.size();
    report.text_block_count = normalized.block_count;
    report.no_text_page_count = normalized.no_text_page_count;
    report.selected_languages = std::move(normalized.languages);
    report.minimum_confidence = normalized.minimum_confidence;
    report.mean_confidence = normalized.mean_confidence;
    report.searchable_layer_verified = true;
    report.original_visual_content_preserved = true;
    report.source_data_mutated = false;
    report.searchable_pdf_bytes = std::move(output_bytes);
    return report;
}

} // namespace nudglet::diagnostics
