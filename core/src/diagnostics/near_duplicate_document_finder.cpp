// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/near_duplicate_document_finder.h"

#include "nudglet/diagnostics/archive_inspector.h"

#include <archive.h>
#include <archive_entry.h>
#include <pugixml.hpp>

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utf16.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kTokenShingleWidth = 5U;
constexpr std::size_t kMaximumDocumentsHardLimit = kNearDuplicateHardMaximumDocuments;
constexpr std::size_t kMaximumFileBytesHardLimit = kNearDuplicateHardMaximumFileBytes;
constexpr std::size_t kMaximumTotalInputBytesHardLimit = kNearDuplicateHardMaximumTotalInputBytes;
constexpr std::size_t kMaximumTextBytesHardLimit = kNearDuplicateHardMaximumTextBytesPerDocument;
constexpr std::size_t kMaximumTotalTextBytesHardLimit = kNearDuplicateHardMaximumTotalTextBytes;
constexpr std::size_t kMaximumTokensPerDocumentHardLimit = kNearDuplicateHardMaximumTokensPerDocument;
constexpr std::size_t kMaximumTotalTokensHardLimit = kNearDuplicateHardMaximumTotalTokens;
constexpr std::size_t kMaximumShinglesPerDocumentHardLimit = kNearDuplicateHardMaximumShinglesPerDocument;
constexpr std::size_t kMaximumTotalShinglesHardLimit = kNearDuplicateHardMaximumTotalShingles;
constexpr std::size_t kMaximumPairComparisonsHardLimit = kNearDuplicateHardMaximumPairComparisons;
constexpr std::size_t kMaximumResultPairsHardLimit = kNearDuplicateHardMaximumResultPairs;
constexpr std::size_t kMaximumEmbeddedXmlBytesHardLimit = kNearDuplicateHardMaximumEmbeddedXmlBytes;
constexpr std::size_t kMaximumArchiveEntriesForOfficeFiles = 20'000U;
constexpr std::size_t kMaximumArchiveEntryBytesForOfficeFiles = 64U << 20U;
constexpr std::uint64_t kMaximumArchiveExpandedBytesForOfficeFiles = 256ULL << 20U;
constexpr std::size_t kMaximumXmlNodes = 250'000U;
constexpr std::size_t kMaximumXmlDepth = 256U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::uint64_t kMinHashSeed = 0x6a09e667f3bcc909ULL;

using ArchiveReader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;

struct ExtractionOutcome {
    NearDuplicateExtractionStatus status{NearDuplicateExtractionStatus::extraction_failed};
    std::string message;
    std::string method;
    std::string text;
    bool ocr_used{};
};

struct DocumentFingerprint {
    std::array<std::uint64_t, kNearDuplicateFingerprintSize> values{};
    std::size_t shingle_count{};
};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool checked_add(std::size_t left, std::size_t right, std::size_t& result) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] bool checked_add_u64(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] std::string ascii_lower(std::string value) {
    for (char& character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= static_cast<unsigned char>('A') && byte <= static_cast<unsigned char>('Z')) {
            character = static_cast<char>(byte + static_cast<unsigned char>('a' - 'A'));
        }
    }
    return value;
}

[[nodiscard]] std::string extension_utf8(const std::filesystem::path& path) {
    const auto encoded = path.extension().u8string();
    return ascii_lower(std::string{reinterpret_cast<const char*>(encoded.data()), encoded.size()});
}

[[nodiscard]] NearDuplicateDocumentFormat format_from_path(const std::filesystem::path& path) {
    const std::string extension = extension_utf8(path);
    if (extension == ".txt" || extension == ".text" || extension == ".md" || extension == ".markdown" ||
        extension == ".rst" || extension == ".csv" || extension == ".tsv" || extension == ".log") {
        return NearDuplicateDocumentFormat::plain_text;
    }
    if (extension == ".xml" || extension == ".xhtml") {
        return NearDuplicateDocumentFormat::xml;
    }
    if (extension == ".docx") {
        return NearDuplicateDocumentFormat::docx;
    }
    if (extension == ".odt") {
        return NearDuplicateDocumentFormat::odt;
    }
    if (extension == ".pdf") {
        return NearDuplicateDocumentFormat::pdf;
    }
    if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".tif" ||
        extension == ".tiff" || extension == ".bmp" || extension == ".webp") {
        return NearDuplicateDocumentFormat::image;
    }
    return NearDuplicateDocumentFormat::unsupported;
}

[[nodiscard]] bool options_valid(const NearDuplicateDocumentOptions& options) noexcept {
    return options.maximum_documents > 0U && options.maximum_documents <= kMaximumDocumentsHardLimit &&
           options.maximum_file_bytes > 0U && options.maximum_file_bytes <= kMaximumFileBytesHardLimit &&
           options.maximum_total_input_bytes > 0U &&
           options.maximum_total_input_bytes <= kMaximumTotalInputBytesHardLimit &&
           options.maximum_extracted_text_bytes_per_document > 0U &&
           options.maximum_extracted_text_bytes_per_document <= kMaximumTextBytesHardLimit &&
           options.maximum_total_extracted_text_bytes > 0U &&
           options.maximum_total_extracted_text_bytes <= kMaximumTotalTextBytesHardLimit &&
           options.maximum_embedded_xml_bytes > 0U &&
           options.maximum_embedded_xml_bytes <= kMaximumEmbeddedXmlBytesHardLimit &&
           options.maximum_tokens_per_document > 0U &&
           options.maximum_tokens_per_document <= kMaximumTokensPerDocumentHardLimit &&
           options.maximum_total_tokens > 0U && options.maximum_total_tokens <= kMaximumTotalTokensHardLimit &&
           options.maximum_shingles_per_document > 0U &&
           options.maximum_shingles_per_document <= kMaximumShinglesPerDocumentHardLimit &&
           options.maximum_total_shingles > 0U &&
           options.maximum_total_shingles <= kMaximumTotalShinglesHardLimit &&
           options.maximum_pair_comparisons > 0U &&
           options.maximum_pair_comparisons <= kMaximumPairComparisonsHardLimit &&
           options.maximum_result_pairs > 0U && options.maximum_result_pairs <= kMaximumResultPairsHardLimit &&
           std::isfinite(options.minimum_similarity) && options.minimum_similarity > 0.0 &&
           options.minimum_similarity <= 1.0;
}

[[nodiscard]] bool is_utf8(std::string_view text) noexcept {
    if (text.empty()) {
        return true;
    }
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return false;
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t length = 0;
    u_strFromUTF8(nullptr, 0, &length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    return status == U_BUFFER_OVERFLOW_ERROR || U_SUCCESS(status);
}

[[nodiscard]] OperationResult<std::string> utf16_to_utf8(const UChar* input, std::int32_t input_length) {
    if (input_length == 0) {
        return std::string{};
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t needed = 0;
    u_strToUTF8(nullptr, 0, &needed, input, input_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "The document text encoding is invalid.");
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(needed), '\0');
    std::int32_t actual = 0;
    u_strToUTF8(result.data(), needed, &actual, input, input_length, &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "The document text encoding is invalid.");
    }
    result.resize(static_cast<std::size_t>(actual));
    return result;
}

[[nodiscard]] OperationResult<std::string> decode_text_bytes(std::span<const std::byte> bytes) {
    const auto byte_at = [&](std::size_t index) { return std::to_integer<unsigned char>(bytes[index]); };
    if (bytes.size() >= 2U && byte_at(0U) == 0xffU && byte_at(1U) == 0xfeU) {
        if ((bytes.size() - 2U) % 2U != 0U || bytes.size() > static_cast<std::size_t>(INT32_MAX)) {
            return failure(OperationErrorCode::invalid_input, "The UTF-16LE text file has an incomplete code unit.");
        }
        const std::size_t units = (bytes.size() - 2U) / 2U;
        std::vector<UChar> utf16(units + 1U);
        for (std::size_t index = 0U; index < units; ++index) {
            const std::uint16_t value = static_cast<std::uint16_t>(byte_at(2U + index * 2U)) |
                                        static_cast<std::uint16_t>(byte_at(3U + index * 2U) << 8U);
            utf16[index] = static_cast<UChar>(value);
        }
        return utf16_to_utf8(utf16.data(), static_cast<std::int32_t>(units));
    }
    if (bytes.size() >= 2U && byte_at(0U) == 0xfeU && byte_at(1U) == 0xffU) {
        if ((bytes.size() - 2U) % 2U != 0U || bytes.size() > static_cast<std::size_t>(INT32_MAX)) {
            return failure(OperationErrorCode::invalid_input, "The UTF-16BE text file has an incomplete code unit.");
        }
        const std::size_t units = (bytes.size() - 2U) / 2U;
        std::vector<UChar> utf16(units + 1U);
        for (std::size_t index = 0U; index < units; ++index) {
            const std::uint16_t value = static_cast<std::uint16_t>(byte_at(2U + index * 2U) << 8U) |
                                        static_cast<std::uint16_t>(byte_at(3U + index * 2U));
            utf16[index] = static_cast<UChar>(value);
        }
        return utf16_to_utf8(utf16.data(), static_cast<std::int32_t>(units));
    }

    std::size_t offset = bytes.size() >= 3U && byte_at(0U) == 0xefU && byte_at(1U) == 0xbbU && byte_at(2U) == 0xbfU
                             ? 3U
                             : 0U;
    const auto* text = bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data() + offset);
    const std::size_t text_size = bytes.size() - offset;
    const std::string_view view{text, text_size};
    if (!is_utf8(view)) {
        return failure(OperationErrorCode::invalid_input,
                       "Text files must use valid UTF-8 or carry a UTF-16 byte-order mark.");
    }
    return std::string{view};
}

[[nodiscard]] bool contains_ascii_case_insensitive(std::span<const std::byte> bytes, std::string_view needle) {
    if (needle.empty() || needle.size() > bytes.size()) {
        return false;
    }
    const auto lower = [](unsigned char value) noexcept {
        return value >= static_cast<unsigned char>('A') && value <= static_cast<unsigned char>('Z')
                   ? static_cast<unsigned char>(value + static_cast<unsigned char>('a' - 'A'))
                   : value;
    };
    std::vector<std::size_t> prefix(needle.size());
    for (std::size_t index = 1U, matched = 0U; index < needle.size(); ++index) {
        while (matched > 0U && lower(static_cast<unsigned char>(needle[index])) !=
                                    lower(static_cast<unsigned char>(needle[matched]))) {
            matched = prefix[matched - 1U];
        }
        if (lower(static_cast<unsigned char>(needle[index])) ==
            lower(static_cast<unsigned char>(needle[matched]))) {
            ++matched;
        }
        prefix[index] = matched;
    }
    std::size_t matched = 0U;
    for (const std::byte byte : bytes) {
        const unsigned char value = lower(std::to_integer<unsigned char>(byte));
        while (matched > 0U && value != lower(static_cast<unsigned char>(needle[matched]))) {
            matched = prefix[matched - 1U];
        }
        if (value == lower(static_cast<unsigned char>(needle[matched]))) {
            ++matched;
        }
        if (matched == needle.size()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_block_element(std::string_view name) noexcept {
    constexpr std::array<std::string_view, 22U> kBlockNames{
        "p", "h", "div", "section", "article", "li", "tr", "table", "title", "heading", "br",
        "para", "paragraph", "blockquote", "pre", "ul", "ol", "row", "body", "main", "address", "hr"};
    return std::find(kBlockNames.begin(), kBlockNames.end(), name) != kBlockNames.end() ||
           (name.size() == 2U && name[0] == 'h' && name[1] >= '1' && name[1] <= '6');
}

struct XmlWalkNode {
    pugi::xml_node node;
    std::size_t depth{};
    bool exit{};
};

[[nodiscard]] OperationResult<std::string> extract_xml_text(std::span<const std::byte> xml_bytes,
                                                             std::size_t maximum_text_bytes,
                                                             bool office_document, bool xhtml,
                                                             std::stop_token cancellation) {
    if (xml_bytes.empty() || xml_bytes.size() > static_cast<std::size_t>(INT32_MAX)) {
        return failure(OperationErrorCode::invalid_input, "The embedded document XML is empty or too large.");
    }
    if (contains_ascii_case_insensitive(xml_bytes, "<!doctype") ||
        contains_ascii_case_insensitive(xml_bytes, "<!entity")) {
        return failure(OperationErrorCode::invalid_input,
                       "Document XML declarations are not accepted by the local text extractor.");
    }
    pugi::xml_document document;
    const auto parsed = document.load_buffer(xml_bytes.data(), xml_bytes.size(),
                                             pugi::parse_default | pugi::parse_ws_pcdata);
    if (!parsed) {
        return failure(OperationErrorCode::invalid_input, "The embedded document XML is malformed.");
    }
    for (const auto child : document.children()) {
        if (child.type() == pugi::node_doctype) {
            return failure(OperationErrorCode::invalid_input,
                           "Document type declarations are not accepted by the local text extractor.");
        }
    }

    std::string text;
    text.reserve(std::min(maximum_text_bytes, xml_bytes.size()));
    std::vector<XmlWalkNode> pending;
    pending.push_back(XmlWalkNode{document, 0U, false});
    std::size_t visited = 0U;
    bool exceeded = false;
    const auto append = [&](std::string_view value) {
        if (value.size() > maximum_text_bytes - std::min(maximum_text_bytes, text.size())) {
            exceeded = true;
            return;
        }
        text.append(value);
    };

    while (!pending.empty()) {
        if ((visited & 0x0fffU) == 0U && cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document XML extraction was cancelled.");
        }
        XmlWalkNode current = pending.back();
        pending.pop_back();
        if (++visited > kMaximumXmlNodes || current.depth > kMaximumXmlDepth) {
            return failure(OperationErrorCode::invalid_input,
                           "Document XML exceeds the supported node or nesting limit.");
        }
        const pugi::xml_node node = current.node;
        if (current.exit) {
            const std::string_view name{node.name()};
            if (is_block_element(name.substr(name.rfind(':') == std::string_view::npos ? 0U : name.rfind(':') + 1U))) {
                append("\n");
            }
            if (exceeded) {
                return failure(OperationErrorCode::invalid_input,
                               "Extracted document text exceeds the configured byte limit.");
            }
            continue;
        }
        if (node.type() == pugi::node_pcdata || node.type() == pugi::node_cdata) {
            append(node.value());
            if (exceeded) {
                return failure(OperationErrorCode::invalid_input,
                               "Extracted document text exceeds the configured byte limit.");
            }
            continue;
        }
        if (node.type() != pugi::node_document && node.type() != pugi::node_element) {
            continue;
        }
        std::string_view name{node.name()};
        const std::size_t colon = name.rfind(':');
        const std::string_view local_name = colon == std::string_view::npos ? name : name.substr(colon + 1U);
        if (xhtml && (local_name == "script" || local_name == "style")) {
            continue;
        }
        if (office_document && (local_name == "del" || local_name == "instrText" || local_name == "script")) {
            continue;
        }
        if (office_document && local_name == "tab") {
            append(" ");
            continue;
        }
        if (office_document && (local_name == "line-break" || local_name == "br" || local_name == "cr")) {
            append("\n");
            continue;
        }
        if (office_document && local_name == "s") {
            append(" ");
            continue;
        }
        const bool block = is_block_element(local_name);
        if (block) {
            if (pending.size() >= kMaximumXmlNodes) {
                return failure(OperationErrorCode::invalid_input,
                               "Document XML exceeds the supported node or nesting limit.");
            }
            pending.push_back(XmlWalkNode{node, current.depth, true});
        }
        for (pugi::xml_node child = node.last_child(); child; child = child.previous_sibling()) {
            if (pending.size() >= kMaximumXmlNodes) {
                return failure(OperationErrorCode::invalid_input,
                               "Document XML exceeds the supported node or nesting limit.");
            }
            pending.push_back(XmlWalkNode{child, current.depth + 1U, false});
        }
    }
    return text;
}

[[nodiscard]] OperationResult<ArchiveReader> open_archive(std::span<const std::byte> bytes) {
    ArchiveReader reader{archive_read_new(), &archive_read_free};
    if (!reader) {
        return failure(OperationErrorCode::internal_error, "The office document reader could not be initialized.");
    }
    if (archive_read_support_filter_all(reader.get()) != ARCHIVE_OK ||
        archive_read_support_format_all(reader.get()) != ARCHIVE_OK ||
        archive_read_open_memory(reader.get(), bytes.data(), bytes.size()) != ARCHIVE_OK) {
        return failure(OperationErrorCode::invalid_input, "The office document is not a supported archive.");
    }
    return std::move(reader);
}

[[nodiscard]] OperationResult<std::vector<std::byte>> extract_office_xml(
    std::span<const std::byte> bytes, std::string_view wanted_path, std::size_t maximum_xml_bytes,
    std::stop_token cancellation) {
    ArchiveInspectorOptions archive_options;
    archive_options.maximum_input_bytes = std::min(bytes.size(), kArchiveInspectorMaximumInputBytes);
    archive_options.maximum_entries = kMaximumArchiveEntriesForOfficeFiles;
    archive_options.maximum_entry_bytes = kMaximumArchiveEntryBytesForOfficeFiles;
    archive_options.maximum_expanded_bytes = kMaximumArchiveExpandedBytesForOfficeFiles;
    archive_options.maximum_report_bytes = 8U << 20U;
    auto inspection = inspect_archive(bytes, archive_options, cancellation);
    if (std::holds_alternative<OperationError>(inspection)) {
        return std::get<OperationError>(std::move(inspection));
    }
    const auto& report = std::get<ArchiveInspectorReport>(inspection);
    if (!report.integrity_verified) {
        return failure(OperationErrorCode::invalid_input,
                       "The office document contains encrypted members that cannot be verified.");
    }
    std::size_t matching_parts = 0U;
    for (const auto& entry : report.entries) {
        if (entry.path == wanted_path) {
            ++matching_parts;
            if (!entry.extractable || entry.kind != ArchiveEntryKind::regular_file ||
                entry.declared_size > maximum_xml_bytes) {
                return failure(OperationErrorCode::invalid_input,
                               "The office document's main XML part is unsafe or exceeds its byte limit.");
            }
        }
    }
    if (matching_parts != 1U) {
        return failure(OperationErrorCode::invalid_input,
                       "The office document does not contain exactly one main text part.");
    }

    auto reader_result = open_archive(bytes);
    if (std::holds_alternative<OperationError>(reader_result)) {
        return std::get<OperationError>(std::move(reader_result));
    }
    ArchiveReader reader = std::get<ArchiveReader>(std::move(reader_result));
    std::array<std::byte, kReadChunkBytes> buffer{};
    std::size_t entry_count = 0U;
    while (true) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document extraction was cancelled.");
        }
        struct archive_entry* entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &entry);
        if (status == ARCHIVE_EOF) {
            break;
        }
        if (status != ARCHIVE_OK || entry == nullptr || ++entry_count > kMaximumArchiveEntriesForOfficeFiles) {
            return failure(OperationErrorCode::invalid_input, "The office document archive is damaged or too large.");
        }
        const char* pathname = archive_entry_pathname_utf8(entry);
        if (pathname == nullptr) {
            pathname = archive_entry_pathname(entry);
        }
        if (pathname != nullptr && std::string_view{pathname} == wanted_path) {
            std::vector<std::byte> xml;
            const la_int64_t declared = archive_entry_size(entry);
            if (declared < 0 || static_cast<std::uint64_t>(declared) > maximum_xml_bytes) {
                return failure(OperationErrorCode::invalid_input,
                               "The office document's main XML part exceeds its byte limit.");
            }
            xml.reserve(static_cast<std::size_t>(declared));
            while (true) {
                const la_ssize_t count = archive_read_data(reader.get(), buffer.data(), buffer.size());
                if (count == 0) {
                    break;
                }
                if (count < 0 || cancellation.stop_requested()) {
                    return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                                 : OperationErrorCode::invalid_input,
                                   cancellation.stop_requested() ? "Document extraction was cancelled."
                                                                 : "The office document XML part is damaged.");
                }
                const std::size_t amount = static_cast<std::size_t>(count);
                std::size_t next_size = 0U;
                if (!checked_add(xml.size(), amount, next_size) || next_size > maximum_xml_bytes) {
                    return failure(OperationErrorCode::invalid_input,
                                   "The office document XML part exceeds its byte limit.");
                }
                xml.insert(xml.end(), buffer.begin(),
                           buffer.begin() + static_cast<std::ptrdiff_t>(amount));
            }
            if (xml.size() != static_cast<std::size_t>(declared)) {
                return failure(OperationErrorCode::invalid_input,
                               "The office document XML part has an inconsistent declared size.");
            }
            return xml;
        }
        if (archive_read_data_skip(reader.get()) != ARCHIVE_OK) {
            return failure(OperationErrorCode::invalid_input, "The office document archive could not be read safely.");
        }
    }
    return failure(OperationErrorCode::invalid_input, "The office document's main text part is missing.");
}

[[nodiscard]] bool pdf_signature(std::span<const std::byte> bytes) noexcept {
    constexpr std::array<unsigned char, 5U> kPdfSignature{'%', 'P', 'D', 'F', '-'};
    const std::size_t limit = std::min<std::size_t>(bytes.size(), 1'024U);
    for (std::size_t offset = 0U; offset + kPdfSignature.size() <= limit; ++offset) {
        bool matches = true;
        for (std::size_t index = 0U; index < kPdfSignature.size(); ++index) {
            if (std::to_integer<unsigned char>(bytes[offset + index]) != kPdfSignature[index]) {
                matches = false;
                break;
            }
        }
        if (matches) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool image_signature_matches(std::span<const std::byte> bytes,
                                           const std::filesystem::path& path) {
    const std::string extension = extension_utf8(path);
    const auto at = [&](std::size_t index) { return std::to_integer<unsigned char>(bytes[index]); };
    if (extension == ".png") {
        constexpr std::array<unsigned char, 8U> signature{0x89U, 'P', 'N', 'G', 0x0dU, 0x0aU, 0x1aU, 0x0aU};
        return bytes.size() >= signature.size() &&
               std::equal(signature.begin(), signature.end(), bytes.begin(),
                          [](unsigned char expected, std::byte actual) {
                              return expected == std::to_integer<unsigned char>(actual);
                          });
    }
    if (extension == ".jpg" || extension == ".jpeg") {
        return bytes.size() >= 3U && at(0U) == 0xffU && at(1U) == 0xd8U && at(2U) == 0xffU;
    }
    if (extension == ".tif" || extension == ".tiff") {
        return bytes.size() >= 4U && ((at(0U) == 'I' && at(1U) == 'I' && at(2U) == 42U && at(3U) == 0U) ||
                                     (at(0U) == 'M' && at(1U) == 'M' && at(2U) == 0U && at(3U) == 42U));
    }
    if (extension == ".bmp") {
        return bytes.size() >= 2U && at(0U) == 'B' && at(1U) == 'M';
    }
    if (extension == ".webp") {
        return bytes.size() >= 12U && at(0U) == 'R' && at(1U) == 'I' && at(2U) == 'F' && at(3U) == 'F' &&
               at(8U) == 'W' && at(9U) == 'E' && at(10U) == 'B' && at(11U) == 'P';
    }
    return false;
}

void set_local_engine_failure(ExtractionOutcome& result, const OperationError& error,
                              std::string_view engine_name, std::stop_token cancellation) {
    if (error.code == OperationErrorCode::not_found) {
        result.status = NearDuplicateExtractionStatus::engine_unavailable;
        result.message = "The configured local " + std::string(engine_name) + " provider is unavailable.";
    } else {
        result.status = NearDuplicateExtractionStatus::extraction_failed;
        result.message = cancellation.stop_requested() || error.code == OperationErrorCode::cancelled
                             ? "Document extraction was cancelled."
                             : "The configured local " + std::string(engine_name) + " provider failed.";
    }
}

[[nodiscard]] ExtractionOutcome extract_document_text(const std::filesystem::path& path,
                                                       NearDuplicateDocumentFormat format,
                                                       std::span<const std::byte> bytes,
                                                       const NearDuplicateDocumentOptions& options,
                                                       std::stop_token cancellation) {
    ExtractionOutcome result;
    if (cancellation.stop_requested()) {
        result.status = NearDuplicateExtractionStatus::extraction_failed;
        result.message = "Document extraction was cancelled.";
        return result;
    }
    if (bytes.size() > options.maximum_file_bytes) {
        result.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
        result.message = "The file exceeds the configured input-size limit.";
        return result;
    }

    if (format == NearDuplicateDocumentFormat::plain_text) {
        auto decoded = decode_text_bytes(bytes);
        if (std::holds_alternative<OperationError>(decoded)) {
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The text encoding is unsupported or malformed.";
            return result;
        }
        result.text = std::get<std::string>(std::move(decoded));
        result.method = "local_text_decode";
    } else if (format == NearDuplicateDocumentFormat::xml) {
        auto extracted = extract_xml_text(bytes, options.maximum_extracted_text_bytes_per_document, false,
                                          extension_utf8(path) == ".xhtml", cancellation);
        if (std::holds_alternative<OperationError>(extracted)) {
            if (cancellation.stop_requested()) {
                result.status = NearDuplicateExtractionStatus::extraction_failed;
                result.message = "Document extraction was cancelled.";
                return result;
            }
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The XML document is malformed, unsafe, or exceeds extraction limits.";
            return result;
        }
        result.text = std::get<std::string>(std::move(extracted));
        result.method = extension_utf8(path) == ".xhtml" ? "local_xhtml_parse" : "local_xml_parse";
    } else if (format == NearDuplicateDocumentFormat::docx || format == NearDuplicateDocumentFormat::odt) {
        const std::string_view part = format == NearDuplicateDocumentFormat::docx ? "word/document.xml" : "content.xml";
        auto xml = extract_office_xml(bytes, part, options.maximum_embedded_xml_bytes, cancellation);
        if (std::holds_alternative<OperationError>(xml)) {
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = cancellation.stop_requested()
                                 ? "Document extraction was cancelled."
                                 : "The office document is damaged, encrypted, unsupported, or exceeds limits.";
            return result;
        }
        auto extracted = extract_xml_text(std::get<std::vector<std::byte>>(xml),
                                          options.maximum_extracted_text_bytes_per_document, true, false,
                                          cancellation);
        if (std::holds_alternative<OperationError>(extracted)) {
            if (cancellation.stop_requested()) {
                result.status = NearDuplicateExtractionStatus::extraction_failed;
                result.message = "Document extraction was cancelled.";
                return result;
            }
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The office document main text part is malformed or exceeds extraction limits.";
            return result;
        }
        result.text = std::get<std::string>(std::move(extracted));
        result.method = format == NearDuplicateDocumentFormat::docx ? "local_docx_main_body_xml"
                                                                   : "local_odt_content_xml";
    } else if (format == NearDuplicateDocumentFormat::pdf) {
        if (!pdf_signature(bytes)) {
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The file extension is PDF but the file signature is not recognized.";
            return result;
        }
        if (options.enable_local_ocr && options.pdf_document_extractor) {
            try {
                auto extracted = options.pdf_document_extractor(
                    bytes, options.maximum_extracted_text_bytes_per_document, cancellation);
                if (const auto* error = std::get_if<OperationError>(&extracted)) {
                    set_local_engine_failure(result, *error, "PDF/OCR", cancellation);
                    return result;
                }
                auto document = std::get<NearDuplicateLocalDocumentExtraction>(std::move(extracted));
                result.text = std::move(document.text);
                result.ocr_used = document.ocr_used;
                result.method = result.ocr_used ? "configured_local_pdf_text_and_ocr"
                                                : "configured_local_pdf_text_engine";
            } catch (...) {
                result.status = NearDuplicateExtractionStatus::extraction_failed;
                result.message = "The configured local PDF/OCR engine failed.";
                return result;
            }
        } else if (options.pdf_text_extractor) {
            try {
                auto extracted = options.pdf_text_extractor(
                    bytes, options.maximum_extracted_text_bytes_per_document, cancellation);
                if (const auto* error = std::get_if<OperationError>(&extracted)) {
                    set_local_engine_failure(result, *error, "PDF text", cancellation);
                    return result;
                }
                result.text = std::get<std::string>(std::move(extracted));
                result.method = "configured_local_pdf_text_engine";
            } catch (...) {
                result.status = NearDuplicateExtractionStatus::extraction_failed;
                result.message = "The configured local PDF text engine failed.";
                return result;
            }
        } else if (!(options.enable_local_ocr && options.local_ocr_extractor)) {
            result.status = NearDuplicateExtractionStatus::engine_unavailable;
            result.message = "PDF text extraction requires a configured local PDF engine or enabled OCR engine.";
            return result;
        }
        if (!(options.enable_local_ocr && options.pdf_document_extractor) && result.text.empty() &&
            options.enable_local_ocr && options.local_ocr_extractor) {
            try {
                auto extracted = options.local_ocr_extractor(
                    bytes, options.maximum_extracted_text_bytes_per_document, cancellation);
                if (const auto* error = std::get_if<OperationError>(&extracted)) {
                    set_local_engine_failure(result, *error, "OCR", cancellation);
                    return result;
                }
                result.text = std::get<std::string>(std::move(extracted));
                result.method = "configured_local_pdf_ocr";
                result.ocr_used = true;
            } catch (...) {
                result.status = NearDuplicateExtractionStatus::extraction_failed;
                result.message = "The configured local OCR engine failed.";
                return result;
            }
        }
    } else if (format == NearDuplicateDocumentFormat::image) {
        if (!image_signature_matches(bytes, path)) {
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The image extension and file signature do not match a supported raster format.";
            return result;
        }
        if (!options.enable_local_ocr || !options.local_ocr_extractor) {
            result.status = NearDuplicateExtractionStatus::engine_unavailable;
            result.message = "Image text extraction requires an explicitly enabled local OCR engine.";
            return result;
        }
        try {
            auto extracted = options.local_ocr_extractor(
                bytes, options.maximum_extracted_text_bytes_per_document, cancellation);
            if (const auto* error = std::get_if<OperationError>(&extracted)) {
                set_local_engine_failure(result, *error, "OCR", cancellation);
                return result;
            }
            result.text = std::get<std::string>(std::move(extracted));
            result.method = "configured_local_image_ocr";
            result.ocr_used = true;
        } catch (...) {
            result.status = NearDuplicateExtractionStatus::extraction_failed;
            result.message = "The configured local OCR engine failed.";
            return result;
        }
    } else {
        result.status = NearDuplicateExtractionStatus::unsupported_format;
        result.message = "No text extractor is implemented for this file type.";
        return result;
    }

    if (result.text.size() > options.maximum_extracted_text_bytes_per_document) {
        result.text.clear();
        result.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
        result.message = "Extracted text exceeds the configured per-document limit.";
        return result;
    }
    if (!is_utf8(result.text)) {
        result.text.clear();
        result.status = NearDuplicateExtractionStatus::extraction_failed;
        result.message = "The configured extractor did not return valid UTF-8 text.";
        return result;
    }
    result.status = result.text.empty() ? NearDuplicateExtractionStatus::no_extractable_text
                                        : NearDuplicateExtractionStatus::extracted;
    result.message = result.text.empty() ? "No searchable text was found in the supported document content."
                                         : "Text extracted locally.";
    return result;
}

[[nodiscard]] OperationResult<std::string> normalize_document_text(std::string_view text,
                                                                    std::stop_token cancellation) {
    if (text.size() > static_cast<std::size_t>(INT32_MAX)) {
        return failure(OperationErrorCode::invalid_input, "Extracted text exceeds the Unicode processing limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "Extracted text is not valid UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_utf16_length,
                  text.data(), static_cast<std::int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "Extracted text is not valid UTF-8.");
    }

    status = U_ZERO_ERROR;
    const UNormalizer2* normalizer = unorm2_getNFKCCasefoldInstance(&status);
    if (U_FAILURE(status) || normalizer == nullptr) {
        return failure(OperationErrorCode::internal_error, "Unicode normalization could not be initialized.");
    }
    status = U_ZERO_ERROR;
    const std::int32_t normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "Extracted text could not be normalized.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> normalized(static_cast<std::size_t>(normalized_length) + 1U);
    const std::int32_t actual_normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, normalized.data(),
                         static_cast<std::int32_t>(normalized.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::internal_error, "Extracted text could not be normalized.");
    }

    std::vector<UChar> cleaned;
    cleaned.reserve(static_cast<std::size_t>(actual_normalized_length));
    bool pending_space = false;
    std::size_t processed_codepoints = 0U;
    for (std::int32_t offset = 0; offset < actual_normalized_length;) {
        if ((processed_codepoints++ & 0x0fffU) == 0U && cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document normalization was cancelled.");
        }
        UChar32 codepoint = 0;
        U16_NEXT(normalized.data(), offset, actual_normalized_length, codepoint);
        const std::int8_t category = u_charType(codepoint);
        const bool mark = category == U_NON_SPACING_MARK || category == U_COMBINING_SPACING_MARK ||
                          category == U_ENCLOSING_MARK;
        if (u_isalnum(codepoint) || mark) {
            if (pending_space && !cleaned.empty()) {
                cleaned.push_back(static_cast<UChar>(' '));
            }
            pending_space = false;
            if (codepoint <= 0xffff) {
                cleaned.push_back(static_cast<UChar>(codepoint));
            } else {
                const UChar32 adjusted = codepoint - 0x10000;
                cleaned.push_back(static_cast<UChar>(0xd800 + (adjusted >> 10)));
                cleaned.push_back(static_cast<UChar>(0xdc00 + (adjusted & 0x3ff)));
            }
        } else {
            pending_space = true;
        }
    }
    return utf16_to_utf8(cleaned.data(), static_cast<std::int32_t>(cleaned.size()));
}

[[nodiscard]] std::uint64_t hash_token(const UChar* text, std::int32_t start, std::int32_t end) noexcept {
    std::uint64_t hash = kFnvOffset;
    for (std::int32_t index = start; index < end; ++index) {
        const auto unit = static_cast<std::uint16_t>(text[index]);
        hash ^= static_cast<std::uint8_t>(unit & 0xffU);
        hash *= kFnvPrime;
        hash ^= static_cast<std::uint8_t>((unit >> 8U) & 0xffU);
        hash *= kFnvPrime;
    }
    return hash;
}

[[nodiscard]] OperationResult<std::vector<std::uint64_t>> tokenize(std::string_view normalized_text,
                                                                   std::size_t maximum_tokens,
                                                                   std::stop_token cancellation) {
    std::vector<std::uint64_t> tokens;
    if (normalized_text.empty()) {
        return tokens;
    }
    if (normalized_text.size() > static_cast<std::size_t>(INT32_MAX)) {
        return failure(OperationErrorCode::invalid_input, "Normalized text exceeds the tokenizer limit.");
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, normalized_text.data(),
                  static_cast<std::int32_t>(normalized_text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "Normalized text could not be tokenized.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    std::int32_t actual_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &actual_length,
                  normalized_text.data(), static_cast<std::int32_t>(normalized_text.size()), &status);
    if (U_FAILURE(status)) {
        return failure(OperationErrorCode::invalid_input, "Normalized text could not be tokenized.");
    }
    UBreakIterator* raw_iterator = ubrk_open(UBRK_WORD, "und", utf16.data(), actual_length, &status);
    if (U_FAILURE(status) || raw_iterator == nullptr) {
        if (raw_iterator != nullptr) {
            ubrk_close(raw_iterator);
        }
        return failure(OperationErrorCode::internal_error, "The Unicode word-break engine could not be initialized.");
    }
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> iterator{raw_iterator, &ubrk_close};
    tokens.reserve(std::min<std::size_t>(maximum_tokens, normalized_text.size()));
    std::int32_t start = ubrk_first(iterator.get());
    std::size_t processed_segments = 0U;
    for (std::int32_t end = ubrk_next(iterator.get()); end != UBRK_DONE;
         start = end, end = ubrk_next(iterator.get())) {
        if ((processed_segments++ & 0x0fffU) == 0U && cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document tokenization was cancelled.");
        }
        if (ubrk_getRuleStatus(iterator.get()) == UBRK_WORD_NONE) {
            continue;
        }
        if (tokens.size() >= maximum_tokens) {
            return failure(OperationErrorCode::invalid_input, "The document exceeds the configured token limit.");
        }
        tokens.push_back(hash_token(utf16.data(), start, end));
    }
    return tokens;
}

[[nodiscard]] std::uint64_t mix64(std::uint64_t value) noexcept {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}

[[nodiscard]] std::uint64_t hash_shingle(std::span<const std::uint64_t> tokens) noexcept {
    std::uint64_t hash = kFnvOffset;
    for (const std::uint64_t token : tokens) {
        for (unsigned int shift = 0U; shift < 64U; shift += 8U) {
            hash ^= static_cast<std::uint8_t>((token >> shift) & 0xffU);
            hash *= kFnvPrime;
        }
    }
    return hash;
}

[[nodiscard]] OperationResult<DocumentFingerprint> fingerprint_tokens(std::span<const std::uint64_t> tokens,
                                                                      std::size_t maximum_shingles,
                                                                      std::stop_token cancellation) {
    DocumentFingerprint result;
    result.values.fill(std::numeric_limits<std::uint64_t>::max());
    if (tokens.empty() || maximum_shingles == 0U) {
        return result;
    }
    const std::size_t all_shingles = tokens.size() < kTokenShingleWidth
                                         ? 1U
                                         : tokens.size() - kTokenShingleWidth + 1U;
    const std::size_t sampled_shingles = std::min(all_shingles, maximum_shingles);
    result.shingle_count = sampled_shingles;
    for (std::size_t sample = 0U; sample < sampled_shingles; ++sample) {
        if ((sample & 0x00ffU) == 0U && cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document fingerprinting was cancelled.");
        }
        const std::size_t start = sampled_shingles == all_shingles
                                      ? sample
                                      : sampled_shingles == 1U
                                            ? (all_shingles - 1U) / 2U
                                            : static_cast<std::size_t>(
                                                  (static_cast<std::uint64_t>(sample) *
                                                   static_cast<std::uint64_t>(all_shingles - 1U)) /
                                                  static_cast<std::uint64_t>(sampled_shingles - 1U));
        const std::size_t width = tokens.size() < kTokenShingleWidth ? tokens.size() : kTokenShingleWidth;
        const std::uint64_t shingle = hash_shingle(tokens.subspan(start, width));
        for (std::size_t permutation = 0U; permutation < result.values.size(); ++permutation) {
            const std::uint64_t seed = kMinHashSeed + static_cast<std::uint64_t>(permutation) *
                                                           0x9e3779b97f4a7c15ULL;
            result.values[permutation] = std::min(result.values[permutation], mix64(shingle ^ seed));
        }
    }
    return result;
}

[[nodiscard]] double similarity(const std::array<std::uint64_t, kNearDuplicateFingerprintSize>& left,
                                const std::array<std::uint64_t, kNearDuplicateFingerprintSize>& right) noexcept {
    std::size_t equal = 0U;
    for (std::size_t index = 0U; index < left.size(); ++index) {
        equal += left[index] == right[index] ? 1U : 0U;
    }
    return static_cast<double>(equal) / static_cast<double>(left.size());
}

[[nodiscard]] ExtractionOutcome failed_outcome(NearDuplicateExtractionStatus status, std::string message) {
    ExtractionOutcome result;
    result.status = status;
    result.message = std::move(message);
    return result;
}

[[nodiscard]] OperationResult<std::vector<std::byte>> read_bounded_file(const std::filesystem::path& path,
                                                                         std::size_t maximum_bytes,
                                                                         std::stop_token cancellation) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error) {
        return failure(OperationErrorCode::io_error, "A document path could not be inspected.");
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return failure(OperationErrorCode::permission_denied,
                       "Only regular files are accepted; links and devices are skipped.");
    }
    const std::uintmax_t file_size = std::filesystem::file_size(path, error);
    if (error) {
        return failure(OperationErrorCode::io_error, "A document size could not be read.");
    }
    if (file_size > maximum_bytes) {
        return failure(OperationErrorCode::invalid_input, "The file exceeds the configured input-size limit.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return failure(OperationErrorCode::io_error, "A document could not be opened for reading.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(file_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Document reading was cancelled.");
        }
        const std::size_t amount = std::min(kReadChunkBytes, bytes.size() - offset);
        input.read(reinterpret_cast<char*>(bytes.data() + offset), static_cast<std::streamsize>(amount));
        if (input.gcount() != static_cast<std::streamsize>(amount)) {
            return failure(OperationErrorCode::io_error, "A document changed or became unreadable while being read.");
        }
        offset += amount;
    }
    return bytes;
}

} // namespace

OperationResult<NearDuplicateDocumentReport>
find_near_duplicate_documents(std::span<const std::filesystem::path> paths,
                              const NearDuplicateDocumentOptions& options, std::stop_token cancellation) {
    if (!options_valid(options)) {
        return failure(OperationErrorCode::invalid_input,
                       "Near-duplicate document limits are invalid or exceed their hard caps.");
    }
    if (paths.size() > options.maximum_documents) {
        return failure(OperationErrorCode::invalid_input,
                       "The input contains more documents than the configured batch limit.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Near-duplicate document analysis was cancelled.");
    }

    NearDuplicateDocumentReport report;
    report.documents.reserve(paths.size());
    for (const auto& path : paths) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Near-duplicate document analysis was cancelled.");
        }
        NearDuplicateDocumentRecord record;
        record.path = path;
        record.format = format_from_path(path);
        record.fingerprint.fill(std::numeric_limits<std::uint64_t>::max());
        if (record.format == NearDuplicateDocumentFormat::unsupported) {
            record.status = NearDuplicateExtractionStatus::unsupported_format;
            record.message = "The file extension is not in the supported local extraction list.";
            report.documents.push_back(std::move(record));
            continue;
        }

        const std::size_t remaining_input = options.maximum_total_input_bytes -
                                            std::min(options.maximum_total_input_bytes, report.input_bytes_read);
        const std::size_t file_limit = std::min(options.maximum_file_bytes, remaining_input);
        auto bytes_result = read_bounded_file(path, file_limit, cancellation);
        if (std::holds_alternative<OperationError>(bytes_result)) {
            const auto& error = std::get<OperationError>(bytes_result);
            if (error.code == OperationErrorCode::cancelled) {
                return error;
            }
            const auto status = error.code == OperationErrorCode::invalid_input
                                    ? NearDuplicateExtractionStatus::resource_limit_exceeded
                                    : NearDuplicateExtractionStatus::extraction_failed;
            record.status = status;
            record.message = error.message;
            report.documents.push_back(std::move(record));
            continue;
        }
        auto bytes = std::get<std::vector<std::byte>>(std::move(bytes_result));
        std::size_t next_input_bytes = 0U;
        if (!checked_add(report.input_bytes_read, bytes.size(), next_input_bytes) ||
            next_input_bytes > options.maximum_total_input_bytes) {
            record.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
            record.message = "The batch exceeds the configured total input-byte limit.";
            report.documents.push_back(std::move(record));
            continue;
        }
        report.input_bytes_read = next_input_bytes;

        ExtractionOutcome extraction = extract_document_text(path, record.format, bytes, options, cancellation);
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Near-duplicate document analysis was cancelled.");
        }
        record.status = extraction.status;
        record.message = std::move(extraction.message);
        record.extraction_method = std::move(extraction.method);
        record.ocr_used = extraction.ocr_used;
        if (record.ocr_used) {
            ++report.documents_using_ocr;
        }
        if (extraction.status != NearDuplicateExtractionStatus::extracted) {
            report.documents.push_back(std::move(record));
            continue;
        }
        if (extraction.text.size() > options.maximum_extracted_text_bytes_per_document) {
            record.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
            record.message = "Extracted text exceeds the configured per-document limit.";
            report.documents.push_back(std::move(record));
            continue;
        }
        std::size_t next_text_bytes = 0U;
        if (!checked_add(report.extracted_text_bytes, extraction.text.size(), next_text_bytes) ||
            next_text_bytes > options.maximum_total_extracted_text_bytes) {
            record.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
            record.message = "The batch exceeds the configured total extracted-text limit.";
            report.documents.push_back(std::move(record));
            continue;
        }
        report.extracted_text_bytes = next_text_bytes;
        record.extracted_text_bytes = extraction.text.size();
        ++report.documents_with_text;

        auto normalized_result = normalize_document_text(extraction.text, cancellation);
        if (std::holds_alternative<OperationError>(normalized_result)) {
            if (std::get<OperationError>(normalized_result).code == OperationErrorCode::cancelled) {
                return std::get<OperationError>(std::move(normalized_result));
            }
            record.status = NearDuplicateExtractionStatus::extraction_failed;
            record.message = "Extracted text could not be normalized safely.";
            report.documents.push_back(std::move(record));
            continue;
        }
        std::string normalized = std::get<std::string>(std::move(normalized_result));
        if (normalized.size() > options.maximum_extracted_text_bytes_per_document) {
            record.status = NearDuplicateExtractionStatus::resource_limit_exceeded;
            record.message = "Normalized text exceeds the configured per-document limit.";
            report.documents.push_back(std::move(record));
            continue;
        }
        const std::size_t remaining_tokens = options.maximum_total_tokens -
                                             std::min(options.maximum_total_tokens, report.total_tokens);
        const std::size_t token_limit = std::min(options.maximum_tokens_per_document, remaining_tokens);
        auto tokens_result = tokenize(normalized, token_limit, cancellation);
        if (std::holds_alternative<OperationError>(tokens_result)) {
            if (std::get<OperationError>(tokens_result).code == OperationErrorCode::cancelled) {
                return std::get<OperationError>(std::move(tokens_result));
            }
            record.status = NearDuplicateExtractionStatus::fingerprint_limit_exceeded;
            record.message = "The document or batch exceeds the configured tokenization limit.";
            report.fingerprints_truncated = true;
            report.documents.push_back(std::move(record));
            continue;
        }
        auto tokens = std::get<std::vector<std::uint64_t>>(std::move(tokens_result));
        if (tokens.empty()) {
            record.status = NearDuplicateExtractionStatus::no_extractable_text;
            record.message = "The extracted content contains no searchable Unicode words or numbers.";
            report.documents.push_back(std::move(record));
            continue;
        }
        std::size_t next_tokens = 0U;
        if (!checked_add(report.total_tokens, tokens.size(), next_tokens) ||
            next_tokens > options.maximum_total_tokens) {
            record.status = NearDuplicateExtractionStatus::fingerprint_limit_exceeded;
            record.message = "The batch exceeds the configured total-token limit.";
            report.fingerprints_truncated = true;
            report.documents.push_back(std::move(record));
            continue;
        }
        report.total_tokens = next_tokens;
        record.token_count = tokens.size();
        auto fingerprint_result = fingerprint_tokens(tokens, options.maximum_shingles_per_document, cancellation);
        if (std::holds_alternative<OperationError>(fingerprint_result)) {
            return std::get<OperationError>(std::move(fingerprint_result));
        }
        const auto fingerprint = std::get<DocumentFingerprint>(std::move(fingerprint_result));
        std::size_t next_shingles = 0U;
        if (!checked_add(report.total_fingerprint_shingles, fingerprint.shingle_count, next_shingles) ||
            next_shingles > options.maximum_total_shingles) {
            record.status = NearDuplicateExtractionStatus::fingerprint_limit_exceeded;
            record.message = "The batch exceeds the configured fingerprint work limit.";
            report.fingerprints_truncated = true;
            report.documents.push_back(std::move(record));
            continue;
        }
        report.total_fingerprint_shingles = next_shingles;
        record.fingerprint = fingerprint.values;
        record.fingerprint_shingle_count = fingerprint.shingle_count;
        record.status = NearDuplicateExtractionStatus::extracted;
        record.message = "Text extracted and fingerprinted locally.";
        report.documents.push_back(std::move(record));
    }

    std::vector<std::size_t> eligible;
    eligible.reserve(report.documents_with_text);
    for (std::size_t index = 0U; index < report.documents.size(); ++index) {
        if (report.documents[index].status == NearDuplicateExtractionStatus::extracted &&
            report.documents[index].fingerprint_shingle_count > 0U) {
            eligible.push_back(index);
        }
    }
    bool stop_comparison = false;
    for (std::size_t left = 0U; left < eligible.size() && !stop_comparison; ++left) {
        for (std::size_t right = left + 1U; right < eligible.size(); ++right) {
            if (cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Near-duplicate document analysis was cancelled.");
            }
            if (report.pair_comparisons >= options.maximum_pair_comparisons) {
                report.pair_comparisons_truncated = true;
                stop_comparison = true;
                break;
            }
            ++report.pair_comparisons;
            const std::size_t left_index = eligible[left];
            const std::size_t right_index = eligible[right];
            const double score = similarity(report.documents[left_index].fingerprint,
                                            report.documents[right_index].fingerprint);
            if (score < options.minimum_similarity) {
                continue;
            }
            if (report.similar_pairs.size() >= options.maximum_result_pairs) {
                report.result_pairs_truncated = true;
                continue;
            }
            report.similar_pairs.push_back(NearDuplicateDocumentPair{left_index, right_index, score});
        }
    }

    std::vector<std::size_t> parent(report.documents.size());
    for (std::size_t index = 0U; index < parent.size(); ++index) {
        parent[index] = index;
    }
    const auto root_of = [&](std::size_t value) {
        std::size_t root = value;
        while (parent[root] != root) {
            root = parent[root];
        }
        while (parent[value] != value) {
            const std::size_t next = parent[value];
            parent[value] = root;
            value = next;
        }
        return root;
    };
    std::vector<unsigned char> connected(report.documents.size(), 0U);
    for (const auto& pair : report.similar_pairs) {
        connected[pair.left_document_index] = 1U;
        connected[pair.right_document_index] = 1U;
        const std::size_t left_root = root_of(pair.left_document_index);
        const std::size_t right_root = root_of(pair.right_document_index);
        if (left_root != right_root) {
            parent[right_root] = left_root;
        }
    }
    std::vector<std::size_t> group_by_root(report.documents.size(), report.documents.size());
    for (std::size_t member = 0U; member < connected.size(); ++member) {
        if (connected[member] == 0U) {
            continue;
        }
        const std::size_t root = root_of(member);
        if (group_by_root[root] == report.documents.size()) {
            group_by_root[root] = report.groups.size();
            report.groups.emplace_back();
        }
        report.groups[group_by_root[root]].document_indexes.push_back(member);
    }
    std::sort(report.similar_pairs.begin(), report.similar_pairs.end(),
              [](const NearDuplicateDocumentPair& left, const NearDuplicateDocumentPair& right) {
                  if (left.similarity != right.similarity) {
                      return left.similarity > right.similarity;
                  }
                  if (left.left_document_index != right.left_document_index) {
                      return left.left_document_index < right.left_document_index;
                  }
                  return left.right_document_index < right.right_document_index;
              });
    return report;
}

std::string_view to_string(NearDuplicateDocumentFormat format) noexcept {
    switch (format) {
    case NearDuplicateDocumentFormat::plain_text:
        return "plain_text";
    case NearDuplicateDocumentFormat::xml:
        return "xml";
    case NearDuplicateDocumentFormat::docx:
        return "docx";
    case NearDuplicateDocumentFormat::odt:
        return "odt";
    case NearDuplicateDocumentFormat::pdf:
        return "pdf";
    case NearDuplicateDocumentFormat::image:
        return "image";
    case NearDuplicateDocumentFormat::unsupported:
        return "unsupported";
    }
    return "unsupported";
}

std::string_view to_string(NearDuplicateExtractionStatus status) noexcept {
    switch (status) {
    case NearDuplicateExtractionStatus::extracted:
        return "extracted";
    case NearDuplicateExtractionStatus::no_extractable_text:
        return "no_extractable_text";
    case NearDuplicateExtractionStatus::unsupported_format:
        return "unsupported_format";
    case NearDuplicateExtractionStatus::engine_unavailable:
        return "engine_unavailable";
    case NearDuplicateExtractionStatus::extraction_failed:
        return "extraction_failed";
    case NearDuplicateExtractionStatus::resource_limit_exceeded:
        return "resource_limit_exceeded";
    case NearDuplicateExtractionStatus::fingerprint_limit_exceeded:
        return "fingerprint_limit_exceeded";
    }
    return "extraction_failed";
}

} // namespace nudglet::diagnostics
