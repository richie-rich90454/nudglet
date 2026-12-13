// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ai_provenance_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::AiProvenanceContainer;
using nudglet::diagnostics::AiProvenanceFindingKind;
using nudglet::diagnostics::AiProvenanceInspectorOptions;
using nudglet::diagnostics::AiProvenanceInspectorReport;
using nudglet::diagnostics::AiProvenanceStatus;
using nudglet::diagnostics::C2paManifestBlock;
using nudglet::diagnostics::C2paSignatureVerification;
using nudglet::diagnostics::inspect_ai_image_provenance;

void append_be16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value >> 8U));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

void append_be32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value >> 24U));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

void append_le32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>(value >> 24U));
}

void append_le16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>(value >> 8U));
}

std::uint32_t png_crc(std::string_view type, std::string_view payload) {
    std::uint32_t crc = 0xFFFF'FFFFU;
    const auto update = [&crc](std::uint8_t value) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    };
    for (const char value : type) update(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
    for (const char value : payload) update(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
    return crc ^ 0xFFFF'FFFFU;
}

void append_png_chunk(std::string& png, std::string_view type, std::string_view payload) {
    append_be32(png, static_cast<std::uint32_t>(payload.size()));
    png.append(type);
    png.append(payload);
    append_be32(png, png_crc(type, payload));
}

std::string make_tiff_with_software();

std::string jpeg_segment(std::uint8_t marker, std::string_view payload) {
    std::string result;
    result.push_back(static_cast<char>(0xFFU));
    result.push_back(static_cast<char>(marker));
    append_be16(result, static_cast<std::uint16_t>(payload.size() + 2U));
    result.append(payload);
    return result;
}

std::string make_jpeg(std::string_view xmp, bool with_c2pa = false) {
    std::string jpeg("\xFF\xD8", 2U);
    const std::string xmp_prefix("http://ns.adobe.com/xap/1.0/\0", 29U);
    jpeg += jpeg_segment(0xE1U, xmp_prefix + std::string(xmp));
    if (with_c2pa) {
        jpeg += jpeg_segment(0xEBU, "JP sequence 1 jumb c2pa manifest signature");
        jpeg += jpeg_segment(0xEBU, "JP sequence 2 continuation");
    }
    const std::string scan("\x01\x01\0\0\x3F\0", 6U);
    jpeg += jpeg_segment(0xDAU, scan);
    jpeg.append("pixels\xFF\xD9", 8U);
    return jpeg;
}

std::string fixture_md5(std::string_view input) {
    constexpr std::array<std::uint32_t, 64U> shifts{
        7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U,
        5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U,
        4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U,
        6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U};
    constexpr std::array<std::uint32_t, 64U> constants{
        0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU, 0xf57c0fafU, 0x4787c62aU,
        0xa8304613U, 0xfd469501U, 0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
        0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U, 0xf61e2562U, 0xc040b340U,
        0x265e5a51U, 0xe9b6c7aaU, 0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
        0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU, 0xa9e3e905U, 0xfcefa3f8U,
        0x676f02d9U, 0x8d2a4c8aU, 0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
        0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U, 0x289b7ec6U, 0xeaa127faU,
        0xd4ef3085U, 0x04881d05U, 0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
        0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U, 0x655b59c3U, 0x8f0ccc92U,
        0xffeff47dU, 0x85845dd1U, 0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
        0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U};
    const auto padded_size = ((input.size() + 8U) / 64U + 1U) * 64U;
    std::vector<std::uint8_t> message(padded_size, 0U);
    for (std::size_t index = 0U; index < input.size(); ++index) {
        message[index] = static_cast<std::uint8_t>(static_cast<unsigned char>(input[index]));
    }
    message[input.size()] = 0x80U;
    const auto bit_length = static_cast<std::uint64_t>(input.size()) * 8U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        message[padded_size - 8U + index] = static_cast<std::uint8_t>(bit_length >> (index * 8U));
    }
    std::uint32_t a0 = 0x67452301U, b0 = 0xefcdab89U, c0 = 0x98badcfeU, d0 = 0x10325476U;
    for (std::size_t block = 0U; block < message.size(); block += 64U) {
        std::array<std::uint32_t, 16U> words{};
        for (std::size_t word = 0U; word < words.size(); ++word) {
            const auto base = block + word * 4U;
            words[word] = static_cast<std::uint32_t>(message[base]) |
                          (static_cast<std::uint32_t>(message[base + 1U]) << 8U) |
                          (static_cast<std::uint32_t>(message[base + 2U]) << 16U) |
                          (static_cast<std::uint32_t>(message[base + 3U]) << 24U);
        }
        auto a = a0, b = b0, c = c0, d = d0;
        for (std::size_t index = 0U; index < 64U; ++index) {
            std::uint32_t function{};
            std::size_t word_index{};
            if (index < 16U) { function = (b & c) | (~b & d); word_index = index; }
            else if (index < 32U) { function = (d & b) | (~d & c); word_index = (5U * index + 1U) % 16U; }
            else if (index < 48U) { function = b ^ c ^ d; word_index = (3U * index + 5U) % 16U; }
            else { function = c ^ (b | ~d); word_index = (7U * index) % 16U; }
            const auto next = d;
            d = c;
            c = b;
            b += std::rotl(a + function + constants[index] + words[word_index],
                           static_cast<int>(shifts[index]));
            a = next;
        }
        a0 += a; b0 += b; c0 += c; d0 += d;
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (const auto word : {a0, b0, c0, d0}) {
        for (std::size_t byte = 0U; byte < 4U; ++byte) {
            const auto value = static_cast<std::uint8_t>(word >> (byte * 8U));
            result.push_back(hex[value >> 4U]);
            result.push_back(hex[value & 0x0FU]);
        }
    }
    return result;
}

std::string extended_xmp_segment(std::string_view guid, std::uint32_t total_length,
                                std::uint32_t offset, std::string_view fragment) {
    std::string payload("http://ns.adobe.com/xmp/extension/", 34U);
    payload.append(guid);
    append_be32(payload, total_length);
    append_be32(payload, offset);
    payload.append(fragment);
    return jpeg_segment(0xE1U, payload);
}

std::string make_jpeg_with_extended_xmp(const std::vector<std::string>& segments) {
    std::string jpeg("\xFF\xD8", 2U);
    for (const auto& segment : segments) jpeg.append(segment);
    const std::string scan("\x01\x01\0\0\x3F\0", 6U);
    jpeg += jpeg_segment(0xDAU, scan);
    jpeg.append("pixels\xFF\xD9", 8U);
    return jpeg;
}

std::string make_png(std::string_view xmp = {}, bool with_c2pa = false, bool with_exif = false) {
    std::string png("\x89PNG\r\n\x1A\n", 8U);
    std::string header;
    append_be32(header, 1U);
    append_be32(header, 1U);
    header.append("\x08\x02\0\0\0", 5U);
    append_png_chunk(png, "IHDR", header);
    if (with_c2pa) append_png_chunk(png, "caBX", "jumb c2pa manifest bytes");
    if (with_exif) append_png_chunk(png, "eXIf", make_tiff_with_software());
    if (!xmp.empty()) {
        std::string itxt("XML:com.adobe.xmp\0", 18U);
        itxt.append("\0\0\0\0", 4U); // Uncompressed, method 0, empty language and translated keyword.
        itxt.append(xmp);
        append_png_chunk(png, "iTXt", itxt);
    }
    append_png_chunk(png, "IEND", {});
    return png;
}

std::string webp_chunk(std::string_view type, std::string_view payload) {
    std::string chunk(type);
    append_le32(chunk, static_cast<std::uint32_t>(payload.size()));
    chunk.append(payload);
    if ((payload.size() & 1U) != 0U) chunk.push_back('\0');
    return chunk;
}

std::string make_webp(std::string_view xmp = {}, bool with_c2pa = false, bool with_exif = false) {
    std::string body("WEBP", 4U);
    if (with_c2pa) body += webp_chunk("C2PA", "jumb c2pa signed assertions");
    if (!xmp.empty()) body += webp_chunk("XMP ", xmp);
    if (with_exif) body += webp_chunk("EXIF", make_tiff_with_software());
    std::string webp("RIFF", 4U);
    append_le32(webp, static_cast<std::uint32_t>(body.size()));
    webp += body;
    return webp;
}

std::string make_tiff_with_software() {
    std::string tiff("II*\0", 4U);
    append_le32(tiff, 8U);
    append_le16(tiff, 1U);
    append_le16(tiff, 305U);
    append_le16(tiff, 2U);
    append_le32(tiff, 4U);
    tiff.append("AI Tool\0", 4U); // Inline ASCII bytes: "AI T".
    append_le32(tiff, 0U);
    return tiff;
}

std::string make_svg() {
    return "<svg xmlns=\"http://www.w3.org/2000/svg\"><metadata>"
           "<xmp:CreatorTool><![CDATA[SVG Renderer]]></xmp:CreatorTool>"
           "<photoshop:DigitalSourceType>trainedAlgorithmicMedia</photoshop:DigitalSourceType>"
           "</metadata></svg>";
}

std::vector<std::byte> as_bytes(std::string_view text) {
    std::vector<std::byte> result;
    result.reserve(text.size());
    for (const auto value : text) result.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    return result;
}

AiProvenanceInspectorReport report_of(const OperationResult<AiProvenanceInspectorReport>& result) {
    REQUIRE(std::holds_alternative<AiProvenanceInspectorReport>(result));
    return std::get<AiProvenanceInspectorReport>(result);
}

OperationError error_of(const OperationResult<AiProvenanceInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

const nudglet::diagnostics::AiProvenanceFinding* find_kind(
    const AiProvenanceInspectorReport& report, AiProvenanceFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) return &finding;
    }
    return nullptr;
}

TEST_CASE("JPEG XMP reports explicit source type, generator, and editing history as unverified") {
    const std::string xmp =
        "<rdf:RDF><rdf:Description xmp:CreatorTool=\"Studio &amp; Render\" "
        "photoshop:DigitalSourceType=\"trainedAlgorithmicMedia\">"
        "<xmpMM:History><rdf:li stEvt:action=\"saved\" stEvt:softwareAgent=\"Studio 4\"/>"
        "</xmpMM:History></rdf:Description></rdf:RDF>";
    const auto jpeg = make_jpeg(xmp);
    const auto input = as_bytes(jpeg);
    const auto report = report_of(inspect_ai_image_provenance(input));

    CHECK(report.container == AiProvenanceContainer::jpeg);
    CHECK(report.metadata_scan_complete);
    CHECK(report.generation_metadata_status == AiProvenanceStatus::unverified);
    CHECK(report.editing_information_status == AiProvenanceStatus::unverified);
    CHECK(report.embedded_tool_identifier_status == AiProvenanceStatus::unverified);
    CHECK(report.c2pa_credential_status == AiProvenanceStatus::missing);
    CHECK(report.signature_status == AiProvenanceStatus::missing);
    CHECK(report.metadata_values_exposed);
    CHECK_FALSE(report.pixel_content_decoded);
    REQUIRE(find_kind(report, AiProvenanceFindingKind::digital_source_type) != nullptr);
    REQUIRE(find_kind(report, AiProvenanceFindingKind::generation_tool) != nullptr);
    REQUIRE(find_kind(report, AiProvenanceFindingKind::editing_history) != nullptr);
    const auto* creator = find_kind(report, AiProvenanceFindingKind::generation_tool);
    REQUIRE(creator != nullptr);
    CHECK(creator->value == "Studio & Render");
    CHECK(as_bytes(jpeg) == input);
}

TEST_CASE("JPEG Extended XMP reassembles integrity checked fragments and reports exact source spans") {
    CHECK(fixture_md5("abc") == "900150983cd24fb0d6963f7d28e17f72");
    const std::string packet =
        "<x:xmpmeta><xmp:CreatorTool>Extended</xmp:CreatorTool></x:xmpmeta>";
    const auto value_begin = packet.find("Extended");
    const auto first_cut = value_begin + 2U;
    const auto second_cut = value_begin + 5U;
    const auto guid = fixture_md5(packet);
    const std::vector<std::string> segments{
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()),
                             static_cast<std::uint32_t>(second_cut), packet.substr(second_cut)),
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()), 0U,
                             packet.substr(0U, first_cut)),
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()),
                             static_cast<std::uint32_t>(first_cut),
                             packet.substr(first_cut, second_cut - first_cut))};
    const auto jpeg = make_jpeg_with_extended_xmp(segments);
    const auto report = report_of(inspect_ai_image_provenance(as_bytes(jpeg)));

    CHECK(report.metadata_scan_complete);
    CHECK(report.generation_metadata_status == AiProvenanceStatus::unverified);
    const auto* creator = find_kind(report, AiProvenanceFindingKind::generation_tool);
    REQUIRE(creator != nullptr);
    CHECK(creator->value == "Extended");
    REQUIRE(creator->byte_spans.size() == 3U);
    CHECK(creator->byte_offset == 0U);
    CHECK(creator->byte_count == 0U);
    std::string located_value;
    for (const auto& span : creator->byte_spans) {
        located_value.append(jpeg.substr(static_cast<std::size_t>(span.byte_offset),
                                         static_cast<std::size_t>(span.byte_count)));
    }
    CHECK(located_value == "Extended");
    CHECK(std::find(report.limitations.begin(), report.limitations.end(),
                    "Extended XMP GUIDs are checked with MD5 for packet integrity; this does not authenticate the metadata.") !=
          report.limitations.end());
}

TEST_CASE("JPEG Extended XMP rejects incomplete, overlapping, inconsistent, malformed, oversized, and altered sets") {
    const std::string packet = "<xmp:CreatorTool>Extended</xmp:CreatorTool>";
    const auto guid = fixture_md5(packet);
    const auto middle = packet.size() / 2U;
    const auto inspect_segments = [](const std::vector<std::string>& segments) {
        return report_of(inspect_ai_image_provenance(as_bytes(make_jpeg_with_extended_xmp(segments))));
    };
    const auto has_property = [](const AiProvenanceInspectorReport& report, std::string_view property) {
        return std::any_of(report.findings.begin(), report.findings.end(), [property](const auto& finding) {
            return finding.kind == AiProvenanceFindingKind::unsupported_metadata && finding.property == property;
        });
    };

    const auto incomplete = inspect_segments({extended_xmp_segment(
        guid, static_cast<std::uint32_t>(packet.size()), 0U, packet.substr(0U, middle))});
    CHECK_FALSE(incomplete.metadata_scan_complete);
    CHECK(incomplete.generation_metadata_status == AiProvenanceStatus::unsupported);
    CHECK(has_property(incomplete, "incomplete extended XMP fragment set"));

    const auto overlap = inspect_segments({
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()), 0U, packet.substr(0U, middle)),
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()),
                             static_cast<std::uint32_t>(middle - 1U), packet.substr(middle - 1U))});
    CHECK_FALSE(overlap.metadata_scan_complete);
    CHECK(has_property(overlap, "overlapping extended XMP fragments"));

    const auto inconsistent = inspect_segments({
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size()), 0U, packet.substr(0U, middle)),
        extended_xmp_segment(guid, static_cast<std::uint32_t>(packet.size() + 1U),
                             static_cast<std::uint32_t>(middle), packet.substr(middle))});
    CHECK_FALSE(inconsistent.metadata_scan_complete);
    CHECK(has_property(inconsistent, "inconsistent extended XMP fragment lengths"));

    auto malformed_guid = guid;
    malformed_guid[0] = 'z';
    const auto malformed = inspect_segments({extended_xmp_segment(
        malformed_guid, static_cast<std::uint32_t>(packet.size()), 0U, packet)});
    CHECK_FALSE(malformed.metadata_scan_complete);
    CHECK(has_property(malformed, "malformed extended XMP GUID"));

    const auto malformed_range = inspect_segments({extended_xmp_segment(
        guid, static_cast<std::uint32_t>(packet.size()), static_cast<std::uint32_t>(packet.size() + 1U), "x")});
    CHECK_FALSE(malformed_range.metadata_scan_complete);
    CHECK(has_property(malformed_range, "malformed extended XMP fragment range"));

    const auto oversized = inspect_segments({extended_xmp_segment(
        guid, static_cast<std::uint32_t>(nudglet::diagnostics::kAiProvenanceInspectorMaximumInputBytes + 1U),
        0U, "x")});
    CHECK_FALSE(oversized.metadata_scan_complete);
    CHECK(has_property(oversized, "oversized or empty extended XMP packet"));

    const std::string wrong_guid(32U, '0');
    const auto altered = inspect_segments({extended_xmp_segment(
        wrong_guid, static_cast<std::uint32_t>(packet.size()), 0U, packet)});
    CHECK_FALSE(altered.metadata_scan_complete);
    CHECK(has_property(altered, "extended XMP GUID integrity check failed"));

    std::string short_header("http://ns.adobe.com/xmp/extension/", 34U);
    short_header.append("bad");
    const auto malformed_header = inspect_segments({jpeg_segment(0xE1U, short_header)});
    CHECK_FALSE(malformed_header.metadata_scan_complete);
    CHECK(has_property(malformed_header, "malformed extended XMP fragment header"));
}

TEST_CASE("PNG C2PA blocks remain unverified without a verifier and can be checked by an integration") {
    const auto png = make_png("<xmp:CreatorTool>Example Tool</xmp:CreatorTool>", true);
    const auto input = as_bytes(png);
    const auto unverified = report_of(inspect_ai_image_provenance(input));
    CHECK(unverified.container == AiProvenanceContainer::png);
    CHECK(unverified.c2pa_manifest_blocks.size() == 1U);
    CHECK(unverified.c2pa_credential_status == AiProvenanceStatus::unverified);
    CHECK(unverified.signature_status == AiProvenanceStatus::unsupported);
    CHECK_FALSE(unverified.cryptographic_verification_performed);
    CHECK(unverified.verifier_explanation == "No compatible C2PA signature and trust verifier is configured.");

    AiProvenanceInspectorOptions options;
    bool verifier_called{};
    bool verifier_input_valid{};
    options.c2pa_signature_verifier = [&verifier_called, &verifier_input_valid](
        std::span<const std::byte> bytes, std::span<const C2paManifestBlock> blocks, std::stop_token) {
        verifier_called = true;
        verifier_input_valid = !bytes.empty() && blocks.size() == 1U &&
                               blocks[0].container == AiProvenanceContainer::png &&
                               blocks[0].byte_count > 0U;
        return C2paSignatureVerification{AiProvenanceStatus::verified, "Test trust store",
                                         "Signature, signer trust, and image binding checked."};
    };
    const auto verified = report_of(inspect_ai_image_provenance(input, options));
    CHECK(verifier_called);
    CHECK(verifier_input_valid);
    CHECK(verified.cryptographic_verification_performed);
    CHECK(verified.c2pa_credential_status == AiProvenanceStatus::verified);
    CHECK(verified.signature_status == AiProvenanceStatus::verified);
    CHECK(verified.verifier == "Test trust store");
    const auto* verified_manifest = find_kind(verified, AiProvenanceFindingKind::c2pa_manifest);
    REQUIRE(verified_manifest != nullptr);
    CHECK(verified_manifest->status == AiProvenanceStatus::verified);
    CHECK(verified_manifest->value == "present; see report verification status");
}

TEST_CASE("configured C2PA verification reports an attempted but unverified result explicitly") {
    AiProvenanceInspectorOptions options;
    options.c2pa_signature_verifier = [](std::span<const std::byte>,
                                         std::span<const C2paManifestBlock>, std::stop_token) {
        return C2paSignatureVerification{AiProvenanceStatus::unverified, "Test verifier",
                                         "The signature or signer trust could not be established."};
    };

    const auto report = report_of(inspect_ai_image_provenance(as_bytes(make_png({}, true)), options));
    CHECK(report.cryptographic_verification_performed);
    CHECK(report.c2pa_credential_status == AiProvenanceStatus::unverified);
    CHECK(report.signature_status == AiProvenanceStatus::unverified);
    CHECK(report.verifier == "Test verifier");
}

TEST_CASE("WebP XMP and C2PA are inspected without asserting signature validity") {
    const auto webp = make_webp("<xmp:CreatorTool>Renderer X</xmp:CreatorTool>", true);
    const auto report = report_of(inspect_ai_image_provenance(as_bytes(webp)));
    CHECK(report.container == AiProvenanceContainer::webp);
    CHECK(report.metadata_scan_complete);
    CHECK(report.c2pa_manifest_blocks.size() == 1U);
    CHECK(report.c2pa_credential_status == AiProvenanceStatus::unverified);
    CHECK(report.signature_status == AiProvenanceStatus::unsupported);
    CHECK(report.generation_metadata_status == AiProvenanceStatus::unverified);
}

TEST_CASE("JPEG JUMBF C2PA fragments are passed together as unverified candidates") {
    const auto report = report_of(inspect_ai_image_provenance(as_bytes(make_jpeg({}, true))));
    CHECK(report.c2pa_manifest_blocks.size() == 2U);
    CHECK(report.c2pa_credential_status == AiProvenanceStatus::unverified);
    CHECK(report.signature_status == AiProvenanceStatus::unsupported);
    CHECK(report.c2pa_manifest_blocks[0].byte_offset < report.c2pa_manifest_blocks[1].byte_offset);
}

TEST_CASE("recognized images with no provenance remain missing and unknown formats are unsupported") {
    const auto jpeg = report_of(inspect_ai_image_provenance(as_bytes(make_jpeg({}))));
    CHECK(jpeg.metadata_scan_complete);
    CHECK(jpeg.c2pa_credential_status == AiProvenanceStatus::missing);
    CHECK(jpeg.signature_status == AiProvenanceStatus::missing);
    CHECK(jpeg.generation_metadata_status == AiProvenanceStatus::missing);

    const auto unknown = report_of(inspect_ai_image_provenance(as_bytes("not an image")));
    CHECK(unknown.container == AiProvenanceContainer::unknown);
    CHECK_FALSE(unknown.metadata_scan_complete);
    CHECK(unknown.c2pa_credential_status == AiProvenanceStatus::unsupported);
    CHECK(unknown.generation_metadata_status == AiProvenanceStatus::unsupported);
}

TEST_CASE("TIFF software and SVG generation claims are explicit but C2PA support remains limited") {
    const auto tiff = report_of(inspect_ai_image_provenance(as_bytes(make_tiff_with_software())));
    CHECK(tiff.container == AiProvenanceContainer::tiff);
    CHECK(tiff.metadata_scan_complete);
    CHECK(tiff.generation_metadata_status == AiProvenanceStatus::unverified);
    CHECK(tiff.c2pa_credential_status == AiProvenanceStatus::unsupported);
    const auto* software = find_kind(tiff, AiProvenanceFindingKind::generation_tool);
    REQUIRE(software != nullptr);
    CHECK(software->value == "AI T");

    const auto svg = report_of(inspect_ai_image_provenance(as_bytes(make_svg())));
    CHECK(svg.container == AiProvenanceContainer::svg);
    CHECK(svg.generation_metadata_status == AiProvenanceStatus::unverified);
    CHECK(svg.c2pa_credential_status == AiProvenanceStatus::unsupported);
    REQUIRE(find_kind(svg, AiProvenanceFindingKind::digital_source_type) != nullptr);
    const auto* svg_tool = find_kind(svg, AiProvenanceFindingKind::generation_tool);
    REQUIRE(svg_tool != nullptr);
    CHECK(svg_tool->value == "SVG Renderer");
}

TEST_CASE("unsupported PNG and WebP EXIF metadata does not appear to prove provenance is missing") {
    const auto png = report_of(inspect_ai_image_provenance(as_bytes(make_png({}, false, true))));
    CHECK(png.metadata_scan_complete);
    CHECK(png.generation_metadata_status == AiProvenanceStatus::unsupported);
    CHECK(png.editing_information_status == AiProvenanceStatus::unsupported);
    CHECK(png.embedded_tool_identifier_status == AiProvenanceStatus::unsupported);
    CHECK(png.c2pa_credential_status == AiProvenanceStatus::unsupported);
    CHECK(png.signature_status == AiProvenanceStatus::unsupported);

    const auto webp = report_of(inspect_ai_image_provenance(as_bytes(make_webp({}, false, true))));
    CHECK(webp.metadata_scan_complete);
    CHECK(webp.generation_metadata_status == AiProvenanceStatus::unsupported);
    CHECK(webp.editing_information_status == AiProvenanceStatus::unsupported);
    CHECK(webp.embedded_tool_identifier_status == AiProvenanceStatus::unsupported);
    CHECK(webp.c2pa_credential_status == AiProvenanceStatus::unsupported);
    CHECK(webp.signature_status == AiProvenanceStatus::unsupported);
}

TEST_CASE("malformed image framing, chunk checksums, and truncated metadata fail closed") {
    auto jpeg = make_jpeg({});
    jpeg.resize(jpeg.size() - 1U);
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(jpeg))).code == OperationErrorCode::invalid_input);

    auto png = make_png();
    png.back() = static_cast<char>(static_cast<unsigned char>(png.back()) ^ 0x01U);
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(png))).code == OperationErrorCode::invalid_input);

    auto webp = make_webp();
    webp[4] = '\0';
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(webp))).code == OperationErrorCode::invalid_input);

    auto malformed_xmp = make_jpeg("<xmp:CreatorTool value=\"unfinished></xmp:CreatorTool>");
    const auto partial = report_of(inspect_ai_image_provenance(as_bytes(malformed_xmp)));
    CHECK_FALSE(partial.metadata_scan_complete);
    CHECK(partial.generation_metadata_status == AiProvenanceStatus::unsupported);

    auto mismatched_xmp = make_jpeg("<rdf:RDF><xmp:CreatorTool>Tool</photoshop:History></rdf:RDF>");
    const auto mismatched = report_of(inspect_ai_image_provenance(as_bytes(mismatched_xmp)));
    CHECK_FALSE(mismatched.metadata_scan_complete);
    CHECK(mismatched.generation_metadata_status == AiProvenanceStatus::unverified);

    auto cyclic_tiff = make_tiff_with_software();
    cyclic_tiff[22] = 8;
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(cyclic_tiff))).code == OperationErrorCode::invalid_input);
}

TEST_CASE("scan limits and cancellation are explicit and never turn partial scans into missing claims") {
    AiProvenanceInspectorOptions small_limit;
    small_limit.maximum_input_bytes = 4U;
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(make_jpeg({})), small_limit)).code ==
          OperationErrorCode::unsupported);

    AiProvenanceInspectorOptions one_property;
    one_property.maximum_findings = 1U;
    const auto limited = report_of(inspect_ai_image_provenance(
        as_bytes(make_jpeg("<xmp:CreatorTool>Tool</xmp:CreatorTool><xmpMM:History>edit</xmpMM:History>")),
        one_property));
    CHECK_FALSE(limited.metadata_scan_complete);
    CHECK(limited.editing_information_status == AiProvenanceStatus::unsupported);
    CHECK_FALSE(limited.limitations.empty());

    AiProvenanceInspectorOptions short_values;
    short_values.maximum_value_bytes = 4U;
    const auto bounded = report_of(inspect_ai_image_provenance(
        as_bytes(make_jpeg("<xmp:CreatorTool>Long Tool Name</xmp:CreatorTool>")), short_values));
    const auto* tool = find_kind(bounded, AiProvenanceFindingKind::generation_tool);
    REQUIRE(tool != nullptr);
    CHECK(tool->value.size() <= short_values.maximum_value_bytes);

    const auto private_metadata = report_of(inspect_ai_image_provenance(
        as_bytes(make_jpeg("<xmp:CreatorTool>Tool</xmp:CreatorTool>"))));
    CHECK(std::find(private_metadata.limitations.begin(), private_metadata.limitations.end(),
                    "Metadata values may contain identifying information; review them before sharing the report.") !=
          private_metadata.limitations.end());

    AiProvenanceInspectorOptions excessive_limit;
    excessive_limit.maximum_blocks = nudglet::diagnostics::kAiProvenanceInspectorMaximumBlocks + 1U;
    CHECK(error_of(inspect_ai_image_provenance(as_bytes(make_jpeg({})), excessive_limit)).code ==
          OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled = error_of(inspect_ai_image_provenance(as_bytes(make_jpeg({})), {}, stop.get_token()));
    CHECK(cancelled.code == OperationErrorCode::cancelled);
}

TEST_CASE("compressed PNG provenance text is unsupported rather than reported as absent") {
    std::string png("\x89PNG\r\n\x1A\n", 8U);
    std::string header;
    append_be32(header, 1U);
    append_be32(header, 1U);
    header.append("\x08\x02\0\0\0", 5U);
    append_png_chunk(png, "IHDR", header);
    append_png_chunk(png, "zTXt", std::string("Software\0\0", 10U) + "compressed");
    append_png_chunk(png, "IEND", {});
    const auto report = report_of(inspect_ai_image_provenance(as_bytes(png)));
    CHECK(report.metadata_scan_complete);
    CHECK(report.generation_metadata_status == AiProvenanceStatus::unsupported);
}

} // namespace
