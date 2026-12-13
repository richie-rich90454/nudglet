// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/universal_code_reader.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::CodeImagePixelFormat;
using nudglet::diagnostics::DecodedPayloadKind;
using nudglet::diagnostics::UniversalCodeReaderOptions;
using nudglet::diagnostics::UniversalCodeReaderReport;
using nudglet::diagnostics::decode_universal_codes;
using nudglet::diagnostics::interpret_code_payload;

UniversalCodeReaderReport report_of(const OperationResult<UniversalCodeReaderReport>& result) {
    REQUIRE(std::holds_alternative<UniversalCodeReaderReport>(result));
    return std::get<UniversalCodeReaderReport>(result);
}

OperationError error_of(const OperationResult<UniversalCodeReaderReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Universal code reader interprets Wi-Fi payloads with escaped delimiters") {
    const auto parsed = interpret_code_payload(R"(WIFI:T:WPA2;S:Lab\;Guest;P:pa\;ss;H:true;;)");
    REQUIRE(parsed.kind == DecodedPayloadKind::wifi_network);
    REQUIRE(parsed.wifi.has_value());
    CHECK(parsed.wifi->ssid == "Lab;Guest");
    CHECK(parsed.wifi->authentication == "WPA2");
    REQUIRE(parsed.wifi->password.has_value());
    CHECK(*parsed.wifi->password == "pa;ss");
    CHECK(parsed.wifi->hidden);
}

TEST_CASE("Universal code reader recognizes URI payloads without opening them") {
    const auto web = interpret_code_payload("https://example.test/path?q=code");
    REQUIRE(web.kind == DecodedPayloadKind::url);
    REQUIRE(web.url.has_value());
    CHECK(*web.url == "https://example.test/path?q=code");

    CHECK(interpret_code_payload("https://").kind == DecodedPayloadKind::text);
    CHECK(interpret_code_payload("http:// bad.example").kind == DecodedPayloadKind::text);
    CHECK(interpret_code_payload("javascript:alert(1)").kind == DecodedPayloadKind::text);
}

TEST_CASE("Universal code reader extracts vCard and MECARD contact fields") {
    const auto vcard = interpret_code_payload("BEGIN:VCARD\r\nVERSION:3.0\r\nFN:Jane Doe\r\n"
                                              "TEL;TYPE=CELL:+1-555-0100\r\nEMAIL:jane@example.test\r\n"
                                              "ORG:Example Lab\r\nEND:VCARD\r\n");
    REQUIRE(vcard.kind == DecodedPayloadKind::contact);
    REQUIRE(vcard.contact.has_value());
    REQUIRE(vcard.contact->names.size() == 1U);
    CHECK(vcard.contact->names[0] == "Jane Doe");
    REQUIRE(vcard.contact->phone_numbers.size() == 1U);
    CHECK(vcard.contact->phone_numbers[0] == "+1-555-0100");
    REQUIRE(vcard.contact->email_addresses.size() == 1U);
    CHECK(vcard.contact->email_addresses[0] == "jane@example.test");
    REQUIRE(vcard.contact->organizations.size() == 1U);
    CHECK(vcard.contact->organizations[0] == "Example Lab");

    const auto mecard = interpret_code_payload(R"(MECARD:N:Doe,Jane;TEL:+1-555-0100;EMAIL:jane@example.test;;)");
    REQUIRE(mecard.kind == DecodedPayloadKind::contact);
    REQUIRE(mecard.contact.has_value());
    CHECK(mecard.contact->names[0] == "Doe,Jane");
    CHECK(mecard.contact->phone_numbers[0] == "+1-555-0100");
}

TEST_CASE("Universal code reader preserves GS1 classification and rejects invalid UTF-8 interpretation") {
    const auto gs1 = interpret_code_payload("010950110153000310ABC123", true);
    CHECK(gs1.kind == DecodedPayloadKind::gs1);
    CHECK(gs1.gs1);
    CHECK(gs1.text == "010950110153000310ABC123");

    const std::string invalid_utf8{"\xFF\xFE", 2U};
    const auto binary = interpret_code_payload(invalid_utf8);
    CHECK(binary.kind == DecodedPayloadKind::binary);
    CHECK(binary.text.empty());
}

TEST_CASE("Universal code reader scans a bounded luminance image and reports no false codes") {
    std::vector<std::uint8_t> pixels(128U * 96U, 0U);
    const nudglet::diagnostics::CodeImageView image{pixels, 128U, 96U, 128U,
                                                    CodeImagePixelFormat::luminance8};
    const auto report = report_of(decode_universal_codes(image));
    CHECK(report.image_width == 128U);
    CHECK(report.image_height == 96U);
    CHECK(report.codes.empty());
    CHECK_FALSE(report.results_truncated);
}

TEST_CASE("Universal code reader rejects invalid layouts, oversized limits, and pre-cancelled scans") {
    const std::vector<std::uint8_t> small_pixels(16U, 0U);
    const nudglet::diagnostics::CodeImageView short_buffer{small_pixels, 8U, 8U, 8U,
                                                           CodeImagePixelFormat::luminance8};
    const auto short_result = decode_universal_codes(short_buffer);
    CHECK(error_of(short_result).code == OperationErrorCode::invalid_input);

    const nudglet::diagnostics::CodeImageView huge_image{small_pixels, 20'000U, 1U, 20'000U,
                                                         CodeImagePixelFormat::luminance8};
    const auto huge_result = decode_universal_codes(huge_image);
    CHECK(error_of(huge_result).code == OperationErrorCode::invalid_input);

    std::vector<std::uint8_t> pixels(64U, 255U);
    const nudglet::diagnostics::CodeImageView valid_image{pixels, 8U, 8U, 8U,
                                                          CodeImagePixelFormat::luminance8};
    UniversalCodeReaderOptions options;
    options.maximum_symbols = 0U;
    CHECK(error_of(decode_universal_codes(valid_image, options)).code == OperationErrorCode::invalid_input);

    std::stop_source stop_source;
    stop_source.request_stop();
    CHECK(error_of(decode_universal_codes(valid_image, {}, stop_source.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
