// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/unicode_detective.h"

#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/uspoof.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumRetainedFindings = 10'000;

using SpoofChecker = std::unique_ptr<USpoofChecker, decltype(&uspoof_close)>;

[[nodiscard]] std::string unicode_name(UChar32 code_point) {
    std::array<char, 128> buffer{};
    UErrorCode status = U_ZERO_ERROR;
    auto length = u_charName(code_point, U_UNICODE_CHAR_NAME, buffer.data(),
                             static_cast<int32_t>(buffer.size()), &status);
    if (U_FAILURE(status) || length == 0) {
        status = U_ZERO_ERROR;
        length = u_charName(code_point, U_EXTENDED_CHAR_NAME, buffer.data(),
                            static_cast<int32_t>(buffer.size()), &status);
    }
    if (U_FAILURE(status) || length <= 0) {
        return "Unnamed Unicode code point";
    }
    return std::string(buffer.data(), static_cast<std::size_t>(length));
}

[[nodiscard]] std::string category_name(UChar32 code_point) {
    const auto* name =
        u_getPropertyValueName(UCHAR_GENERAL_CATEGORY, u_charType(code_point), U_LONG_PROPERTY_NAME);
    return name == nullptr ? "Unknown category" : name;
}

struct NormalizationState {
    bool is_nfc_normalized;
    bool is_nfkc_normalized;
};

[[nodiscard]] OperationResult<NormalizationState> check_normalization(std::string_view text) {
    UErrorCode status = U_ZERO_ERROR;
    int32_t required_length = 0;
    u_strFromUTF8(nullptr, 0, &required_length, text.data(), static_cast<int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not convert validated UTF-8 text to Unicode."};
    }

    std::vector<UChar> utf16(static_cast<std::size_t>(required_length) + 1U);
    status = U_ZERO_ERROR;
    int32_t actual_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<int32_t>(utf16.size()), &actual_length, text.data(),
                  static_cast<int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not convert validated UTF-8 text to Unicode."};
    }

    status = U_ZERO_ERROR;
    const auto* nfc_normalizer = unorm2_getNFCInstance(&status);
    const auto* nfkc_normalizer = unorm2_getNFKCInstance(&status);
    if (U_FAILURE(status) || nfc_normalizer == nullptr || nfkc_normalizer == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize Unicode normalization."};
    }

    const auto nfc_normalized = unorm2_isNormalized(nfc_normalizer, utf16.data(), actual_length, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not check Unicode normalization."};
    }
    status = U_ZERO_ERROR;
    const auto nfkc_normalized = unorm2_isNormalized(nfkc_normalizer, utf16.data(), actual_length, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not check Unicode normalization."};
    }
    return NormalizationState{nfc_normalized != 0, nfkc_normalized != 0};
}

[[nodiscard]] OperationResult<std::string> confusable_skeleton(const USpoofChecker* checker,
                                                               std::string_view character) {
    std::array<char, 32> buffer{};
    UErrorCode status = U_ZERO_ERROR;
    auto length = uspoof_getSkeletonUTF8(checker, 0, character.data(), static_cast<int32_t>(character.size()),
                                         buffer.data(), static_cast<int32_t>(buffer.size()), &status);
    if (status == U_BUFFER_OVERFLOW_ERROR) {
        std::string expanded(static_cast<std::size_t>(length), '\0');
        status = U_ZERO_ERROR;
        length = uspoof_getSkeletonUTF8(checker, 0, character.data(), static_cast<int32_t>(character.size()),
                                        expanded.data(), static_cast<int32_t>(expanded.size()), &status);
        if (U_FAILURE(status) || length < 0) {
            return OperationError{OperationErrorCode::internal_error,
                                  "ICU could not inspect confusable characters."};
        }
        expanded.resize(static_cast<std::size_t>(length));
        return expanded;
    }
    if (U_FAILURE(status) || length < 0) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not inspect confusable characters."};
    }
    return std::string(buffer.data(), static_cast<std::size_t>(length));
}

[[nodiscard]] OperationResult<std::string> normalize_nfd_utf8(const UNormalizer2* normalizer,
                                                              std::string_view text) {
    UErrorCode status = U_ZERO_ERROR;
    int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, text.data(), static_cast<int32_t>(text.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not convert a Unicode character for confusable checks."};
    }

    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    status = U_ZERO_ERROR;
    int32_t actual_utf16_length = 0;
    u_strFromUTF8(utf16.data(), static_cast<int32_t>(utf16.size()), &actual_utf16_length, text.data(),
                  static_cast<int32_t>(text.size()), &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not convert a Unicode character for confusable checks."};
    }

    status = U_ZERO_ERROR;
    const auto normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not normalize a character for confusable checks."};
    }
    std::vector<UChar> normalized(static_cast<std::size_t>(normalized_length) + 1U);
    status = U_ZERO_ERROR;
    const auto actual_normalized_length =
        unorm2_normalize(normalizer, utf16.data(), actual_utf16_length, normalized.data(),
                         static_cast<int32_t>(normalized.size()), &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not normalize a character for confusable checks."};
    }

    status = U_ZERO_ERROR;
    int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, normalized.data(), actual_normalized_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not encode a normalized character for confusable checks."};
    }
    std::string result(static_cast<std::size_t>(utf8_length) + 1U, '\0');
    status = U_ZERO_ERROR;
    int32_t actual_utf8_length = 0;
    u_strToUTF8(result.data(), static_cast<int32_t>(result.size()), &actual_utf8_length, normalized.data(),
                actual_normalized_length, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not encode a normalized character for confusable checks."};
    }
    result.resize(static_cast<std::size_t>(actual_utf8_length));
    return result;
}

[[nodiscard]] bool is_common_whitespace(UChar32 code_point) noexcept {
    return code_point == 0x09 || code_point == 0x0A || code_point == 0x0B || code_point == 0x0C ||
           code_point == 0x0D || code_point == 0x20;
}

[[nodiscard]] bool is_nonbreaking_space(UChar32 code_point) noexcept {
    return code_point == 0x00A0 || code_point == 0x2007 || code_point == 0x202F;
}

[[nodiscard]] OperationResult<std::string> read_bounded_text(std::istream& input) {
    std::string text;
    std::array<char, 8192> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kUnicodeDetectiveMaximumInputBytes - text.size()) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Unicode Detective accepts up to 1 MiB of UTF-8 text per operation."};
        }
        text.append(buffer.data(), count);
    }
    if (input.bad()) {
        return OperationError{OperationErrorCode::io_error, "Could not read the complete UTF-8 text input."};
    }
    return text;
}

void retain_finding(UnicodeReport& report, UnicodeFindingKind kind, std::size_t byte_offset,
                    std::size_t byte_length, std::size_t character_index, UChar32 code_point,
                    std::string_view explanation) {
    ++report.finding_count;
    if (report.findings.size() >= kMaximumRetainedFindings) {
        report.findings_truncated = true;
        return;
    }

    report.findings.push_back(UnicodeFinding{kind, byte_offset, byte_length, character_index,
                                             static_cast<std::uint32_t>(code_point), unicode_name(code_point),
                                             category_name(code_point), std::string(explanation)});
}

} // namespace

OperationResult<std::string> read_unicode_input(const UnicodeInputRequest& request,
                                                std::istream& standard_input) {
    const auto source_count = static_cast<int>(request.argument.has_value()) +
                              static_cast<int>(request.file.has_value()) +
                              static_cast<int>(request.read_stdin);
    if (source_count != 1) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Provide exactly one input source: a text argument, --file, or --stdin."};
    }
    if (request.argument.has_value()) {
        if (request.argument->size() > kUnicodeDetectiveMaximumInputBytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Unicode Detective accepts up to 1 MiB of UTF-8 text per operation."};
        }
        return *request.argument;
    }
    if (request.file.has_value()) {
        std::error_code filesystem_error;
        const auto file_status = std::filesystem::status(*request.file, filesystem_error);
        if (filesystem_error) {
            const auto code =
                filesystem_error == std::errc::no_such_file_or_directory ? OperationErrorCode::not_found
                : filesystem_error == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                                   : OperationErrorCode::io_error;
            return OperationError{code,
                                  "Could not inspect the UTF-8 text file: " + filesystem_error.message()};
        }
        if (!std::filesystem::exists(file_status)) {
            return OperationError{OperationErrorCode::not_found, "The UTF-8 text file does not exist."};
        }
        if (!std::filesystem::is_regular_file(file_status)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The UTF-8 text input path is not a regular file."};
        }
        std::ifstream input(*request.file, std::ios::binary);
        if (!input) {
            return OperationError{OperationErrorCode::io_error, "Could not open the UTF-8 text file."};
        }
        return read_bounded_text(input);
    }
    return read_bounded_text(standard_input);
}

OperationResult<UnicodeReport> inspect_unicode_text(std::string_view text) {
    if (text.size() > kUnicodeDetectiveMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Unicode Detective accepts up to 1 MiB of UTF-8 text per operation."};
    }

    UnicodeReport report{text.size(), 0, false, false, 0, false, {}};
    report.findings.reserve(std::min(text.size(), kMaximumRetainedFindings));

    UErrorCode status = U_ZERO_ERROR;
    SpoofChecker checker(uspoof_open(&status), &uspoof_close);
    if (U_FAILURE(status) || checker == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize Unicode confusable checks."};
    }
    status = U_ZERO_ERROR;
    uspoof_setChecks(checker.get(), USPOOF_CONFUSABLE, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not configure Unicode confusable checks."};
    }
    status = U_ZERO_ERROR;
    const auto* nfd_normalizer = unorm2_getNFDInstance(&status);
    if (U_FAILURE(status) || nfd_normalizer == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize Unicode decomposition for confusable checks."};
    }

    const auto text_length = static_cast<int32_t>(text.size());
    const auto* utf8_bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    int32_t offset = 0;
    while (offset < text_length) {
        const auto byte_offset = offset;
        UChar32 code_point = 0;
        U8_NEXT(utf8_bytes, offset, text_length, code_point);
        if (code_point < 0) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Input is not valid UTF-8 at byte offset " + std::to_string(byte_offset) +
                                      "."};
        }

        const auto character_index = report.character_count++;
        const auto byte_length = static_cast<std::size_t>(offset - byte_offset);
        const auto character = text.substr(static_cast<std::size_t>(byte_offset), byte_length);

        if (code_point == 0x200B || code_point == 0x200C || code_point == 0x200D) {
            retain_finding(report, UnicodeFindingKind::zero_width_character,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "This zero-width character can change text comparison or rendering.");
        }
        if (is_nonbreaking_space(code_point)) {
            retain_finding(report, UnicodeFindingKind::nonbreaking_space,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "This nonbreaking space does not behave like an ordinary U+0020 space.");
        }
        if (u_hasBinaryProperty(code_point, UCHAR_BIDI_CONTROL)) {
            retain_finding(report, UnicodeFindingKind::bidirectional_control,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "This bidirectional control can affect the displayed order of nearby text.");
        }
        if (u_isUWhiteSpace(code_point) && !is_common_whitespace(code_point) &&
            !is_nonbreaking_space(code_point)) {
            retain_finding(report, UnicodeFindingKind::unusual_whitespace,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "This Unicode whitespace character differs from common ASCII whitespace.");
        }

        const auto category = u_charType(code_point);
        if (category == U_CONTROL_CHAR && !is_common_whitespace(code_point)) {
            retain_finding(report, UnicodeFindingKind::control_character,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "This control character is not a common line or spacing character.");
        }
        if (u_hasBinaryProperty(code_point, UCHAR_DEFAULT_IGNORABLE_CODE_POINT) && code_point != 0x200B &&
            code_point != 0x200C && code_point != 0x200D) {
            retain_finding(report, UnicodeFindingKind::default_ignorable_character,
                           static_cast<std::size_t>(byte_offset), byte_length, character_index, code_point,
                           "Unicode marks this character as default ignorable; some renderers may omit it.");
        }

        if (code_point > 0x7F && u_isalnum(code_point)) {
            auto skeleton_result = confusable_skeleton(checker.get(), character);
            if (const auto* error = std::get_if<OperationError>(&skeleton_result)) {
                return *error;
            }
            auto normalized_result = normalize_nfd_utf8(nfd_normalizer, character);
            if (const auto* error = std::get_if<OperationError>(&normalized_result)) {
                return *error;
            }
            const auto& skeleton = std::get<std::string>(skeleton_result);
            const auto& normalized_character = std::get<std::string>(normalized_result);
            if (!skeleton.empty() && skeleton != normalized_character) {
                retain_finding(
                    report, UnicodeFindingKind::confusable_candidate, static_cast<std::size_t>(byte_offset),
                    byte_length, character_index, code_point,
                    "The UTS #39 skeleton differs from this character; review it as a possible lookalike.");
            }
        }
    }

    const auto normalized_result = check_normalization(text);
    if (const auto* error = std::get_if<OperationError>(&normalized_result)) {
        return *error;
    }
    const auto normalization = std::get<NormalizationState>(normalized_result);
    report.is_nfc_normalized = normalization.is_nfc_normalized;
    report.is_nfkc_normalized = normalization.is_nfkc_normalized;
    return report;
}

std::string to_string(UnicodeFindingKind kind) {
    switch (kind) {
    case UnicodeFindingKind::zero_width_character:
        return "zero_width_character";
    case UnicodeFindingKind::nonbreaking_space:
        return "nonbreaking_space";
    case UnicodeFindingKind::confusable_candidate:
        return "confusable_candidate";
    case UnicodeFindingKind::bidirectional_control:
        return "bidirectional_control";
    case UnicodeFindingKind::unusual_whitespace:
        return "unusual_whitespace";
    case UnicodeFindingKind::control_character:
        return "control_character";
    case UnicodeFindingKind::default_ignorable_character:
        return "default_ignorable_character";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
