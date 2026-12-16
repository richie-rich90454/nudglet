// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_format_compatibility_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <zlib.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ImageCompatibilityFindingCode;
using nudglet::diagnostics::ImageEngineStatus;
using nudglet::diagnostics::ImageFormatCompatibilityOptions;
using nudglet::diagnostics::ImageFormatCompatibilityReport;
using nudglet::diagnostics::ImageFormatEngineAvailability;
using nudglet::diagnostics::ImageFormatKind;
using nudglet::diagnostics::inspect_image_format_compatibility;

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

void append_be64(std::string& bytes, std::uint64_t value) {
    append_be32(bytes, static_cast<std::uint32_t>(value >> 32U));
    append_be32(bytes, static_cast<std::uint32_t>(value & 0xFFFFFFFFU));
}

void append_le16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>(value >> 8U));
}

void append_le24(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
}

void append_le32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>(value >> 24U));
}

std::string png_chunk(std::string_view name, std::string_view payload) {
    std::string chunk;
    append_be32(chunk, static_cast<std::uint32_t>(payload.size()));
    chunk.append(name);
    chunk.append(payload);
    append_be32(chunk, 0U); // The doctor intentionally does not decode or validate CRCs.
    return chunk;
}

std::string make_png(bool include_profile = true) {
    std::string result("\x89PNG\r\n\x1A\n", 8U);
    std::string header;
    append_be32(header, 320U);
    append_be32(header, 200U);
    header.append("\x08\x06\0\0\0", 5U); // 8-bit RGBA, standard compression/filter/interlace.
    result += png_chunk("IHDR", header);
    if (include_profile) result += png_chunk("iCCP", "profile\0\0");
    result += png_chunk("IDAT", "data");
    result += png_chunk("IEND", {});
    return result;
}

std::string make_decodable_png() {
    std::string result("\x89PNG\r\n\x1A\n", 8U);
    const auto append_chunk = [&](std::string_view name, std::string_view payload) {
        append_be32(result, static_cast<std::uint32_t>(payload.size()));
        result.append(name);
        result.append(payload);
        const auto crc = crc32(0L, Z_NULL, 0U);
        const auto checksum = crc32(crc, reinterpret_cast<const Bytef*>(result.data() + result.size() - name.size() - payload.size()),
                                    static_cast<uInt>(name.size() + payload.size()));
        append_be32(result, static_cast<std::uint32_t>(checksum));
    };
    std::string header;
    append_be32(header, 1U);
    append_be32(header, 1U);
    header.append("\x08\x06\0\0\0", 5U);
    append_chunk("IHDR", header);

    const std::array<std::uint8_t, 5> scanline{0U, 255U, 32U, 16U, 255U};
    uLongf compressed_size = compressBound(static_cast<uLong>(scanline.size()));
    std::string compressed(static_cast<std::size_t>(compressed_size), '\0');
    const int result_code = compress2(reinterpret_cast<Bytef*>(compressed.data()), &compressed_size,
                                      scanline.data(), static_cast<uLong>(scanline.size()), Z_BEST_COMPRESSION);
    REQUIRE(result_code == Z_OK);
    compressed.resize(static_cast<std::size_t>(compressed_size));
    append_chunk("IDAT", compressed);
    append_chunk("IEND", {});
    return result;
}

std::string jpeg_segment(std::uint8_t marker, std::string_view payload) {
    std::string result;
    result.push_back(static_cast<char>(0xFFU));
    result.push_back(static_cast<char>(marker));
    append_be16(result, static_cast<std::uint16_t>(payload.size() + 2U));
    result.append(payload);
    return result;
}

std::string make_jpeg() {
    std::string result("\xFF\xD8", 2U);
    std::string frame;
    frame.push_back('\x08');
    append_be16(frame, 100U);
    append_be16(frame, 160U);
    frame.push_back('\x01');
    frame.append("\x01\x11\0", 3U);
    result += jpeg_segment(0xC0U, frame);
    std::string profile("ICC_PROFILE\0", 12U);
    profile.push_back('\x01');
    profile.push_back('\x01');
    result += jpeg_segment(0xE2U, profile);
    result += jpeg_segment(0xDAU, std::string_view("\x01\x01\0\0\x3F\0", 6U));
    return result;
}

std::string webp_chunk(std::string_view name, std::string_view payload) {
    std::string result(name);
    append_le32(result, static_cast<std::uint32_t>(payload.size()));
    result.append(payload);
    if ((payload.size() & 1U) != 0U) result.push_back('\0');
    return result;
}

std::string make_webp() {
    std::string extension(10U, '\0');
    extension[0] = '\x30'; // Alpha and ICC profile feature flags.
    extension.replace(4U, 3U, std::string_view("\x3F\x01\0", 3U)); // 320 - 1 pixels wide.
    extension.replace(7U, 3U, std::string_view("\xC7\0\0", 3U)); // 200 - 1 pixels high.
    std::string body = "WEBP" + webp_chunk("VP8X", extension) + webp_chunk("ICCP", "profile");
    std::string result = "RIFF";
    append_le32(result, static_cast<std::uint32_t>(body.size()));
    result += body;
    return result;
}

std::string make_gif() {
    std::string result = "GIF89a";
    append_le16(result, 1U);
    append_le16(result, 1U);
    result.push_back('\x80'); // Global color table, two colors.
    result.push_back('\0');   // Background color index.
    result.push_back('\0');   // Pixel aspect ratio.
    result.append("\0\0\0\xFF\xFF\xFF", 6U);
    result.append("\x21\xF9\x04\x01\0\0\0\0", 8U); // Transparent palette index.
    result.push_back('\x2C');
    append_le16(result, 0U);
    append_le16(result, 0U);
    append_le16(result, 1U);
    append_le16(result, 1U);
    result.push_back('\0');
    result.push_back('\x02'); // LZW minimum code size.
    result.append("\x02\x44\x01\0", 4U);
    result.push_back('\x3B');
    return result;
}

void tiff_entry(std::string& bytes, std::uint16_t tag, std::uint16_t type, std::uint32_t count,
                std::uint32_t inline_value) {
    append_le16(bytes, tag);
    append_le16(bytes, type);
    append_le32(bytes, count);
    append_le32(bytes, inline_value);
}

std::string make_tiff() {
    std::string result("II*\0", 4U);
    append_le32(result, 8U);
    append_le16(result, 5U);
    tiff_entry(result, 256U, 4U, 1U, 640U);
    tiff_entry(result, 257U, 4U, 1U, 480U);
    tiff_entry(result, 258U, 3U, 1U, 8U);
    tiff_entry(result, 277U, 3U, 1U, 4U);
    tiff_entry(result, 338U, 3U, 1U, 2U); // Unassociated alpha sample.
    append_le32(result, 0U); // No next IFD.
    return result;
}

std::string make_avif_brand() {
    std::string result;
    append_be32(result, 20U);
    result += "ftypavif";
    append_be32(result, 0U);
    result += "avif";
    return result;
}

std::string bmff_box(std::string_view type, std::string_view payload, bool extended = false) {
    std::string result;
    if (extended) {
        append_be32(result, 1U);
        result.append(type);
        append_be64(result, static_cast<std::uint64_t>(payload.size()) + 16U);
    } else {
        append_be32(result, static_cast<std::uint32_t>(payload.size() + 8U));
        result.append(type);
    }
    result.append(payload);
    return result;
}

struct AvifFixtureOptions {
    bool alpha{};
    bool include_icc{true};
    bool extended_ftyp{};
    bool extended_meta{};
    bool extended_ispe{};
    bool duplicate_ispe{};
    bool essential_unknown{};
    bool mixed_depth{};
    bool invalid_property_index{};
};

std::string make_avif_with_properties(const AvifFixtureOptions& options = {}) {
    std::string ftyp_payload = "avif";
    append_be32(ftyp_payload, 0U);
    ftyp_payload += "avif";
    std::string file = bmff_box("ftyp", ftyp_payload, options.extended_ftyp);

    std::vector<std::string> properties;
    std::string ispe_payload;
    append_be32(ispe_payload, 0U);
    append_be32(ispe_payload, 640U);
    append_be32(ispe_payload, 480U);
    properties.push_back(bmff_box("ispe", ispe_payload, options.extended_ispe));
    if (options.duplicate_ispe) {
        std::string conflicting_ispe;
        append_be32(conflicting_ispe, 0U);
        append_be32(conflicting_ispe, 800U);
        append_be32(conflicting_ispe, 600U);
        properties.push_back(bmff_box("ispe", conflicting_ispe));
    }

    std::string pixi_payload;
    append_be32(pixi_payload, 1U); // Version 0, channel descriptors present.
    pixi_payload.push_back(options.alpha ? '\x04' : '\x03');
    pixi_payload.push_back('\x0A');
    pixi_payload.push_back(options.mixed_depth ? '\x08' : '\x0A');
    pixi_payload.push_back('\x0A');
    if (options.alpha) pixi_payload.push_back('\x0A');
    pixi_payload.push_back('\x40'); // First colour channel.
    pixi_payload.push_back('\x60'); // Second colour channel.
    pixi_payload.push_back('\x80'); // Third colour channel.
    if (options.alpha) {
        pixi_payload.push_back('\xA0'); // Explicit alpha channel_idc = 5.
    }
    properties.push_back(bmff_box("pixi", pixi_payload));

    if (options.include_icc) {
        properties.push_back(bmff_box("colr", "profSynthetic ICC profile"));
    } else {
        std::string nclx = "nclx";
        append_be16(nclx, 1U);
        append_be16(nclx, 1U);
        append_be16(nclx, 1U);
        nclx.push_back('\0');
        properties.push_back(bmff_box("colr", nclx));
    }
    if (options.essential_unknown) properties.push_back(bmff_box("abcd", "opaque"));

    std::string ipco_payload;
    for (const auto& property : properties) ipco_payload += property;
    const auto ipco = bmff_box("ipco", ipco_payload);

    std::string ipma_payload;
    append_be32(ipma_payload, 0U);
    append_be32(ipma_payload, 1U);
    append_be16(ipma_payload, 1U);
    ipma_payload.push_back(static_cast<char>(properties.size()));
    for (std::size_t index = 1U; index <= properties.size(); ++index) {
        const auto property_index = options.invalid_property_index && index == properties.size()
            ? static_cast<std::uint8_t>(properties.size() + 3U)
            : static_cast<std::uint8_t>(index);
        const bool essential = options.essential_unknown && index == properties.size();
        ipma_payload.push_back(static_cast<char>(property_index | (essential ? 0x80U : 0U)));
    }
    const auto ipma = bmff_box("ipma", ipma_payload);
    const auto iprp = bmff_box("iprp", ipco + ipma);

    std::string pitm_payload;
    append_be32(pitm_payload, 0U);
    append_be16(pitm_payload, 1U);
    const auto pitm = bmff_box("pitm", pitm_payload);
    std::string meta_payload;
    append_be32(meta_payload, 0U);
    meta_payload += pitm;
    meta_payload += iprp;
    file += bmff_box("meta", meta_payload, options.extended_meta);
    file += bmff_box("mdat", "payload");
    return file;
}

std::string make_heif_brand() {
    std::string result;
    append_be32(result, 20U);
    result += "ftypheic";
    append_be32(result, 0U);
    result += "heic";
    return result;
}

ImageFormatCompatibilityReport report_of(const OperationResult<ImageFormatCompatibilityReport>& result) {
    REQUIRE(std::holds_alternative<ImageFormatCompatibilityReport>(result));
    return std::get<ImageFormatCompatibilityReport>(result);
}

OperationError error_of(const OperationResult<ImageFormatCompatibilityReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool contains_finding(const ImageFormatCompatibilityReport& report, ImageCompatibilityFindingCode code) {
    for (const auto& finding : report.findings) {
        if (finding.code == code) return true;
    }
    return false;
}

TEST_CASE("Image format doctor reports JPEG, PNG, WebP, TIFF, and GIF header facts") {
    const auto jpeg = report_of(inspect_image_format_compatibility(make_jpeg()));
    CHECK(jpeg.container == ImageFormatKind::jpeg);
    CHECK(jpeg.width == 160U);
    CHECK(jpeg.height == 100U);
    CHECK(jpeg.bit_depth == 8U);
    CHECK(jpeg.format_supports_embedded_color_profiles);
    CHECK(jpeg.embedded_color_profile_present == true);
    CHECK_FALSE(jpeg.format_supports_transparency);

    const auto png = report_of(inspect_image_format_compatibility(make_png()));
    CHECK(png.container == ImageFormatKind::png);
    CHECK(png.width == 320U);
    CHECK(png.height == 200U);
    CHECK(png.bit_depth == 8U);
    CHECK(png.embedded_color_profile_present == true);
    CHECK(png.transparency_present == true);

    const auto webp = report_of(inspect_image_format_compatibility(make_webp()));
    CHECK(webp.container == ImageFormatKind::webp);
    CHECK(webp.width == 320U);
    CHECK(webp.height == 200U);
    CHECK(webp.bit_depth == 8U);
    CHECK(webp.embedded_color_profile_present == true);
    CHECK(webp.transparency_present == true);

    const auto tiff = report_of(inspect_image_format_compatibility(make_tiff()));
    CHECK(tiff.container == ImageFormatKind::tiff);
    CHECK(tiff.width == 640U);
    CHECK(tiff.height == 480U);
    CHECK(tiff.bit_depth == 8U);
    CHECK(tiff.transparency_present == true);

    const auto gif = report_of(inspect_image_format_compatibility(make_gif()));
    CHECK(gif.container == ImageFormatKind::gif);
    CHECK(gif.width == 1U);
    CHECK(gif.height == 1U);
    CHECK(gif.bit_depth == 1U);
    CHECK(gif.transparency_present == true);
}

TEST_CASE("Image format doctor identifies SVG without evaluating declarations or entities") {
    const std::string svg = "<?xml version=\"1.0\"?>\n<!DOCTYPE svg [<!ENTITY remote SYSTEM 'file:///never-read'>]>"
                            "<svg width=\"24\" height=\"12\" xmlns=\"http://www.w3.org/2000/svg\">"
                            "<text>&remote;</text></svg>";
    const auto report = report_of(inspect_image_format_compatibility(svg));
    CHECK(report.container == ImageFormatKind::svg);
    CHECK(report.width == 24U);
    CHECK(report.height == 12U);
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::svg_declarations_not_processed));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::payload_not_decoded));
}

TEST_CASE("Image format doctor reports optional AVIF engine availability without promising conversion") {
    ImageFormatCompatibilityOptions options;
    ImageFormatEngineAvailability engine;
    engine.format = ImageFormatKind::avif;
    engine.decoder = ImageEngineStatus::unavailable;
    engine.encoder = ImageEngineStatus::unavailable;
    engine.engine_name = "optional-avif";
    engine.explanation = "No AVIF plug-in was configured.";
    options.engines.push_back(engine);

    const auto report = report_of(inspect_image_format_compatibility(make_avif_brand(), options));
    CHECK(report.container == ImageFormatKind::avif);
    CHECK(report.engine.decoder == ImageEngineStatus::unavailable);
    CHECK(report.engine.encoder == ImageEngineStatus::unavailable);
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::decoder_unavailable));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::encoder_unavailable));
    CHECK_FALSE(report.metadata_scan_complete);

    const auto heif = report_of(inspect_image_format_compatibility(make_heif_brand()));
    CHECK(heif.container == ImageFormatKind::heif);
    CHECK(heif.engine.decoder == ImageEngineStatus::unknown);
    CHECK(contains_finding(heif, ImageCompatibilityFindingCode::optional_engine_status_unknown));
}

TEST_CASE("Image format doctor inspects bounded primary AVIF item properties without decoding payloads") {
    AvifFixtureOptions options;
    options.alpha = true;
    const auto report = report_of(inspect_image_format_compatibility(make_avif_with_properties(options)));
    CHECK(report.container == ImageFormatKind::avif);
    CHECK(report.width == 640U);
    CHECK(report.height == 480U);
    CHECK(report.bit_depth == 10U);
    CHECK(report.embedded_color_profile_present == true);
    CHECK(report.transparency_present == true);
    CHECK(report.metadata_scan_complete);
    CHECK_FALSE(report.payload_decoded);
    CHECK(report.payload_decode_status == nudglet::diagnostics::ImagePayloadDecodeStatus::not_requested);
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::embedded_color_profile));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::transparency_present));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::payload_not_decoded));
    CHECK(report.engine.decoder == ImageEngineStatus::unknown);
}

TEST_CASE("Image format doctor keeps unproven AVIF transparency and non-ICC color facts conservative") {
    AvifFixtureOptions options;
    options.include_icc = false;
    const auto report = report_of(inspect_image_format_compatibility(make_avif_with_properties(options)));
    CHECK(report.width == 640U);
    CHECK(report.height == 480U);
    CHECK(report.bit_depth == 10U);
    CHECK(report.embedded_color_profile_present == false);
    CHECK(report.transparency_present == std::nullopt);
    CHECK(report.metadata_scan_complete);
}

TEST_CASE("Image format doctor supports extended BMFF box sizes and bounds property-count inspection") {
    AvifFixtureOptions extended;
    extended.extended_ftyp = true;
    extended.extended_meta = true;
    extended.extended_ispe = true;
    const auto report = report_of(inspect_image_format_compatibility(make_avif_with_properties(extended)));
    CHECK(report.container == ImageFormatKind::avif);
    CHECK(report.width == 640U);
    CHECK(report.height == 480U);
    CHECK(report.metadata_scan_complete);

    ImageFormatCompatibilityOptions limited_options;
    limited_options.maximum_chunks = 3U;
    const auto limited = report_of(inspect_image_format_compatibility(
        make_avif_with_properties(), limited_options));
    CHECK_FALSE(limited.metadata_scan_complete);
    CHECK(contains_finding(limited, ImageCompatibilityFindingCode::metadata_scan_limited));
    CHECK_FALSE(limited.payload_decoded);
}

TEST_CASE("Image format doctor leaves nonuniform AVIF channel depth and essential unknown properties incomplete") {
    AvifFixtureOptions mixed_depth;
    mixed_depth.mixed_depth = true;
    const auto mixed = report_of(inspect_image_format_compatibility(make_avif_with_properties(mixed_depth)));
    CHECK(mixed.width == 640U);
    CHECK(mixed.height == 480U);
    CHECK(mixed.bit_depth == std::nullopt);
    CHECK_FALSE(mixed.metadata_scan_complete);
    CHECK(contains_finding(mixed, ImageCompatibilityFindingCode::item_properties_incomplete));

    AvifFixtureOptions unknown_essential;
    unknown_essential.essential_unknown = true;
    const auto unknown = report_of(inspect_image_format_compatibility(make_avif_with_properties(unknown_essential)));
    CHECK(unknown.width == 640U);
    CHECK(unknown.height == 480U);
    CHECK_FALSE(unknown.metadata_scan_complete);
    CHECK(contains_finding(unknown, ImageCompatibilityFindingCode::item_properties_incomplete));
}

TEST_CASE("Image format doctor rejects malformed and conflicting AVIF item-property structures") {
    AvifFixtureOptions duplicate;
    duplicate.duplicate_ispe = true;
    CHECK(error_of(inspect_image_format_compatibility(make_avif_with_properties(duplicate))).code ==
          OperationErrorCode::invalid_input);

    AvifFixtureOptions bad_index;
    bad_index.invalid_property_index = true;
    CHECK(error_of(inspect_image_format_compatibility(make_avif_with_properties(bad_index))).code ==
          OperationErrorCode::invalid_input);

    std::string extended_overflow;
    append_be32(extended_overflow, 1U);
    extended_overflow += "ftyp";
    append_be64(extended_overflow, std::numeric_limits<std::uint64_t>::max());
    CHECK(error_of(inspect_image_format_compatibility(extended_overflow)).code ==
          OperationErrorCode::invalid_input);

    auto truncated = make_avif_with_properties();
    truncated.pop_back();
    CHECK(error_of(inspect_image_format_compatibility(truncated)).code ==
          OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    CHECK(error_of(inspect_image_format_compatibility(
              make_avif_with_properties(), {}, stop.get_token())).code == OperationErrorCode::cancelled);
}

TEST_CASE("Image format doctor calls out configured decoder depth and alpha losses") {
    ImageFormatCompatibilityOptions options;
    ImageFormatEngineAvailability engine;
    engine.format = ImageFormatKind::png;
    engine.decoder = ImageEngineStatus::available;
    engine.encoder = ImageEngineStatus::available;
    engine.decoder_supported_bit_depths = {4U};
    engine.decoder_preserves_transparency = false;
    engine.decoder_preserves_color_profiles = false;
    options.engines.push_back(engine);

    const auto report = report_of(inspect_image_format_compatibility(make_png(), options));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::unsupported_bit_depth));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::color_profile_may_be_lost));
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::transparency_may_be_lost));
}

TEST_CASE("Image format doctor optionally decodes bounded raster payloads and reports frame coverage") {
    ImageFormatCompatibilityOptions options;
    options.decode_payload = true;
    const auto decoded = report_of(inspect_image_format_compatibility(make_decodable_png(), options));
    CHECK(decoded.payload_decode_status == nudglet::diagnostics::ImagePayloadDecodeStatus::first_frame_decoded);
    CHECK(decoded.payload_decoded);
    CHECK(decoded.decoded_dimensions_match == true);
    CHECK(contains_finding(decoded, ImageCompatibilityFindingCode::payload_decoded));
    CHECK_FALSE(contains_finding(decoded, ImageCompatibilityFindingCode::payload_not_decoded));

    const auto failed = report_of(inspect_image_format_compatibility(make_png(false), options));
    CHECK(failed.payload_decode_status == nudglet::diagnostics::ImagePayloadDecodeStatus::failed);
    CHECK_FALSE(failed.payload_decoded);
    CHECK(contains_finding(failed, ImageCompatibilityFindingCode::payload_decode_failed));

    const auto unsupported = report_of(inspect_image_format_compatibility(
        "<svg width=\"2\" height=\"2\"><rect/></svg>", options));
    CHECK(unsupported.payload_decode_status == nudglet::diagnostics::ImagePayloadDecodeStatus::unavailable);
    CHECK_FALSE(unsupported.payload_decoded);
    CHECK(contains_finding(unsupported, ImageCompatibilityFindingCode::payload_decode_unavailable));
}

TEST_CASE("Image format doctor attempts bounded HEIF and AVIF first-frame decoding after brand detection") {
    ImageFormatCompatibilityOptions options;
    options.decode_payload = true;
    const std::array samples{
        std::pair{ImageFormatKind::heif, make_heif_brand()},
        std::pair{ImageFormatKind::avif, make_avif_brand()},
    };
    for (const auto& [format, bytes] : samples) {
        const auto report = report_of(inspect_image_format_compatibility(bytes, options));
        CHECK(report.container == format);
        CHECK(report.payload_decode_status != nudglet::diagnostics::ImagePayloadDecodeStatus::not_requested);
        CHECK_FALSE(report.payload_decoded);
        CHECK_FALSE(contains_finding(report, ImageCompatibilityFindingCode::payload_not_decoded));
        CHECK((contains_finding(report, ImageCompatibilityFindingCode::payload_decode_unavailable) ||
               contains_finding(report, ImageCompatibilityFindingCode::payload_decode_failed)));
    }
}

TEST_CASE("Image format doctor rejects malformed bounds and honors cancellation") {
    const auto malformed = std::string("\x89PNG\r\n\x1A\n", 8U) + std::string("\0\0\0\xFF", 4U);
    CHECK(error_of(inspect_image_format_compatibility(malformed)).code == OperationErrorCode::invalid_input);

    ImageFormatCompatibilityOptions too_small;
    too_small.maximum_input_bytes = 1U;
    CHECK(error_of(inspect_image_format_compatibility(make_png(), too_small)).code == OperationErrorCode::invalid_input);

    ImageFormatCompatibilityOptions duplicate_engine;
    ImageFormatEngineAvailability first;
    first.format = ImageFormatKind::png;
    duplicate_engine.engines.push_back(first);
    duplicate_engine.engines.push_back(first);
    CHECK(error_of(inspect_image_format_compatibility(make_png(), duplicate_engine)).code ==
          OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    CHECK(error_of(inspect_image_format_compatibility(make_png(), {}, stop.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Image format doctor returns bounded partial metadata when chunk limits are reached") {
    ImageFormatCompatibilityOptions options;
    options.maximum_chunks = 1U;
    const auto report = report_of(inspect_image_format_compatibility(make_png(), options));
    CHECK(report.container == ImageFormatKind::png);
    CHECK(report.width == 320U);
    CHECK(report.height == 200U);
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::metadata_scan_limited));
}

TEST_CASE("Image format doctor returns a typed finding for unrecognized input") {
    const auto report = report_of(inspect_image_format_compatibility("plain text"));
    CHECK(report.container == ImageFormatKind::unknown);
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK(contains_finding(report, ImageCompatibilityFindingCode::unknown_format));
}

} // namespace
