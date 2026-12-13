// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/encoding_line_endings.h"

#include <unicode/ucnv.h>
#include <unicode/ucnv_err.h>
#include <unicode/ucsdet.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Converter = std::unique_ptr<UConverter, decltype(&ucnv_close)>;
using Detector = std::unique_ptr<UCharsetDetector, decltype(&ucsdet_close)>;

struct DecodeResult {
    std::vector<UChar> text;
    std::optional<std::size_t> invalid_offset;
    bool cancelled{};
    std::string error;
};

struct BomInfo {
    std::optional<TextEncoding> encoding;
    std::size_t length{};
    std::string name;
};

struct LineEndingCounts {
    std::size_t crlf{};
    std::size_t lf{};
    std::size_t cr{};
    std::size_t lines{};
    bool mixed{};
};

struct DetectedEncoding {
    TextEncoding encoding{TextEncoding::utf8};
    std::string name;
    int confidence{};
};

[[nodiscard]] bool starts_with(std::string_view input, std::string_view prefix) noexcept {
    return input.size() >= prefix.size() && input.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] BomInfo inspect_bom(std::string_view input) {
    if (starts_with(input, std::string_view{"\x00\x00\xFE\xFF", 4U})) {
        return {TextEncoding::utf32_be, 4U, "UTF-32BE BOM"};
    }
    if (starts_with(input, std::string_view{"\xFF\xFE\x00\x00", 4U})) {
        return {TextEncoding::utf32_le, 4U, "UTF-32LE BOM"};
    }
    if (starts_with(input, std::string_view{"\xEF\xBB\xBF", 3U})) {
        return {TextEncoding::utf8, 3U, "UTF-8 BOM"};
    }
    if (starts_with(input, std::string_view{"\xFF\xFE", 2U})) {
        return {TextEncoding::utf16_le, 2U, "UTF-16LE BOM"};
    }
    if (starts_with(input, std::string_view{"\xFE\xFF", 2U})) {
        return {TextEncoding::utf16_be, 2U, "UTF-16BE BOM"};
    }
    return {};
}

[[nodiscard]] const char* converter_name(TextEncoding encoding) noexcept {
    switch (encoding) {
    case TextEncoding::automatic:
        return nullptr;
    case TextEncoding::utf8:
        return "UTF-8";
    case TextEncoding::utf16_le:
        return "UTF-16LE";
    case TextEncoding::utf16_be:
        return "UTF-16BE";
    case TextEncoding::utf32_le:
        return "UTF-32LE";
    case TextEncoding::utf32_be:
        return "UTF-32BE";
    case TextEncoding::windows_1252:
        return "windows-1252";
    case TextEncoding::iso_8859_1:
        return "ISO-8859-1";
    case TextEncoding::shift_jis:
        return "Shift_JIS";
    case TextEncoding::gb18030:
        return "GB18030";
    case TextEncoding::big5:
        return "Big5";
    case TextEncoding::windows_1250:
        return "windows-1250";
    case TextEncoding::windows_1251:
        return "windows-1251";
    case TextEncoding::iso_8859_2:
        return "ISO-8859-2";
    }
    return nullptr;
}

[[nodiscard]] std::optional<TextEncoding> encoding_from_name(std::string_view name) noexcept {
    if (name == "UTF-8" || name == "UTF-8-BOM") {
        return TextEncoding::utf8;
    }
    if (name == "UTF-16LE") {
        return TextEncoding::utf16_le;
    }
    if (name == "UTF-16BE") {
        return TextEncoding::utf16_be;
    }
    if (name == "UTF-32LE") {
        return TextEncoding::utf32_le;
    }
    if (name == "UTF-32BE") {
        return TextEncoding::utf32_be;
    }
    if (name == "windows-1252") {
        return TextEncoding::windows_1252;
    }
    if (name == "ISO-8859-1") {
        return TextEncoding::iso_8859_1;
    }
    if (name == "Shift_JIS") {
        return TextEncoding::shift_jis;
    }
    if (name == "GB18030") {
        return TextEncoding::gb18030;
    }
    if (name == "Big5") {
        return TextEncoding::big5;
    }
    if (name == "windows-1250") {
        return TextEncoding::windows_1250;
    }
    if (name == "windows-1251") {
        return TextEncoding::windows_1251;
    }
    if (name == "ISO-8859-2") {
        return TextEncoding::iso_8859_2;
    }
    return std::nullopt;
}

[[nodiscard]] DecodeResult decode_bytes(std::string_view input, TextEncoding encoding, bool substitute,
                                        std::stop_token cancellation) {
    DecodeResult result;
    const auto* name = converter_name(encoding);
    if (name == nullptr) {
        result.error = "No converter is available for the selected source encoding.";
        return result;
    }

    UErrorCode status = U_ZERO_ERROR;
    Converter converter{ucnv_open(name, &status), &ucnv_close};
    if (U_FAILURE(status) || converter == nullptr) {
        result.error = "ICU could not open the selected source encoding.";
        return result;
    }

    UConverterToUCallback old_action = nullptr;
    const void* old_context = nullptr;
    status = U_ZERO_ERROR;
    ucnv_setToUCallBack(converter.get(), substitute ? UCNV_TO_U_CALLBACK_SUBSTITUTE : UCNV_TO_U_CALLBACK_STOP,
                        nullptr, &old_action, &old_context, &status);
    if (U_FAILURE(status)) {
        result.error = "ICU could not configure strict source decoding.";
        return result;
    }

    static constexpr char kEmptyInput[] = "";
    const auto* const begin = input.empty() ? kEmptyInput : input.data();
    const char* source = begin;
    const char* const source_limit = begin + input.size();
    bool finished = false;
    std::array<UChar, 512> buffer{};

    while (!finished) {
        if (cancellation.stop_requested()) {
            result.cancelled = true;
            return result;
        }
        UChar* target = buffer.data();
        UChar* const target_limit = buffer.data() + buffer.size();
        status = U_ZERO_ERROR;
        ucnv_toUnicode(converter.get(), &target, target_limit, &source, source_limit, nullptr, true, &status);
        result.text.insert(result.text.end(), buffer.data(), target);
        if (status == U_BUFFER_OVERFLOW_ERROR) {
            continue;
        }
        if (U_FAILURE(status)) {
            if (!substitute) {
                const auto consumed = static_cast<std::size_t>(source - begin);
                std::array<char, 32> invalid_bytes{};
                int8_t invalid_length = static_cast<int8_t>(invalid_bytes.size());
                UErrorCode invalid_status = U_ZERO_ERROR;
                ucnv_getInvalidChars(converter.get(), invalid_bytes.data(), &invalid_length, &invalid_status);
                const auto malformed_length = U_SUCCESS(invalid_status) && invalid_length > 0
                                                  ? static_cast<std::size_t>(invalid_length)
                                                  : 1U;
                result.invalid_offset = consumed >= malformed_length ? consumed - malformed_length : consumed;
            }
            result.error = "The input contains a byte sequence that is invalid for the selected encoding.";
            return result;
        }
        finished = true;
    }
    return result;
}

[[nodiscard]] bool printable_ascii_or_line_control(unsigned char byte) noexcept {
    return byte == 0x09U || byte == 0x0AU || byte == 0x0DU || byte >= 0x20U;
}

[[nodiscard]] std::optional<TextEncoding> detect_bomless_unicode(std::string_view input) noexcept {
    // Use only a small prefix and require a repeated zero-byte lane plus readable ASCII-range
    // code units. This targets ordinary BOM-less UTF-16/32 text without treating a single NUL or
    // an arbitrary binary prefix as sufficient evidence.
    constexpr std::size_t kSampleLimit = 512U;
    const auto sample = input.substr(0U, std::min(input.size(), kSampleLimit));
    const auto matches_layout = [sample](std::size_t width, std::size_t active_lane,
                                         std::size_t minimum_units, std::size_t zero_percent,
                                         std::size_t printable_percent) noexcept {
        const std::size_t units = sample.size() / width;
        if (units < minimum_units) {
            return false;
        }
        std::array<std::size_t, 4U> zero_counts{};
        std::size_t printable_active{};
        for (std::size_t unit = 0U; unit < units; ++unit) {
            for (std::size_t lane = 0U; lane < width; ++lane) {
                const auto byte = static_cast<unsigned char>(sample[unit * width + lane]);
                if (byte == 0U) {
                    ++zero_counts[lane];
                }
                if (lane == active_lane && printable_ascii_or_line_control(byte)) {
                    ++printable_active;
                }
            }
        }
        for (std::size_t lane = 0U; lane < width; ++lane) {
            if (lane != active_lane && zero_counts[lane] * 100U < units * zero_percent) {
                return false;
            }
        }
        return printable_active * 100U >= units * printable_percent;
    };

    // Check UTF-32 first because an ASCII UTF-32 stream also looks like a zero-padded UTF-16
    // stream when viewed as pairs of bytes.
    if (matches_layout(4U, 0U, 3U, 90U, 80U)) {
        return TextEncoding::utf32_le;
    }
    if (matches_layout(4U, 3U, 3U, 90U, 80U)) {
        return TextEncoding::utf32_be;
    }
    if (matches_layout(2U, 0U, 3U, 80U, 75U)) {
        return TextEncoding::utf16_le;
    }
    if (matches_layout(2U, 1U, 3U, 80U, 75U)) {
        return TextEncoding::utf16_be;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> encode_utf8(const std::vector<UChar>& input) {
    if (input.empty()) {
        return std::string{};
    }
    UErrorCode status = U_ZERO_ERROR;
    int32_t required = 0;
    u_strToUTF8(nullptr, 0, &required, input.data(), static_cast<int32_t>(input.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return std::nullopt;
    }
    std::string output(static_cast<std::size_t>(required), '\0');
    status = U_ZERO_ERROR;
    int32_t written = 0;
    u_strToUTF8(output.data(), required, &written, input.data(), static_cast<int32_t>(input.size()), &status);
    if (U_FAILURE(status) || written < 0) {
        return std::nullopt;
    }
    output.resize(static_cast<std::size_t>(written));
    return output;
}

[[nodiscard]] std::optional<std::string> encode_bytes(const std::vector<UChar>& input,
                                                      std::string_view encoding_name) {
    UErrorCode status = U_ZERO_ERROR;
    const std::string name(encoding_name);
    Converter converter{ucnv_open(name.c_str(), &status), &ucnv_close};
    if (U_FAILURE(status) || converter == nullptr) {
        return std::nullopt;
    }
    UConverterFromUCallback old_action = nullptr;
    const void* old_context = nullptr;
    status = U_ZERO_ERROR;
    ucnv_setFromUCallBack(converter.get(), UCNV_FROM_U_CALLBACK_STOP, nullptr, &old_action, &old_context,
                          &status);
    if (U_FAILURE(status)) {
        return std::nullopt;
    }

    static constexpr UChar kEmptyInput = 0;
    const UChar* source = input.empty() ? &kEmptyInput : input.data();
    const UChar* const source_limit = source + input.size();
    std::array<char, 1024> buffer{};
    std::string output;
    bool finished = false;
    while (!finished) {
        char* target = buffer.data();
        char* const target_limit = buffer.data() + buffer.size();
        status = U_ZERO_ERROR;
        ucnv_fromUnicode(converter.get(), &target, target_limit, &source, source_limit, nullptr, true,
                         &status);
        output.append(buffer.data(), static_cast<std::size_t>(target - buffer.data()));
        if (status == U_BUFFER_OVERFLOW_ERROR) {
            continue;
        }
        if (U_FAILURE(status)) {
            return std::nullopt;
        }
        finished = true;
    }
    return output;
}

[[nodiscard]] std::vector<DetectedEncoding> detect_encodings(std::string_view input,
                                                             std::stop_token cancellation) {
    std::vector<DetectedEncoding> result;
    if (cancellation.stop_requested()) {
        return result;
    }
    UErrorCode status = U_ZERO_ERROR;
    Detector detector{ucsdet_open(&status), &ucsdet_close};
    if (U_FAILURE(status) || detector == nullptr) {
        return result;
    }
    ucsdet_setText(detector.get(), input.data(), static_cast<int32_t>(input.size()), &status);
    if (U_FAILURE(status)) {
        return result;
    }
    int32_t count = 0;
    const UCharsetMatch** matches = ucsdet_detectAll(detector.get(), &count, &status);
    if (U_FAILURE(status) || matches == nullptr) {
        return result;
    }
    const auto limit = std::min<int32_t>(count, 8);
    for (int32_t index = 0; index < limit; ++index) {
        if (cancellation.stop_requested()) {
            return {};
        }
        status = U_ZERO_ERROR;
        const char* name = ucsdet_getName(matches[index], &status);
        if (U_FAILURE(status) || name == nullptr) {
            continue;
        }
        const auto encoding = encoding_from_name(name);
        if (!encoding.has_value()) {
            continue;
        }
        status = U_ZERO_ERROR;
        const int32_t confidence = ucsdet_getConfidence(matches[index], &status);
        if (U_FAILURE(status)) {
            continue;
        }
        const auto duplicate = std::find_if(result.begin(), result.end(), [&](const auto& candidate) {
            return candidate.encoding == *encoding;
        });
        if (duplicate == result.end()) {
            result.push_back(DetectedEncoding{*encoding, name, confidence});
        }
    }
    return result;
}

[[nodiscard]] LineEndingCounts count_line_endings(std::string_view text) noexcept {
    LineEndingCounts counts;
    bool ended_with_newline = false;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if (text[index] == '\r') {
            if (index + 1U < text.size() && text[index + 1U] == '\n') {
                ++counts.crlf;
                ++index;
            } else {
                ++counts.cr;
            }
            ended_with_newline = index + 1U == text.size();
        } else if (text[index] == '\n') {
            ++counts.lf;
            ended_with_newline = index + 1U == text.size();
        } else {
            ended_with_newline = false;
        }
    }
    const auto styles = static_cast<unsigned int>(counts.crlf != 0U) +
                        static_cast<unsigned int>(counts.lf != 0U) +
                        static_cast<unsigned int>(counts.cr != 0U);
    counts.mixed = styles > 1U;
    const auto breaks = counts.crlf + counts.lf + counts.cr;
    counts.lines = text.empty() ? 0U : breaks + static_cast<std::size_t>(!ended_with_newline);
    return counts;
}

[[nodiscard]] std::string apply_line_endings(std::string_view text, LineEndingStyle style) {
    if (style == LineEndingStyle::preserve) {
        return std::string(text);
    }
    std::string output;
    output.reserve(text.size());
    const std::string_view replacement = style == LineEndingStyle::lf     ? "\n"
                                         : style == LineEndingStyle::crlf ? "\r\n"
                                                                          : "\r";
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if (text[index] == '\r') {
            if (index + 1U < text.size() && text[index + 1U] == '\n') {
                ++index;
            }
            output.append(replacement);
        } else if (text[index] == '\n') {
            output.append(replacement);
        } else {
            output.push_back(text[index]);
        }
    }
    return output;
}

[[nodiscard]] std::size_t mojibake_score(std::string_view text) noexcept {
    constexpr std::array<std::string_view, 14> markers{
        "\xC3\x82",     "\xC3\x83", "\xC3\xA2\xE2\x82", "\xC3\x83\xC2", "\xC3\xAF\xC2\xBB\xC2\xBF",
        "\xEF\xBF\xBD", "\xC2\x80", "\xC2\x9D", "\xD0\xA0\xD1\x9F", "\xD0\xA1\xD0\x82",
        "\xD0\xA0\xD1\x91", "\xD0\xA0\xD0\x86", "\xD0\xA0\xC2\xB5", "\xD0\xA1\xE2\x80\x9A"};
    std::size_t score = 0U;
    for (const auto marker : markers) {
        std::size_t offset = 0U;
        while ((offset = text.find(marker, offset)) != std::string_view::npos) {
            ++score;
            offset += marker.size();
        }
    }
    return score;
}

void add_finding(EncodingLineEndingReport& report, EncodingFinding finding) {
    if (report.findings.size() >= kEncodingDoctorMaximumFindings) {
        if (!report.findings_truncated) {
            report.findings_truncated = true;
        }
        return;
    }
    report.findings.push_back(std::move(finding));
}

[[nodiscard]] std::optional<std::string> repair_mojibake(std::string_view text) {
    auto decoded = decode_bytes(text, TextEncoding::utf8, false, {});
    if (!decoded.error.empty()) {
        return std::nullopt;
    }
    std::optional<std::string> best_candidate;
    std::size_t best_score = mojibake_score(text);
    constexpr std::array<std::string_view, 2U> candidate_encodings{"windows-1252", "windows-1251"};
    for (const auto candidate_encoding : candidate_encodings) {
        const auto candidate_bytes = encode_bytes(decoded.text, candidate_encoding);
        if (!candidate_bytes.has_value()) {
            continue;
        }
        auto repaired = decode_bytes(*candidate_bytes, TextEncoding::utf8, false, {});
        if (!repaired.error.empty()) {
            continue;
        }
        const auto repaired_text = encode_utf8(repaired.text);
        if (!repaired_text.has_value()) {
            continue;
        }
        const auto repaired_score = mojibake_score(*repaired_text);
        if (repaired_score < best_score) {
            best_score = repaired_score;
            best_candidate = *repaired_text;
        }
    }
    return best_candidate;
}

[[nodiscard]] bool valid_options(const EncodingLineEndingOptions& options) noexcept {
    const bool encoding_valid = options.source_encoding == TextEncoding::automatic ||
                                converter_name(options.source_encoding) != nullptr;
    const bool line_ending_valid = options.target_line_endings == LineEndingStyle::preserve ||
                                   options.target_line_endings == LineEndingStyle::lf ||
                                   options.target_line_endings == LineEndingStyle::crlf ||
                                   options.target_line_endings == LineEndingStyle::cr;
    return encoding_valid && line_ending_valid && options.minimum_detection_confidence >= 0 &&
           options.minimum_detection_confidence <= 100;
}

} // namespace

OperationResult<EncodingLineEndingReport>
diagnose_encoding_and_line_endings(std::string_view input, const EncodingLineEndingOptions& options,
                                   std::stop_token cancellation) {
    if (!valid_options(options)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Minimum encoding-detection confidence must be between 0 and 100."};
    }
    if (input.size() > kEncodingDoctorMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Encoding & Line Ending Doctor accepts at most 1 MiB per input."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Encoding diagnosis was cancelled."};
    }

    EncodingLineEndingReport report;
    report.source_preview.assign(input);
    report.input_bytes = input.size();
    const auto bom = inspect_bom(input);
    report.has_byte_order_mark = bom.length != 0U;
    if (bom.length != 0U) {
        add_finding(report, EncodingFinding{EncodingFindingKind::byte_order_mark, "information", 0U,
                                            "The input begins with " + bom.name + "."});
    }
    TextEncoding selected = options.source_encoding;
    std::string detection_method = "explicit selection";
    int confidence = 100;
    std::vector<DetectedEncoding> detected;
    if (selected == TextEncoding::automatic) {
        if (bom.encoding.has_value()) {
            selected = *bom.encoding;
            detection_method = "byte-order mark";
        } else {
            const auto bomless_unicode = detect_bomless_unicode(input);
            if (bomless_unicode.has_value()) {
                selected = *bomless_unicode;
                detection_method = "UTF zero-byte pattern";
                confidence = 90;
                report.encoding_candidates.push_back(
                    EncodingCandidate{selected, std::string(converter_name(selected)), confidence});
                if (confidence < options.minimum_detection_confidence) {
                    add_finding(report,
                                EncodingFinding{EncodingFindingKind::low_confidence_detection, "warning",
                                                std::nullopt,
                                                "A repeated zero-byte pattern suggests BOM-less UTF-16 or UTF-32, "
                                                "but it is below the selected confidence threshold. Select the "
                                                "encoding explicitly to create a conversion preview."});
                    return report;
                }
            } else {
                auto utf8_check = decode_bytes(input, TextEncoding::utf8, false, cancellation);
                if (utf8_check.cancelled || cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "Encoding diagnosis was cancelled."};
                }
                if (utf8_check.error.empty()) {
                    selected = TextEncoding::utf8;
                    detection_method = "valid UTF-8";
                } else {
                    detected = detect_encodings(input, cancellation);
                    if (cancellation.stop_requested()) {
                        return OperationError{OperationErrorCode::cancelled,
                                              "Encoding diagnosis was cancelled."};
                    }
                    for (const auto& candidate : detected) {
                        report.encoding_candidates.push_back(
                            EncodingCandidate{candidate.encoding, candidate.name, candidate.confidence});
                    }
                    if (detected.empty() || detected.front().confidence < options.minimum_detection_confidence) {
                        report.invalid_byte_offset = utf8_check.invalid_offset;
                        add_finding(
                            report,
                            EncodingFinding{EncodingFindingKind::low_confidence_detection, "warning",
                                            utf8_check.invalid_offset,
                                            "The bytes are not valid UTF-8 and automatic legacy-encoding "
                                            "detection is not confident enough to create a conversion preview. "
                                            "Select a source encoding explicitly."});
                        if (utf8_check.invalid_offset.has_value()) {
                            add_finding(report, EncodingFinding{EncodingFindingKind::invalid_byte_sequence,
                                                                "error", utf8_check.invalid_offset,
                                                                "This byte sequence is not valid UTF-8."});
                        }
                        return report;
                    }
                    selected = detected.front().encoding;
                    detection_method = "ICU charset detection";
                    confidence = detected.front().confidence;
                }
            }
        }
    } else if (bom.encoding.has_value() && selected != *bom.encoding) {
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::byte_order_mark, "warning", 0U,
                                    "The explicitly selected encoding differs from the byte-order mark; "
                                    "the explicit selection is used and the prefix is retained as data."});
    }

    report.detected_encoding = selected;
    report.detected_encoding_name =
        converter_name(selected) == nullptr ? "unknown" : converter_name(selected);
    report.detection_method = std::move(detection_method);
    report.detection_confidence = confidence;
    const bool matching_bom = bom.encoding.has_value() && selected == *bom.encoding;
    const std::size_t source_offset = matching_bom ? bom.length : 0U;
    const auto bytes = input.substr(source_offset);
    auto decoded = decode_bytes(bytes, selected, false, cancellation);
    if (decoded.cancelled || cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Encoding diagnosis was cancelled."};
    }
    if (!decoded.error.empty()) {
        report.invalid_byte_offset = source_offset + decoded.invalid_offset.value_or(0U);
        add_finding(
            report,
            EncodingFinding{EncodingFindingKind::invalid_byte_sequence, "error", report.invalid_byte_offset,
                            "This byte sequence is invalid for " + report.detected_encoding_name + "."});
        if (!options.replace_invalid_sequences) {
            return report;
        }
        decoded = decode_bytes(bytes, selected, true, cancellation);
        if (decoded.cancelled || cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Encoding diagnosis was cancelled."};
        }
        if (!decoded.error.empty()) {
            return OperationError{OperationErrorCode::internal_error,
                                  "ICU could not create a replacement preview for invalid input bytes."};
        }
        report.converted_invalid_sequences = true;
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::replacement_character, "warning",
                                    report.invalid_byte_offset,
                                    "Invalid byte sequences are replaced with U+FFFD in the preview only."});
    }

    auto utf8 = encode_utf8(decoded.text);
    if (!utf8.has_value()) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not encode the decoded text as UTF-8."};
    }
    const bool has_invalid_utf8_replacement = utf8->find("\xEF\xBF\xBD") != std::string::npos;
    if (has_invalid_utf8_replacement && !report.converted_invalid_sequences) {
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::replacement_character, "warning", std::nullopt,
                                    "The decoded text contains the Unicode replacement character U+FFFD; "
                                    "it may have been present in the original text."});
    }

    if (matching_bom && options.preserve_byte_order_mark) {
        utf8->insert(0U, "\xEF\xBB\xBF");
    } else if (matching_bom) {
        report.byte_order_mark_removed = true;
    }

    const auto line_endings = count_line_endings(*utf8);
    report.crlf_count = line_endings.crlf;
    report.lf_count = line_endings.lf;
    report.cr_count = line_endings.cr;
    report.line_count = line_endings.lines;
    report.mixed_line_endings = line_endings.mixed;
    if (line_endings.mixed) {
        add_finding(report, EncodingFinding{EncodingFindingKind::mixed_line_endings, "warning", std::nullopt,
                                            "The decoded text uses more than one line-ending style."});
    }
    if (line_endings.crlf != 0U || line_endings.lf != 0U || line_endings.cr != 0U) {
        std::string dominant = "CRLF";
        std::size_t largest = line_endings.crlf;
        if (line_endings.lf > largest) {
            dominant = "LF";
            largest = line_endings.lf;
        }
        if (line_endings.cr > largest) {
            dominant = "CR";
        }
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::line_ending_style, "information", std::nullopt,
                                    "Line-ending counts are CRLF=" + std::to_string(line_endings.crlf) +
                                        ", LF=" + std::to_string(line_endings.lf) +
                                        ", CR=" + std::to_string(line_endings.cr) +
                                        "; the dominant style is " + dominant + "."});
    }

    report.likely_mojibake = mojibake_score(*utf8) != 0U;
    if (report.likely_mojibake) {
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::possible_mojibake, "warning", std::nullopt,
                                    "The text contains byte patterns commonly produced by decoding UTF-8 "
                                    "with a Western legacy encoding. Review a repair candidate before use."});
        if (options.offer_mojibake_repair) {
            report.mojibake_repair_preview = repair_mojibake(*utf8);
        }
    }

    auto preview = apply_line_endings(*utf8, options.target_line_endings);
    if (matching_bom && options.preserve_byte_order_mark &&
        options.target_line_endings != LineEndingStyle::preserve && !preview.starts_with("\xEF\xBB\xBF")) {
        preview.insert(0U, "\xEF\xBB\xBF");
    }
    report.utf8_preview = std::move(preview);

    if (confidence < options.minimum_detection_confidence &&
        report.detection_method == "ICU charset detection") {
        add_finding(report,
                    EncodingFinding{EncodingFindingKind::low_confidence_detection, "warning", std::nullopt,
                                    "The conversion preview is based on a lower-confidence encoding "
                                    "detection. Confirm the source encoding before using it."});
    }
    if (report.findings_truncated) {
        report.findings.back() =
            EncodingFinding{EncodingFindingKind::findings_truncated, "warning", std::nullopt,
                            "Additional findings were omitted after reaching the report limit."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Encoding diagnosis was cancelled."};
    }
    return report;
}

std::string_view to_string(TextEncoding encoding) noexcept {
    switch (encoding) {
    case TextEncoding::automatic:
        return "auto";
    case TextEncoding::utf8:
        return "utf-8";
    case TextEncoding::utf16_le:
        return "utf-16le";
    case TextEncoding::utf16_be:
        return "utf-16be";
    case TextEncoding::utf32_le:
        return "utf-32le";
    case TextEncoding::utf32_be:
        return "utf-32be";
    case TextEncoding::windows_1252:
        return "windows-1252";
    case TextEncoding::iso_8859_1:
        return "iso-8859-1";
    case TextEncoding::shift_jis:
        return "shift-jis";
    case TextEncoding::gb18030:
        return "gb18030";
    case TextEncoding::big5:
        return "big5";
    case TextEncoding::windows_1250:
        return "windows-1250";
    case TextEncoding::windows_1251:
        return "windows-1251";
    case TextEncoding::iso_8859_2:
        return "iso-8859-2";
    }
    return "unknown";
}

std::string_view to_string(LineEndingStyle style) noexcept {
    switch (style) {
    case LineEndingStyle::preserve:
        return "preserve";
    case LineEndingStyle::lf:
        return "lf";
    case LineEndingStyle::crlf:
        return "crlf";
    case LineEndingStyle::cr:
        return "cr";
    }
    return "unknown";
}

std::string_view to_string(EncodingFindingKind kind) noexcept {
    switch (kind) {
    case EncodingFindingKind::byte_order_mark:
        return "byte_order_mark";
    case EncodingFindingKind::unsupported_encoding:
        return "unsupported_encoding";
    case EncodingFindingKind::encoding_detected:
        return "encoding_detected";
    case EncodingFindingKind::invalid_byte_sequence:
        return "invalid_byte_sequence";
    case EncodingFindingKind::mixed_line_endings:
        return "mixed_line_endings";
    case EncodingFindingKind::line_ending_style:
        return "line_ending_style";
    case EncodingFindingKind::possible_mojibake:
        return "possible_mojibake";
    case EncodingFindingKind::replacement_character:
        return "replacement_character";
    case EncodingFindingKind::low_confidence_detection:
        return "low_confidence_detection";
    case EncodingFindingKind::findings_truncated:
        return "findings_truncated";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
