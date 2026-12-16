// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/qr_barcode_payload_builder.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::CalendarEventCodePayload;
using nudglet::diagnostics::CodeBuildRequest;
using nudglet::diagnostics::CodeBuilderArtifact;
using nudglet::diagnostics::CodeBuilderBatchReport;
using nudglet::diagnostics::CodeBuilderOptions;
using nudglet::diagnostics::CodePayloadKind;
using nudglet::diagnostics::CodeSymbology;
using nudglet::diagnostics::ContactCardCodePayload;
using nudglet::diagnostics::PlainTextCodePayload;
using nudglet::diagnostics::ProductIdentifierCodePayload;
using nudglet::diagnostics::QrErrorCorrection;
using nudglet::diagnostics::UrlCodePayload;
using nudglet::diagnostics::WifiAuthentication;
using nudglet::diagnostics::WifiCodePayload;
using nudglet::diagnostics::build_code;
using nudglet::diagnostics::build_code_batch;
using nudglet::diagnostics::export_code_svg;
using nudglet::diagnostics::export_printable_code_sheet;

CodeBuilderArtifact artifact_of(const OperationResult<CodeBuilderArtifact>& result) {
    if (const auto* failure = std::get_if<OperationError>(&result)) FAIL(failure->message);
    REQUIRE(std::holds_alternative<CodeBuilderArtifact>(result));
    return std::get<CodeBuilderArtifact>(result);
}

CodeBuilderBatchReport batch_of(const OperationResult<CodeBuilderBatchReport>& result) {
    REQUIRE(std::holds_alternative<CodeBuilderBatchReport>(result));
    return std::get<CodeBuilderBatchReport>(result);
}

OperationError error_of(const OperationResult<CodeBuilderArtifact>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

OperationError batch_error_of(const OperationResult<CodeBuilderBatchReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("QR builder generates verified plain text and URL payloads with chosen correction") {
    const auto plain = artifact_of(build_code(CodeBuildRequest{
        PlainTextCodePayload{"A local, private payload"}, CodeSymbology::qr_code, QrErrorCorrection::high}));
    CHECK(plain.decode_verified);
    CHECK(plain.payload_kind == CodePayloadKind::plain_text);
    CHECK(plain.symbology == CodeSymbology::qr_code);
    CHECK(plain.error_correction == QrErrorCorrection::high);
    CHECK(plain.error_correction_applied);
    CHECK(plain.encoded_payload_bytes == std::string_view{"A local, private payload"}.size());
    CHECK(plain.luminance_pixels.size() == static_cast<std::size_t>(plain.width) * plain.height);

    const auto url = artifact_of(build_code(CodeBuildRequest{
        UrlCodePayload{"https://example.test/private?q=one"}, CodeSymbology::qr_code,
        QrErrorCorrection::quartile}));
    CHECK(url.decode_verified);
    CHECK(url.payload_kind == CodePayloadKind::url);
    CHECK(url.error_correction == QrErrorCorrection::quartile);

    for (const auto level : {QrErrorCorrection::low, QrErrorCorrection::medium, QrErrorCorrection::quartile,
                             QrErrorCorrection::high}) {
        CHECK(artifact_of(build_code(CodeBuildRequest{PlainTextCodePayload{"correction level"},
                                                       CodeSymbology::qr_code, level})).decode_verified);
    }
}

TEST_CASE("QR builder serializes contact, Wi-Fi, and calendar payload models") {
    ContactCardCodePayload contact;
    contact.formatted_name = "Ada Example";
    contact.family_name = "Example";
    contact.given_name = "Ada";
    contact.organization = "Research, Inc.";
    contact.phone_numbers = {"+1-555-0100"};
    contact.email_addresses = {"ada@example.test"};
    const auto card = artifact_of(build_code(CodeBuildRequest{contact}));
    CHECK(card.decode_verified);
    CHECK(card.payload_kind == CodePayloadKind::contact_card);

    WifiCodePayload wifi;
    wifi.ssid = "Guest; WiFi";
    wifi.authentication = WifiAuthentication::wpa;
    wifi.password = "safe\\;password";
    wifi.hidden = true;
    const auto network = artifact_of(build_code(CodeBuildRequest{wifi}));
    CHECK(network.decode_verified);
    CHECK(network.payload_kind == CodePayloadKind::wifi);

    CalendarEventCodePayload event;
    event.dtstamp_utc = "20261208T080000Z";
    event.uid = "event-123@example.test";
    event.start_utc = "20261208T090000Z";
    event.end_utc = "20261208T100000Z";
    event.summary = "Planning, review";
    event.location = "Room 2; North";
    event.description = "A local event";
    const auto calendar = artifact_of(build_code(CodeBuildRequest{event}));
    CHECK(calendar.decode_verified);
    CHECK(calendar.payload_kind == CodePayloadKind::calendar_event);
}

TEST_CASE("QR builder supports text and product identifiers as QR and validated linear barcodes") {
    const auto qr = artifact_of(build_code(CodeBuildRequest{
        ProductIdentifierCodePayload{"SKU-042"}, CodeSymbology::qr_code}));
    CHECK(qr.decode_verified);

    const auto code128 = artifact_of(build_code(CodeBuildRequest{
        ProductIdentifierCodePayload{"ITEM-042"}, CodeSymbology::code_128}));
    CHECK(code128.decode_verified);
    CHECK(code128.symbology == CodeSymbology::code_128);
    CHECK_FALSE(code128.error_correction_applied);

    const auto plain_text_code128 = artifact_of(build_code(CodeBuildRequest{
        PlainTextCodePayload{"Plain text 128"}, CodeSymbology::code_128}));
    CHECK(plain_text_code128.decode_verified);
    CHECK(plain_text_code128.payload_kind == CodePayloadKind::plain_text);
    CHECK(plain_text_code128.symbology == CodeSymbology::code_128);
    CHECK_FALSE(plain_text_code128.error_correction_applied);

    const auto ean13 = artifact_of(build_code(CodeBuildRequest{
        ProductIdentifierCodePayload{"4006381333931"}, CodeSymbology::ean_13}));
    CHECK(ean13.decode_verified);
    const auto upc = artifact_of(build_code(CodeBuildRequest{
        ProductIdentifierCodePayload{"036000291452"}, CodeSymbology::upc_a}));
    CHECK(upc.decode_verified);
}

TEST_CASE("QR builder batch generation and SVG exports keep payload text out of output") {
    const std::vector<CodeBuildRequest> requests{
        CodeBuildRequest{PlainTextCodePayload{"private batch value one"}},
        CodeBuildRequest{UrlCodePayload{"https://example.test/private-value-two"}},
        CodeBuildRequest{ProductIdentifierCodePayload{"BATCH-003"}, CodeSymbology::code_128}
    };
    const auto report = batch_of(build_code_batch(requests));
    REQUIRE(report.artifacts.size() == 3U);
    CHECK(report.total_payload_bytes > 0U);
    CHECK(report.total_pixels > 0U);
    for (const auto& code : report.artifacts) CHECK(code.decode_verified);

    const auto svg_result = export_code_svg(report.artifacts.front());
    REQUIRE(std::holds_alternative<std::string>(svg_result));
    const auto& svg = std::get<std::string>(svg_result);
    CHECK(svg.find("<svg") != std::string::npos);
    CHECK(svg.find("private batch value one") == std::string::npos);
    CHECK(svg.find("<text") == std::string::npos);

    const auto sheet_result = export_printable_code_sheet(report.artifacts);
    REQUIRE(std::holds_alternative<std::string>(sheet_result));
    const auto& sheet = std::get<std::string>(sheet_result);
    CHECK(sheet.find("210mm") != std::string::npos);
    CHECK(sheet.find("private batch value one") == std::string::npos);
    CHECK(sheet.find("<text") == std::string::npos);

    nudglet::diagnostics::CodeSvgOptions tiny_svg;
    tiny_svg.maximum_svg_bytes = 8U;
    CHECK(std::holds_alternative<OperationError>(export_code_svg(report.artifacts.front(), tiny_svg)));

    nudglet::diagnostics::PrintableCodeSheetOptions cramped_sheet;
    cramped_sheet.columns = 1U;
    cramped_sheet.rows = 1U;
    CHECK(std::holds_alternative<OperationError>(export_printable_code_sheet(report.artifacts, cramped_sheet)));

    CodeBuilderOptions small_batch;
    small_batch.maximum_batch_items = 2U;
    CHECK(batch_error_of(build_code_batch(requests, small_batch)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("QR builder rejects malformed inputs and observes size and cancellation limits") {
    const auto bad_url = build_code(CodeBuildRequest{UrlCodePayload{"javascript:alert(1)"}});
    CHECK(error_of(bad_url).code == OperationErrorCode::invalid_input);

    const auto bad_gtin = build_code(CodeBuildRequest{
        ProductIdentifierCodePayload{"4006381333932"}, CodeSymbology::ean_13});
    CHECK(error_of(bad_gtin).code == OperationErrorCode::invalid_input);

    const auto invalid_card = build_code(CodeBuildRequest{PlainTextCodePayload{std::string("bad\0text", 8U)}});
    CHECK(error_of(invalid_card).code == OperationErrorCode::invalid_input);

    CodeBuilderOptions options;
    options.maximum_pixels_per_symbol = 1U;
    const auto too_small = build_code(CodeBuildRequest{PlainTextCodePayload{"will not fit"}}, options);
    CHECK(error_of(too_small).code == OperationErrorCode::invalid_input);

    std::stop_source source;
    source.request_stop();
    const auto cancelled = build_code(CodeBuildRequest{PlainTextCodePayload{"cancel me"}}, {}, source.get_token());
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);

    const auto non_printable_code128 = build_code(CodeBuildRequest{
        PlainTextCodePayload{"line one\nline two"}, CodeSymbology::code_128});
    CHECK(error_of(non_printable_code128).code == OperationErrorCode::invalid_input);

    const auto non_ascii_code128 = build_code(CodeBuildRequest{
        PlainTextCodePayload{"caf\xC3\xA9"}, CodeSymbology::code_128});
    CHECK(error_of(non_ascii_code128).code == OperationErrorCode::invalid_input);

    const auto overlong_code128 = build_code(CodeBuildRequest{
        PlainTextCodePayload{std::string(81U, 'A')}, CodeSymbology::code_128});
    CHECK(error_of(overlong_code128).code == OperationErrorCode::invalid_input);

    const auto text_as_ean13 = build_code(CodeBuildRequest{
        PlainTextCodePayload{"Plain text"}, CodeSymbology::ean_13});
    CHECK(error_of(text_as_ean13).code == OperationErrorCode::invalid_input);

    const std::vector<CodeBuildRequest> mixed_linear_batch{
        CodeBuildRequest{PlainTextCodePayload{"Plain text 128"}, CodeSymbology::code_128},
        CodeBuildRequest{ProductIdentifierCodePayload{"ITEM-042"}, CodeSymbology::code_128}
    };
    const auto mixed_linear = batch_of(build_code_batch(mixed_linear_batch));
    REQUIRE(mixed_linear.artifacts.size() == 2U);
    CHECK(std::all_of(mixed_linear.artifacts.begin(), mixed_linear.artifacts.end(),
                      [](const auto& artifact) { return artifact.decode_verified; }));
}

} // namespace
