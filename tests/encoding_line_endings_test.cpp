// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/encoding_line_endings.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::diagnose_encoding_and_line_endings;
using nudglet::diagnostics::EncodingLineEndingOptions;
using nudglet::diagnostics::EncodingLineEndingReport;
using nudglet::diagnostics::LineEndingStyle;
using nudglet::diagnostics::TextEncoding;

const EncodingLineEndingReport& report_of(const OperationResult<EncodingLineEndingReport>& result) {
    REQUIRE(std::holds_alternative<EncodingLineEndingReport>(result));
    return std::get<EncodingLineEndingReport>(result);
}

const OperationError& error_of(const OperationResult<EncodingLineEndingReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("Encoding doctor detects UTF-8 and mixed newline styles without changing source bytes") {
    const std::string source = "alpha\r\nbeta\ngamma\rdelta\r\n";
    const auto original = source;
    const auto result = diagnose_encoding_and_line_endings(source);
    const auto& report = report_of(result);

    CHECK(source == original);
    CHECK(report.source_preview == source);
    CHECK(report.detected_encoding == TextEncoding::utf8);
    CHECK(report.detection_method == "valid UTF-8");
    CHECK(report.utf8_preview == source);
    CHECK(report.crlf_count == 2U);
    CHECK(report.lf_count == 1U);
    CHECK(report.cr_count == 1U);
    CHECK(report.line_count == 4U);
    CHECK(report.mixed_line_endings);
}

TEST_CASE("Encoding doctor offers explicit line-ending normalization previews") {
    const std::string source = "one\r\ntwo\rthree\n";
    EncodingLineEndingOptions options;
    options.target_line_endings = LineEndingStyle::lf;

    const auto result = diagnose_encoding_and_line_endings(source, options);
    const auto& report = report_of(result);

    REQUIRE(report.utf8_preview.has_value());
    CHECK(*report.utf8_preview == "one\ntwo\nthree\n");
    CHECK(report.source_preview == source);
    CHECK(report.crlf_count == 1U);
    CHECK(report.lf_count == 1U);
    CHECK(report.cr_count == 1U);
}

TEST_CASE("Encoding doctor recognizes and converts UTF-8 and UTF-16 byte-order marks") {
    const std::string utf8_bom{"\xEF\xBB\xBFhello", 8U};
    const auto stripped = diagnose_encoding_and_line_endings(utf8_bom);
    const auto& stripped_report = report_of(stripped);
    REQUIRE(stripped_report.utf8_preview.has_value());
    CHECK(stripped_report.has_byte_order_mark);
    CHECK(stripped_report.byte_order_mark_removed);
    CHECK(*stripped_report.utf8_preview == "hello");

    EncodingLineEndingOptions preserve_options;
    preserve_options.preserve_byte_order_mark = true;
    const auto preserved = diagnose_encoding_and_line_endings(utf8_bom, preserve_options);
    REQUIRE(report_of(preserved).utf8_preview.has_value());
    CHECK(*report_of(preserved).utf8_preview == utf8_bom);
    CHECK_FALSE(report_of(preserved).byte_order_mark_removed);

    const std::string utf16le{"\xFF\xFEh\0i\0\r\0\n\0", 10U};
    const auto utf16_result = diagnose_encoding_and_line_endings(utf16le);
    const auto& utf16_report = report_of(utf16_result);
    REQUIRE(utf16_report.utf8_preview.has_value());
    CHECK(utf16_report.detected_encoding == TextEncoding::utf16_le);
    CHECK(*utf16_report.utf8_preview == "hi\r\n");
    CHECK(utf16_report.crlf_count == 1U);
}

TEST_CASE("Encoding doctor detects BOM-less UTF-16 and UTF-32 from repeated zero-byte lanes") {
    struct Case {
        TextEncoding encoding;
        std::string source;
    };
    const std::array<Case, 4U> cases{{
        {TextEncoding::utf16_le, std::string{"h\0i\0!\0", 6U}},
        {TextEncoding::utf16_be, std::string{"\0h\0i\0!", 6U}},
        {TextEncoding::utf32_le, std::string{"h\0\0\0i\0\0\0!\0\0\0", 12U}},
        {TextEncoding::utf32_be, std::string{"\0\0\0h\0\0\0i\0\0\0!", 12U}},
    }};

    for (const auto& test_case : cases) {
        const auto result = diagnose_encoding_and_line_endings(test_case.source);
        const auto& report = report_of(result);
        REQUIRE(report.utf8_preview.has_value());
        CHECK(report.detected_encoding == test_case.encoding);
        CHECK(report.detection_method == "UTF zero-byte pattern");
        CHECK(report.detection_confidence == 90);
        CHECK(*report.utf8_preview == "hi!");
    }

    EncodingLineEndingOptions threshold_options;
    threshold_options.minimum_detection_confidence = 95;
    const auto below_threshold = diagnose_encoding_and_line_endings(cases.back().source, threshold_options);
    const auto& threshold_report = report_of(below_threshold);
    CHECK_FALSE(threshold_report.detected_encoding.has_value());
    CHECK_FALSE(threshold_report.utf8_preview.has_value());
    REQUIRE(threshold_report.encoding_candidates.size() == 1U);
    CHECK(threshold_report.encoding_candidates[0].encoding == TextEncoding::utf32_be);
}

TEST_CASE("Encoding doctor converts explicitly selected common legacy encodings") {
    const std::string source{"Caf\xE9", 4U};
    EncodingLineEndingOptions options;
    options.source_encoding = TextEncoding::windows_1252;

    const auto result = diagnose_encoding_and_line_endings(source, options);
    const auto& report = report_of(result);

    REQUIRE(report.utf8_preview.has_value());
    CHECK(report.detected_encoding == TextEncoding::windows_1252);
    CHECK(*report.utf8_preview == "Caf\xC3\xA9");
    CHECK(report.source_preview == source);
}

TEST_CASE("Encoding doctor converts the supported regional legacy encodings explicitly") {
    struct Case {
        TextEncoding encoding;
        std::string source;
        std::string expected_utf8;
    };
    const std::array<Case, 8U> cases{{
        {TextEncoding::iso_8859_1, std::string{"caf\xE9", 4U}, "caf\xC3\xA9"},
        {TextEncoding::shift_jis, std::string{"\x82\xA0", 2U}, "\xE3\x81\x82"},
        {TextEncoding::gb18030, std::string{"\xD6\xD0\xCE\xC4", 4U}, "\xE4\xB8\xAD\xE6\x96\x87"},
        {TextEncoding::big5, std::string{"\xA4\xA4\xA4\xE5", 4U}, "\xE4\xB8\xAD\xE6\x96\x87"},
        {TextEncoding::windows_1252, std::string{"caf\xE9", 4U}, "caf\xC3\xA9"},
        {TextEncoding::windows_1250, std::string{"\xA3", 1U}, "\xC5\x81"},
        {TextEncoding::windows_1251, std::string{"\xC0", 1U}, "\xD0\x90"},
        {TextEncoding::iso_8859_2, std::string{"\xA1", 1U}, "\xC4\x84"},
    }};

    for (const auto& test_case : cases) {
        EncodingLineEndingOptions options;
        options.source_encoding = test_case.encoding;
        const auto result = diagnose_encoding_and_line_endings(test_case.source, options);
        const auto& report = report_of(result);
        REQUIRE(report.utf8_preview.has_value());
        CHECK(*report.utf8_preview == test_case.expected_utf8);
        CHECK(report.detected_encoding == test_case.encoding);
        CHECK(report.source_preview == test_case.source);
    }
}

TEST_CASE("Encoding doctor converts UTF-16 big-endian and preserves a matching BOM on request") {
    const std::string source{"\xFE\xFF\0h\0i", 6U};
    EncodingLineEndingOptions options;
    options.preserve_byte_order_mark = true;
    const auto result = diagnose_encoding_and_line_endings(source, options);
    const auto& report = report_of(result);

    REQUIRE(report.utf8_preview.has_value());
    CHECK(report.detected_encoding == TextEncoding::utf16_be);
    CHECK(report.has_byte_order_mark);
    CHECK_FALSE(report.byte_order_mark_removed);
    CHECK(*report.utf8_preview == std::string{"\xEF\xBB\xBFhi", 5U});
}

TEST_CASE("Encoding doctor reports invalid bytes and requires explicit replacement consent") {
    // Split the hex escape from the following text so the literal keeps every byte.
    const std::string invalid{"valid\xFF" "tail"};
    EncodingLineEndingOptions options;
    options.source_encoding = TextEncoding::utf8;

    const auto rejected = diagnose_encoding_and_line_endings(invalid, options);
    const auto& rejected_report = report_of(rejected);
    CHECK_FALSE(rejected_report.utf8_preview.has_value());
    CHECK(rejected_report.invalid_byte_offset == 5U);
    CHECK_FALSE(rejected_report.converted_invalid_sequences);

    options.replace_invalid_sequences = true;
    const auto replaced = diagnose_encoding_and_line_endings(invalid, options);
    const auto& replaced_report = report_of(replaced);
    REQUIRE(replaced_report.utf8_preview.has_value());
    CHECK(replaced_report.converted_invalid_sequences);
    CHECK(*replaced_report.utf8_preview == "valid\xEF\xBF\xBDtail");
    CHECK(replaced_report.source_preview == invalid);
}

TEST_CASE("Encoding doctor offers mojibake repair as a review-only candidate") {
    // "François" UTF-8 bytes decoded as Latin-1 and re-encoded as UTF-8; adjacent hex escapes
    // are split so the compiler cannot merge them with the following hex-digit letters.
    const std::string source = "Fran" "\xC3\x83\xC2\xA7" "ais";
    const auto result = diagnose_encoding_and_line_endings(source);
    const auto& report = report_of(result);

    REQUIRE(report.utf8_preview.has_value());
    CHECK(report.likely_mojibake);
    REQUIRE(report.mojibake_repair_preview.has_value());
    CHECK(*report.mojibake_repair_preview == "Fran" "\xC3\xA7" "ais");
    CHECK(*report.utf8_preview == source);
}

TEST_CASE("Encoding doctor can offer a separate Cyrillic Windows-1251 mojibake candidate") {
    const std::string intended_utf8 = "\xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82";
    EncodingLineEndingOptions wrong_source_options;
    wrong_source_options.source_encoding = TextEncoding::windows_1251;
    wrong_source_options.offer_mojibake_repair = false;
    const auto corrupted_result = diagnose_encoding_and_line_endings(intended_utf8, wrong_source_options);
    const auto& corrupted_report = report_of(corrupted_result);
    REQUIRE(corrupted_report.utf8_preview.has_value());

    const auto diagnosis = diagnose_encoding_and_line_endings(*corrupted_report.utf8_preview);
    const auto& report = report_of(diagnosis);
    CHECK(report.likely_mojibake);
    REQUIRE(report.mojibake_repair_preview.has_value());
    CHECK(*report.mojibake_repair_preview == intended_utf8);
}

TEST_CASE("Encoding doctor converts explicit and byte-order-mark-selected UTF-32") {
    const std::string utf32le{"\xFF\xFE\0\0\x78\0\0\0", 8U};
    const auto utf32le_result = diagnose_encoding_and_line_endings(utf32le);
    const auto& utf32le_report = report_of(utf32le_result);
    REQUIRE(utf32le_report.utf8_preview.has_value());
    CHECK(utf32le_report.detected_encoding == TextEncoding::utf32_le);
    CHECK(utf32le_report.detected_encoding_name == "UTF-32LE");
    CHECK(utf32le_report.has_byte_order_mark);
    CHECK(utf32le_report.byte_order_mark_removed);
    CHECK(*utf32le_report.utf8_preview == "x");

    const std::string utf32be{"\0\0\xFE\xFF\0\0\0\x78", 8U};
    const auto utf32be_result = diagnose_encoding_and_line_endings(utf32be);
    const auto& utf32be_report = report_of(utf32be_result);
    REQUIRE(utf32be_report.utf8_preview.has_value());
    CHECK(utf32be_report.detected_encoding == TextEncoding::utf32_be);
    CHECK(*utf32be_report.utf8_preview == "x");

    EncodingLineEndingOptions preserve_options;
    preserve_options.source_encoding = TextEncoding::utf32_le;
    preserve_options.preserve_byte_order_mark = true;
    const auto preserved_result = diagnose_encoding_and_line_endings(utf32le, preserve_options);
    const auto& preserved = report_of(preserved_result);
    REQUIRE(preserved.utf8_preview.has_value());
    CHECK_FALSE(preserved.byte_order_mark_removed);
    CHECK(*preserved.utf8_preview == std::string{"\xEF\xBB\xBFx", 4U});

    const std::string invalid_scalar{"\xFF\xFE\0\0\0\0\x11\0", 8U};
    EncodingLineEndingOptions strict_options;
    strict_options.source_encoding = TextEncoding::utf32_le;
    const auto strict_result = diagnose_encoding_and_line_endings(invalid_scalar, strict_options);
    const auto& strict = report_of(strict_result);
    CHECK_FALSE(strict.utf8_preview.has_value());
    CHECK(strict.invalid_byte_offset == 4U);

    strict_options.replace_invalid_sequences = true;
    const auto replacement_result = diagnose_encoding_and_line_endings(invalid_scalar, strict_options);
    const auto& replacement = report_of(replacement_result);
    REQUIRE(replacement.utf8_preview.has_value());
    CHECK(replacement.converted_invalid_sequences);
    CHECK(*replacement.utf8_preview == "\xEF\xBF\xBD");
}

TEST_CASE("Encoding doctor bounds input and options") {

    const std::string too_large(nudglet::diagnostics::kEncodingDoctorMaximumInputBytes + 1U, 'a');
    const auto bounded = diagnose_encoding_and_line_endings(too_large);
    REQUIRE(std::holds_alternative<OperationError>(bounded));
    CHECK(error_of(bounded).code == OperationErrorCode::invalid_input);

    EncodingLineEndingOptions invalid_options;
    invalid_options.minimum_detection_confidence = 101;
    const auto invalid = diagnose_encoding_and_line_endings("text", invalid_options);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(error_of(invalid).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Encoding doctor observes cancellation before processing") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = diagnose_encoding_and_line_endings("text", {}, cancellation.get_token());

    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}
