// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/image_format_compatibility_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {

using nudglet::diagnostics::ImageFormatKind;
using nudglet::diagnostics::ImagePayloadDecodeStatus;
using nudglet::diagnostics::inspect_image_format_compatibility;

void append_be32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>(value >> 24U));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

[[nodiscard]] std::string brand_only_image(std::string_view brand) {
    std::string bytes;
    append_be32(bytes, 20U);
    bytes += "ftyp";
    bytes.append(brand);
    append_be32(bytes, 0U);
    bytes.append(brand);
    return bytes;
}

} // namespace

TEST_CASE("Image Format Compatibility workspace exposes bounded HEIF and AVIF runtime decode status") {
    auto options = nudglet::desktop::make_image_format_compatibility_workspace_options();
    options.decode_payload = true;
    REQUIRE(options.engines.size() == 8U);

    const std::array samples{
        std::pair{ImageFormatKind::heif, brand_only_image("heic")},
        std::pair{ImageFormatKind::avif, brand_only_image("avif")},
    };
    for (const auto& [format, bytes] : samples) {
        const auto result = inspect_image_format_compatibility(bytes, options);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::ImageFormatCompatibilityReport>(result));
        auto report = std::get<nudglet::diagnostics::ImageFormatCompatibilityReport>(result);
        CHECK(report.container == format);
        CHECK((report.engine.decoder == nudglet::diagnostics::ImageEngineStatus::available ||
               report.engine.decoder == nudglet::diagnostics::ImageEngineStatus::unavailable));
        CHECK((report.payload_decode_status == ImagePayloadDecodeStatus::failed ||
               report.payload_decode_status == ImagePayloadDecodeStatus::unavailable));
        CHECK_FALSE(report.payload_decoded);

        const auto runtime_summary =
            nudglet::desktop::format_image_format_compatibility_workspace_summary(report);
        CHECK(runtime_summary.find("Optional image-payload decoder: ") != std::string::npos);
        CHECK(runtime_summary.find("Payload decode: ") != std::string::npos);
        CHECK(runtime_summary.find("Pixel payload was not decoded or validated.") != std::string::npos);

        report.engine.decoder = nudglet::diagnostics::ImageEngineStatus::unavailable;
        report.payload_decode_status = ImagePayloadDecodeStatus::unavailable;
        report.engine.explanation =
            "The linked FFmpeg build is missing the matching still-image demuxer extension or a compatible codec; payload pixels cannot be decoded here.";
        const auto unavailable_summary =
            nudglet::desktop::format_image_format_compatibility_workspace_summary(report);
        CHECK(unavailable_summary.find("Optional image-payload decoder: unavailable") != std::string::npos);
        CHECK(unavailable_summary.find("Payload decode: unavailable") != std::string::npos);
        CHECK(unavailable_summary.find("missing the matching still-image demuxer extension or a compatible codec") !=
              std::string::npos);
        CHECK(unavailable_summary.find("no conversion or encoding is provided") != std::string::npos);
    }
}
