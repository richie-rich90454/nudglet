// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/binary_hex_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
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
using nudglet::diagnostics::BinaryComparisonOptions;
using nudglet::diagnostics::BinaryComparisonReport;
using nudglet::diagnostics::BinaryFormat;
using nudglet::diagnostics::BinaryInspectorOptions;
using nudglet::diagnostics::BinaryInspectorReport;
using nudglet::diagnostics::BinarySignatureMatch;
using nudglet::diagnostics::compare_binary_bytes;
using nudglet::diagnostics::extract_binary_region;
using nudglet::diagnostics::inspect_binary_bytes;

BinaryInspectorReport report_of(const OperationResult<BinaryInspectorReport>& result) {
    REQUIRE(std::holds_alternative<BinaryInspectorReport>(result));
    return std::get<BinaryInspectorReport>(result);
}

BinaryComparisonReport comparison_of(const OperationResult<BinaryComparisonReport>& result) {
    REQUIRE(std::holds_alternative<BinaryComparisonReport>(result));
    return std::get<BinaryComparisonReport>(result);
}

OperationError error_of(const OperationResult<BinaryInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

OperationError comparison_error_of(const OperationResult<BinaryComparisonReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

OperationError region_error_of(const OperationResult<nudglet::diagnostics::BinaryRegion>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string field_value(const BinaryInspectorReport& report, std::string_view name) {
    const auto field = std::find_if(report.header_fields.begin(), report.header_fields.end(),
                                    [name](const auto& candidate) { return candidate.name == name; });
    REQUIRE(field != report.header_fields.end());
    return field->value;
}

TEST_CASE("Binary inspector renders bounded hex rows with stable absolute offsets and printable ASCII") {
    const std::string bytes{"A\0\x1f~\xff" "BCD", 8U};
    const auto original = bytes;
    const BinaryInspectorOptions options{2U, 5U, 8U};
    const auto report = report_of(inspect_binary_bytes(bytes, options));

    CHECK(bytes == original);
    CHECK(report.total_bytes == bytes.size());
    CHECK(report.view_offset == 2U);
    CHECK(report.bytes_shown == 5U);
    CHECK(report.view_truncated);
    REQUIRE(report.rows.size() == 1U);
    CHECK(report.rows[0].offset == 2U);
    CHECK(report.rows[0].byte_count == 5U);
    CHECK(report.rows[0].hexadecimal == "1F 7E FF 42 43");
    CHECK(report.rows[0].ascii == ".~.BC");
}

TEST_CASE("Binary inspector supports multiple rows, paging, and an explicitly empty view") {
    const std::string bytes = "0123456789abcdefg";
    const auto first_page = report_of(inspect_binary_bytes(bytes, {3U, 10U, 8U}));
    REQUIRE(first_page.rows.size() == 2U);
    CHECK(first_page.rows[0].offset == 3U);
    CHECK(first_page.rows[0].hexadecimal == "33 34 35 36 37 38 39 61");
    CHECK(first_page.rows[1].offset == 11U);
    CHECK(first_page.rows[1].hexadecimal == "62 63");
    CHECK(first_page.bytes_shown == 10U);
    CHECK(first_page.view_truncated);

    const auto end_page = report_of(inspect_binary_bytes(bytes, {bytes.size(), 16U, 16U}));
    CHECK(end_page.bytes_shown == 0U);
    CHECK(end_page.rows.empty());
    CHECK_FALSE(end_page.view_truncated);

    const auto zero_length = report_of(inspect_binary_bytes(bytes, {0U, 0U, 16U}));
    CHECK(zero_length.bytes_shown == 0U);
    CHECK(zero_length.view_truncated);
}

TEST_CASE("Binary inspector distinguishes empty, unknown, partial, and recognized signatures") {
    const auto empty = report_of(inspect_binary_bytes({}));
    CHECK(empty.format == BinaryFormat::empty);
    CHECK(empty.signature_match == BinarySignatureMatch::none);
    CHECK(empty.rows.empty());

    const auto unknown = report_of(inspect_binary_bytes("not a known format"));
    CHECK(unknown.format == BinaryFormat::unknown);
    CHECK(unknown.signature_match == BinarySignatureMatch::none);
    CHECK(unknown.possible_formats.empty());

    const auto truncated = report_of(inspect_binary_bytes(std::string_view("\x89P", 2U)));
    CHECK(truncated.format == BinaryFormat::unknown);
    CHECK(truncated.signature_match == BinarySignatureMatch::partial);
    CHECK(truncated.possible_formats == std::vector<std::string>{"PNG image"});

    const std::string pdf = "%PDF-1.7\n";
    const auto recognized = report_of(inspect_binary_bytes(pdf));
    CHECK(recognized.format == BinaryFormat::pdf);
    CHECK(recognized.signature_match == BinarySignatureMatch::exact);
    CHECK(field_value(recognized, "PDF version") == "1.7");

    const auto malformed_version = report_of(inspect_binary_bytes("%PDF-x.7"));
    CHECK(malformed_version.format == BinaryFormat::pdf);
    CHECK(std::none_of(malformed_version.header_fields.begin(), malformed_version.header_fields.end(),
                       [](const auto& field) { return field.name == "PDF version"; }));
}

TEST_CASE("Binary inspector identifies its documented common file signatures") {
    using Case = std::pair<std::string, BinaryFormat>;
    std::vector<Case> cases;
    cases.emplace_back(std::string("\x89PNG\r\n\x1a\n", 8U), BinaryFormat::png);
    cases.emplace_back(std::string("\xff\xd8\xff", 3U), BinaryFormat::jpeg);
    cases.emplace_back("GIF89a", BinaryFormat::gif);
    cases.emplace_back(std::string("PK\x03\x04", 4U), BinaryFormat::zip);
    cases.emplace_back(std::string("\x1f\x8b\x08", 3U), BinaryFormat::gzip);
    cases.emplace_back(std::string("7z\xbc\xaf\x27\x1c", 6U), BinaryFormat::seven_zip);
    cases.emplace_back(std::string("Rar!\x1a\x07\x00", 7U), BinaryFormat::rar);
    cases.emplace_back("%PDF-1.7", BinaryFormat::pdf);
    cases.emplace_back(std::string("SQLite format 3\0", 16U), BinaryFormat::sqlite);
    cases.emplace_back(std::string("\x7f"
                                   "ELF",
                                   4U),
                       BinaryFormat::elf);
    cases.emplace_back(std::string("\0asm", 4U), BinaryFormat::webassembly);
    cases.emplace_back("BM", BinaryFormat::bmp);
    cases.emplace_back(std::string("II*\0", 4U), BinaryFormat::tiff);
    cases.emplace_back(std::string("RIFF\0\0\0\0WEBP", 12U), BinaryFormat::webp);
    cases.emplace_back(std::string("RIFF\0\0\0\0WAVE", 12U), BinaryFormat::wave);
    cases.emplace_back(std::string("RIFF\0\0\0\0AVI ", 12U), BinaryFormat::avi);
    cases.emplace_back(std::string("RIFF\0\0\0\0????", 12U), BinaryFormat::riff);
    cases.emplace_back("0000ftyp", BinaryFormat::mp4);
    cases.emplace_back("MZ", BinaryFormat::dos_mz);
    cases.emplace_back(std::string("\xfe\xed\xfa\xcf", 4U), BinaryFormat::mach_o);
    cases.emplace_back(std::string("\0\0\x01\0", 4U), BinaryFormat::windows_icon);
    std::string tar(262U, '\0');
    tar.replace(257U, 5U, "ustar");
    cases.emplace_back(std::move(tar), BinaryFormat::tar);

    for (std::size_t index = 0U; index < cases.size(); ++index) {
        CAPTURE(index);
        const auto report = report_of(inspect_binary_bytes(cases[index].first));
        CHECK(report.format == cases[index].second);
        CHECK(report.signature_match == BinarySignatureMatch::exact);
    }
}

TEST_CASE("Binary inspector interprets common image and container header fields safely") {
    std::string png("\x89PNG\r\n\x1a\n", 8U);
    png.append("\0\0\0\x0dIHDR", 8U);
    png.append("\0\0\x02\x80\0\0\x01\xe0\x08\x06\0\0\0", 13U);
    const auto png_report = report_of(inspect_binary_bytes(png));
    CHECK(png_report.format == BinaryFormat::png);
    CHECK(field_value(png_report, "First chunk type") == "49 48 44 52");
    CHECK(field_value(png_report, "Image width") == "640");
    CHECK(field_value(png_report, "Image height") == "480");
    CHECK(field_value(png_report, "Bit depth") == "8");

    std::string gif = "GIF89a";
    gif.append("\x20\x03\x58\x02", 4U);
    const auto gif_report = report_of(inspect_binary_bytes(gif));
    CHECK(gif_report.format == BinaryFormat::gif);
    CHECK(field_value(gif_report, "Canvas width") == "800");
    CHECK(field_value(gif_report, "Canvas height") == "600");

    const std::string jpeg = std::string("\xff\xd8\xff\xc0\0\x08\x08\0\x02\0\x03\x03", 12U);
    const auto jpeg_report = report_of(inspect_binary_bytes(jpeg));
    CHECK(jpeg_report.format == BinaryFormat::jpeg);
    CHECK(field_value(jpeg_report, "Image width") == "3");
    CHECK(field_value(jpeg_report, "Image height") == "2");

    std::string riff = "RIFF";
    riff.append("\x24\0\0\0WAVE", 8U);
    const auto riff_report = report_of(inspect_binary_bytes(riff));
    CHECK(riff_report.format == BinaryFormat::wave);
    CHECK(field_value(riff_report, "Declared container size") == "44");
    CHECK(field_value(riff_report, "Form type") == "57 41 56 45");

    std::string zip(30U, '\0');
    zip[0U] = 'P';
    zip[1U] = 'K';
    zip[2U] = '\x03';
    zip[3U] = '\x04';
    zip[6U] = 1;
    zip[8U] = 8;
    zip[26U] = 10;
    zip += "secret.txt";
    const auto zip_report = report_of(inspect_binary_bytes(zip));
    CHECK(zip_report.format == BinaryFormat::zip);
    CHECK(field_value(zip_report, "General-purpose flags") == "0x1");
    CHECK(field_value(zip_report, "Compression method") == "8");
    CHECK(field_value(zip_report, "Filename byte length") == "10");
    CHECK(
        std::none_of(zip_report.header_fields.begin(), zip_report.header_fields.end(),
                     [](const auto& field) { return field.value.find("secret.txt") != std::string::npos; }));
}

TEST_CASE("Binary inspector reads executable metadata using declared byte order and checked offsets") {
    std::string elf("\x7f"
                    "ELF",
                    4U);
    elf.append("\x02\x01\x01\0", 4U);
    elf.append(8U, '\0');
    elf.append("\x02\0\x3e\0", 4U);
    const auto elf_report = report_of(inspect_binary_bytes(elf));
    CHECK(elf_report.format == BinaryFormat::elf);
    CHECK(field_value(elf_report, "ELF class") == "64-bit");
    CHECK(field_value(elf_report, "Byte order") == "little-endian");
    CHECK(field_value(elf_report, "Machine") == "0x3E");

    std::string pe(64U, '\0');
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[60] = 64;
    pe.append(std::string_view("PE\0\0", 4U));
    pe.append("\x64\x86\x03\0", 4U);
    pe.append(12U, '\0');
    pe.append("\xf0\0", 2U);
    const auto pe_report = report_of(inspect_binary_bytes(pe));
    CHECK(pe_report.format == BinaryFormat::portable_executable);
    CHECK(field_value(pe_report, "PE header offset") == "64");
    CHECK(field_value(pe_report, "Machine") == "0x8664");
    CHECK(field_value(pe_report, "Section count") == "3");

    std::string malformed_pe(64U, '\0');
    malformed_pe[0] = 'M';
    malformed_pe[1] = 'Z';
    malformed_pe[60] = static_cast<char>(0xFF);
    malformed_pe[61] = static_cast<char>(0xFF);
    malformed_pe[62] = static_cast<char>(0xFF);
    malformed_pe[63] = static_cast<char>(0xFF);
    const auto malformed_report = report_of(inspect_binary_bytes(malformed_pe));
    CHECK(malformed_report.format == BinaryFormat::dos_mz);
}

TEST_CASE("Binary inspector formats repeated calls deterministically") {
    const std::string bytes("\x1f\x8b\x08\0\x01\0\0\0\0\xffpayload", 17U);
    const auto first = report_of(inspect_binary_bytes(bytes));
    const auto second = report_of(inspect_binary_bytes(bytes));

    CHECK(first.format == second.format);
    CHECK(first.signature_match == second.signature_match);
    REQUIRE(first.header_fields.size() == second.header_fields.size());
    REQUIRE(first.rows.size() == second.rows.size());
    for (std::size_t index = 0U; index < first.header_fields.size(); ++index) {
        CHECK(first.header_fields[index].name == second.header_fields[index].name);
        CHECK(first.header_fields[index].value == second.header_fields[index].value);
        CHECK(first.header_fields[index].offset == second.header_fields[index].offset);
        CHECK(first.header_fields[index].byte_length == second.header_fields[index].byte_length);
    }
    for (std::size_t index = 0U; index < first.rows.size(); ++index) {
        CHECK(first.rows[index].offset == second.rows[index].offset);
        CHECK(first.rows[index].hexadecimal == second.rows[index].hexadecimal);
        CHECK(first.rows[index].ascii == second.rows[index].ascii);
    }
}

TEST_CASE("Binary comparison reports exact offsets, missing bytes, and bounded difference lists") {
    const auto identical = comparison_of(compare_binary_bytes("abcdef", "abcdef"));
    CHECK(identical.inputs_identical == true);
    CHECK(identical.compared_range_equal);
    CHECK(identical.difference_count == 0U);
    CHECK(identical.bytes_compared == 6U);

    const auto changed = comparison_of(compare_binary_bytes("abcdef", "abXdeY"));
    CHECK(changed.inputs_identical == false);
    CHECK_FALSE(changed.compared_range_equal);
    CHECK(changed.difference_count == 2U);
    REQUIRE(changed.differences.size() == 2U);
    CHECK(changed.differences[0].offset == 2U);
    CHECK(changed.differences[0].left_byte == static_cast<std::uint8_t>('c'));
    CHECK(changed.differences[0].right_byte == static_cast<std::uint8_t>('X'));
    CHECK(changed.differences[1].offset == 5U);

    const auto longer_right = comparison_of(compare_binary_bytes("abc", "abcd"));
    CHECK(longer_right.difference_count == 1U);
    REQUIRE(longer_right.differences.size() == 1U);
    CHECK_FALSE(longer_right.differences[0].left_byte.has_value());
    CHECK(longer_right.differences[0].right_byte == static_cast<std::uint8_t>('d'));

    const BinaryComparisonOptions bounded_options{0U, 6U, 1U};
    const auto bounded = comparison_of(compare_binary_bytes("abcdef", "XbYdZe", bounded_options));
    CHECK(bounded.difference_count == 4U);
    CHECK(bounded.differences.size() == 1U);
    CHECK(bounded.difference_list_truncated);
}

TEST_CASE("Binary comparison supports offset windows and reports incomplete coverage") {
    const auto empty = comparison_of(compare_binary_bytes({}, {}));
    CHECK(empty.inputs_identical == true);
    CHECK(empty.compared_range_equal);

    const auto same_window =
        comparison_of(compare_binary_bytes("prefix-abc-tail", "others-abc-end", {7U, 3U, 10U}));
    CHECK(same_window.bytes_compared == 3U);
    CHECK(same_window.compared_range_equal);
    CHECK_FALSE(same_window.inputs_identical.has_value());

    const auto limited = comparison_of(compare_binary_bytes("0123456789", "012345678X", {0U, 5U, 10U}));
    CHECK(limited.bytes_compared == 5U);
    CHECK(limited.comparison_truncated);
    CHECK(limited.compared_range_equal);
    CHECK_FALSE(limited.inputs_identical.has_value());

    const auto offset_end = comparison_of(compare_binary_bytes("same", "same", {4U, 8U, 8U}));
    CHECK(offset_end.bytes_compared == 0U);
    CHECK(offset_end.compared_range_equal);
    CHECK_FALSE(offset_end.inputs_identical.has_value());
}

TEST_CASE("Binary region extraction copies exactly the selected bytes without modifying input") {
    const std::string input{"A\0B\xff" "C", 5U};
    const auto original = input;
    const auto extracted = extract_binary_region(input, 1U, 3U);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::BinaryRegion>(extracted));
    const auto& region = std::get<nudglet::diagnostics::BinaryRegion>(extracted);
    CHECK(region.offset == 1U);
    CHECK(region.bytes == std::string("\0B\xff", 3U));
    CHECK(input == original);

    const auto empty_at_end = extract_binary_region(input, input.size(), 0U);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::BinaryRegion>(empty_at_end));
    CHECK(std::get<nudglet::diagnostics::BinaryRegion>(empty_at_end).bytes.empty());
}

TEST_CASE("Binary inspector rejects invalid ranges and requests over documented limits") {
    CHECK(error_of(inspect_binary_bytes("abc", {4U, 1U, 16U})).code == OperationErrorCode::invalid_input);
    CHECK(error_of(inspect_binary_bytes("abc", {0U, 1U, 7U})).code == OperationErrorCode::invalid_input);
    CHECK(error_of(inspect_binary_bytes(
                       "abc", {0U, nudglet::diagnostics::kBinaryHexInspectorMaximumViewBytes + 1U, 16U}))
              .code == OperationErrorCode::invalid_input);

    CHECK(comparison_error_of(compare_binary_bytes("a", "a", {2U, 1U, 1U})).code ==
          OperationErrorCode::invalid_input);
    CHECK(comparison_error_of(
              compare_binary_bytes(
                  "a", "a", {0U, nudglet::diagnostics::kBinaryHexInspectorMaximumComparisonBytes + 1U, 1U}))
              .code == OperationErrorCode::invalid_input);
    CHECK(comparison_error_of(
              compare_binary_bytes(
                  "a", "a", {0U, 1U, nudglet::diagnostics::kBinaryHexInspectorMaximumDifferences + 1U}))
              .code == OperationErrorCode::invalid_input);

    CHECK(region_error_of(extract_binary_region("abc", 2U, 2U)).code == OperationErrorCode::invalid_input);
    CHECK(region_error_of(extract_binary_region(
                              "abc", 0U, nudglet::diagnostics::kBinaryHexInspectorMaximumRegionBytes + 1U))
              .code == OperationErrorCode::invalid_input);
}

TEST_CASE("Binary inspection, comparison, and extraction honor cancellation") {
    std::stop_source source;
    source.request_stop();

    CHECK(error_of(inspect_binary_bytes("data", {}, source.get_token())).code ==
          OperationErrorCode::cancelled);
    CHECK(comparison_error_of(compare_binary_bytes("data", "data", {}, source.get_token())).code ==
          OperationErrorCode::cancelled);
    CHECK(region_error_of(extract_binary_region("data", 0U, 1U, source.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
