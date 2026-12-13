// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/subtitle_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::SubtitleEncoding;
using nudglet::diagnostics::SubtitleFormat;
using nudglet::diagnostics::SubtitleRepairOptions;
using nudglet::diagnostics::SubtitleRepairReport;
using nudglet::diagnostics::repair_subtitle;

const SubtitleRepairReport& report_of(const nudglet::OperationResult<SubtitleRepairReport>& result) {
    REQUIRE(std::holds_alternative<SubtitleRepairReport>(result));
    return std::get<SubtitleRepairReport>(result);
}

const OperationError& error_of(const nudglet::OperationResult<SubtitleRepairReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Subtitle repair normalizes SRT numbering, timestamps, and line endings") {
    const std::string input =
        "7\r\n00:00:01,5 --> 00:00:02,000\r\nFirst cue\r\n\r\n"
        "3\r\n00:00:03,000 --> 00:00:04,000\r\nSecond cue\r\n";
    const auto result = repair_subtitle(input);
    const auto& report = report_of(result);

    CHECK(report.format == SubtitleFormat::srt);
    CHECK(report.cue_count == 2U);
    CHECK(report.repaired_cue_count == 2U);
    CHECK(report.output_changed);
    CHECK(report.output_utf8.find("1\n00:00:01,500 --> 00:00:02,000\nFirst cue") != std::string::npos);
    CHECK(report.output_utf8.find("2\n00:00:03,000 --> 00:00:04,000\nSecond cue") != std::string::npos);
    CHECK(report.output_utf8.find("\r") == std::string::npos);
}

TEST_CASE("Subtitle repair strictly decodes UTF-16LE and explicit Windows-1252") {
    const std::string srt = "1\n00:00:01,000 --> 00:00:02,000\nA subtitle\n";
    std::string utf16le{"\xFF\xFE", 2U};
    for (const unsigned char byte : srt) {
        utf16le.push_back(static_cast<char>(byte));
        utf16le.push_back('\0');
    }
    const auto utf16_result = repair_subtitle(utf16le);
    const auto& utf16_report = report_of(utf16_result);
    CHECK(utf16_report.detected_encoding == SubtitleEncoding::utf16_little_endian);
    CHECK(utf16_report.output_utf8.find("A subtitle") != std::string::npos);

    std::string legacy = "1\n00:00:01,000 --> 00:00:02,000\nCaf";
    legacy.push_back(static_cast<char>(0xE9));
    legacy.push_back('\n');
    SubtitleRepairOptions options;
    options.source_encoding = SubtitleEncoding::windows_1252;
    const auto legacy_result = repair_subtitle(legacy, options);
    const auto& legacy_report = report_of(legacy_result);
    CHECK(legacy_report.detected_encoding == SubtitleEncoding::windows_1252);
    CHECK(legacy_report.output_utf8.find("Caf\xC3\xA9") != std::string::npos);
}

TEST_CASE("Subtitle repair adds a WebVTT header and preserves cue identifiers and settings") {
    SubtitleRepairOptions options;
    options.format = SubtitleFormat::vtt;
    const std::string input = "chapter-a\n00:00:01,000 --> 00:00:02,000 align:start\nVTT cue\n";
    const auto result = repair_subtitle(input, options);
    const auto& report = report_of(result);

    CHECK(report.format == SubtitleFormat::vtt);
    CHECK(report.cue_count == 1U);
    CHECK(report.output_utf8.starts_with("WEBVTT\n\nchapter-a\n"));
    CHECK(report.output_utf8.find("00:00:01.000 --> 00:00:02.000 align:start") != std::string::npos);
    CHECK(report.output_utf8.find("VTT cue") != std::string::npos);
}

TEST_CASE("Subtitle repair normalizes ASS dialogue timestamps without splitting text commas") {
    const std::string input =
        "[Script Info]\nTitle: Example\n[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,00:0:1.50,00:0:2.50,Default,,0,0,0,,Text,with,commas\n";
    const auto result = repair_subtitle(input);
    const auto& report = report_of(result);

    CHECK(report.format == SubtitleFormat::ass);
    CHECK(report.cue_count == 1U);
    CHECK(report.repaired_cue_count == 1U);
    CHECK(report.output_utf8.find("Dialogue: 0,0:00:01.50,0:00:02.50,Default,,0,0,0,,Text,with,commas") !=
          std::string::npos);
}

TEST_CASE("Subtitle repair preserves malformed blocks and reports errors without exposing cue text") {
    const std::string private_text = "Secret dialogue must remain in preview only.";
    const auto result = repair_subtitle("8\nnot a timestamp\n" + private_text + "\n");
    const auto& report = report_of(result);

    CHECK(report.contains_errors);
    CHECK(report.output_utf8.find(private_text) != std::string::npos);
    REQUIRE_FALSE(report.findings.empty());
    CHECK(report.findings.front().code == "cue_timing_missing");
    CHECK(report.findings.front().message.find(private_text) == std::string::npos);
}

TEST_CASE("Subtitle repair enforces byte bounds and cancellation") {
    SubtitleRepairOptions small_input;
    small_input.maximum_input_bytes = 4U;
    const auto too_large = repair_subtitle("12345", small_input);
    REQUIRE(std::holds_alternative<OperationError>(too_large));
    CHECK(error_of(too_large).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = repair_subtitle("1\n00:00:01,000 --> 00:00:02,000\nCue\n", {},
                                         cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

} // namespace
