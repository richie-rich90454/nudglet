// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/vcf_contact_repair.h"

#include <unicode/ucnv.h>
#include <unicode/ucnv_err.h>
#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] char ascii_upper(char value) noexcept {
    return value >= 'a' && value <= 'z' ? static_cast<char>(value - ('a' - 'A')) : value;
}

[[nodiscard]] std::string upper_ascii(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(), ascii_upper);
    return result;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n')) {
        text.remove_prefix(1U);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                             text.back() == '\n')) {
        text.remove_suffix(1U);
    }
    return text;
}

[[nodiscard]] bool checked_add(std::size_t left, std::size_t right, std::size_t& output) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        return false;
    }
    output = left + right;
    return true;
}

[[nodiscard]] std::string icu_to_utf8(std::string_view input, std::string_view encoding) {
    const std::string encoding_name(encoding);
    UErrorCode status = U_ZERO_ERROR;
    UConverter* converter = ucnv_open(encoding_name.c_str(), &status);
    if (U_FAILURE(status) || converter == nullptr) {
        if (converter != nullptr) {
            ucnv_close(converter);
        }
        return {};
    }
    UConverterToUCallback old_callback{};
    const void* old_context{};
    ucnv_setToUCallBack(converter, UCNV_TO_U_CALLBACK_STOP, nullptr, &old_callback, &old_context, &status);
    if (U_FAILURE(status)) {
        ucnv_close(converter);
        return {};
    }
    status = U_ZERO_ERROR;
    const auto* bytes = reinterpret_cast<const char*>(input.data());
    const std::int32_t source_length = static_cast<std::int32_t>(input.size());
    std::int32_t utf16_length = ucnv_toUChars(converter, nullptr, 0, bytes, source_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        ucnv_close(converter);
        return {};
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    utf16_length = ucnv_toUChars(converter, utf16.data(), static_cast<std::int32_t>(utf16.size()), bytes,
                                 source_length, &status);
    ucnv_close(converter);
    if (U_FAILURE(status)) {
        return {};
    }
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, utf16.data(), utf16_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return {};
    }
    status = U_ZERO_ERROR;
    std::string output(static_cast<std::size_t>(utf8_length), '\0');
    u_strToUTF8(output.data(), utf8_length, nullptr, utf16.data(), utf16_length, &status);
    if (U_FAILURE(status)) {
        return {};
    }
    return output;
}

[[nodiscard]] std::optional<std::string> normalize_nfc(std::string_view input) {
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, input.data(), static_cast<std::int32_t>(input.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), &utf16_length, input.data(),
                  static_cast<std::int32_t>(input.size()), &status);
    if (U_FAILURE(status)) {
        return std::nullopt;
    }
    const UNormalizer2* normalizer = unorm2_getNFCInstance(&status);
    if (U_FAILURE(status) || normalizer == nullptr) {
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::int32_t normalized_length = unorm2_normalize(normalizer, utf16.data(), utf16_length, nullptr, 0, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> normalized(static_cast<std::size_t>(normalized_length) + 1U);
    normalized_length = unorm2_normalize(normalizer, utf16.data(), utf16_length, normalized.data(),
                                         static_cast<std::int32_t>(normalized.size()), &status);
    if (U_FAILURE(status)) {
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, normalized.data(), normalized_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    u_strToUTF8(result.data(), utf8_length, nullptr, normalized.data(), normalized_length, &status);
    return U_FAILURE(status) ? std::nullopt : std::optional<std::string>{std::move(result)};
}

[[nodiscard]] std::optional<std::string> unicode_lowercase(std::string_view input) {
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t source_length = 0;
    u_strFromUTF8(nullptr, 0, &source_length, input.data(), static_cast<std::int32_t>(input.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::vector<UChar> source(static_cast<std::size_t>(source_length) + 1U);
    u_strFromUTF8(source.data(), static_cast<std::int32_t>(source.size()), &source_length, input.data(),
                  static_cast<std::int32_t>(input.size()), &status);
    if (U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::int32_t folded_length = u_strToLower(nullptr, 0, source.data(), source_length, "root", &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::vector<UChar> folded(static_cast<std::size_t>(folded_length) + 1U);
    folded_length = u_strToLower(folded.data(), static_cast<std::int32_t>(folded.size()), source.data(), source_length,
                                 "root", &status);
    if (U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, folded.data(), folded_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    u_strToUTF8(result.data(), utf8_length, nullptr, folded.data(), folded_length, &status);
    return U_FAILURE(status) ? std::nullopt : std::optional<std::string>{std::move(result)};
}

[[nodiscard]] std::optional<std::string> decode_source(std::string_view input, std::string& encoding,
                                                       bool& converted) {
    if (input.size() >= 3U && static_cast<unsigned char>(input[0]) == 0xefU &&
        static_cast<unsigned char>(input[1]) == 0xbbU && static_cast<unsigned char>(input[2]) == 0xbfU) {
        encoding = "UTF-8 BOM";
        input.remove_prefix(3U);
        return std::string(input);
    } else if (input.size() >= 2U && static_cast<unsigned char>(input[0]) == 0xffU &&
               static_cast<unsigned char>(input[1]) == 0xfeU) {
        encoding = "UTF-16LE BOM";
        converted = true;
        auto result = icu_to_utf8(input.substr(2U), "UTF-16LE");
        return result.empty() && input.size() > 2U ? std::nullopt : std::optional<std::string>{std::move(result)};
    } else if (input.size() >= 2U && static_cast<unsigned char>(input[0]) == 0xfeU &&
               static_cast<unsigned char>(input[1]) == 0xffU) {
        encoding = "UTF-16BE BOM";
        converted = true;
        auto result = icu_to_utf8(input.substr(2U), "UTF-16BE");
        return result.empty() && input.size() > 2U ? std::nullopt : std::optional<std::string>{std::move(result)};
    } else {
        // Keep the original bytes intact so vCard 2.1 CHARSET parameters can be honored per
        // property instead of rejecting valid legacy-encoded values at file scope.
        encoding = "UTF-8 / per-property charset";
        return std::string(input);
    }
}

[[nodiscard]] std::optional<std::string> convert_declared_charset(std::string_view text, std::string_view charset) {
    std::string normalized;
    for (const unsigned char c : charset) {
        if (std::isalnum(c) != 0) {
            normalized.push_back(static_cast<char>(std::toupper(c)));
        }
    }
    if (normalized.empty() || normalized == "UTF8") {
        const auto converted = icu_to_utf8(text, "UTF-8");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    if (normalized == "ISO88591" || normalized == "LATIN1") {
        const auto converted = icu_to_utf8(text, "ISO-8859-1");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    if (normalized == "WINDOWS1252" || normalized == "CP1252") {
        const auto converted = icu_to_utf8(text, "windows-1252");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    if (normalized == "SHIFTJIS" || normalized == "SJIS") {
        const auto converted = icu_to_utf8(text, "Shift_JIS");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    if (normalized == "GB18030") {
        const auto converted = icu_to_utf8(text, "GB18030");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    if (normalized == "BIG5") {
        const auto converted = icu_to_utf8(text, "Big5");
        return converted.empty() && !text.empty() ? std::nullopt : std::optional<std::string>{converted};
    }
    return std::nullopt;
}

[[nodiscard]] bool is_hex(char value) noexcept {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') || (value >= 'A' && value <= 'F');
}

[[nodiscard]] unsigned int hex_value(char value) noexcept {
    if (value >= '0' && value <= '9') return static_cast<unsigned int>(value - '0');
    if (value >= 'a' && value <= 'f') return static_cast<unsigned int>(value - 'a' + 10);
    return static_cast<unsigned int>(value - 'A' + 10);
}

[[nodiscard]] std::optional<std::string> decode_quoted_printable(std::string_view input) {
    std::string result;
    result.reserve(input.size());
    for (std::size_t i = 0U; i < input.size(); ++i) {
        if (input[i] != '=') {
            result.push_back(input[i]);
            continue;
        }
        if (i + 2U >= input.size() || !is_hex(input[i + 1U]) || !is_hex(input[i + 2U])) {
            return std::nullopt;
        }
        result.push_back(static_cast<char>((hex_value(input[i + 1U]) << 4U) | hex_value(input[i + 2U])));
        i += 2U;
    }
    return result;
}

struct RawLine {
    std::string text;
    std::size_t line_number{};
};

[[nodiscard]] bool contains_qp_marker(std::string_view line) {
    const std::string upper = upper_ascii(line);
    return upper.find("ENCODING=QUOTED-PRINTABLE") != std::string::npos || upper.find("ENCODING=QP") != std::string::npos;
}

[[nodiscard]] std::vector<RawLine> unfold_lines(std::string_view input, std::size_t maximum_line_bytes,
                                                std::size_t maximum_lines, bool& folded, bool& overlong) {
    std::vector<RawLine> lines;
    std::size_t cursor = 0U;
    std::size_t line_number = 1U;
    while (cursor < input.size()) {
        if (line_number > maximum_lines) {
            overlong = true;
            return {};
        }
        const std::size_t start = cursor;
        while (cursor < input.size() && input[cursor] != '\r' && input[cursor] != '\n') {
            ++cursor;
        }
        const std::string_view physical = input.substr(start, cursor - start);
        if (physical.size() > maximum_line_bytes) {
            overlong = true;
            return {};
        }
        if (cursor < input.size() && input[cursor] == '\r') {
            ++cursor;
            if (cursor < input.size() && input[cursor] == '\n') ++cursor;
        } else if (cursor < input.size()) {
            ++cursor;
        }
        if (!lines.empty() && !lines.back().text.empty() && lines.back().text.back() == '=' &&
            contains_qp_marker(lines.back().text)) {
            lines.back().text.pop_back();
            const std::string_view continuation = !physical.empty() && (physical.front() == ' ' || physical.front() == '\t')
                                                      ? physical.substr(1U) : physical;
            lines.back().text.append(continuation);
            if (lines.back().text.size() > maximum_line_bytes) {
                overlong = true;
                return {};
            }
        } else if (!physical.empty() && (physical.front() == ' ' || physical.front() == '\t')) {
            folded = true;
            if (!lines.empty()) {
                lines.back().text.append(physical.substr(1U));
                if (lines.back().text.size() > maximum_line_bytes) {
                    overlong = true;
                    return {};
                }
            } else {
                lines.push_back(RawLine{std::string(physical.substr(1U)), line_number});
            }
        } else {
            lines.push_back(RawLine{std::string(physical), line_number});
        }
        ++line_number;
    }
    return lines;
}

[[nodiscard]] std::optional<std::size_t> property_colon(std::string_view line) {
    bool quoted = false;
    bool escaped = false;
    for (std::size_t i = 0U; i < line.size(); ++i) {
        const char c = line[i];
        if (escaped) {
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (c == ':' && !quoted) {
            return i;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::vector<std::string_view> split_unquoted(std::string_view text, char delimiter) {
    std::vector<std::string_view> result;
    bool quoted = false;
    bool escaped = false;
    std::size_t start = 0U;
    for (std::size_t i = 0U; i < text.size(); ++i) {
        const char c = text[i];
        if (escaped) {
            escaped = false;
        } else if (c == '\\') {
            escaped = true;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (c == delimiter && !quoted) {
            result.push_back(text.substr(start, i - start));
            start = i + 1U;
        }
    }
    result.push_back(text.substr(start));
    return result;
}

[[nodiscard]] bool ascii_token(std::string_view text) noexcept {
    if (text.empty()) return false;
    for (const unsigned char c : text) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_base64_text(std::string_view value) noexcept {
    std::size_t padding = 0U;
    bool saw_padding = false;
    for (const unsigned char c : value) {
        const bool alphabet = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                              (c >= '0' && c <= '9') || c == '+' || c == '/';
        if (alphabet) {
            if (saw_padding) return false;
            continue;
        }
        if (c == '=') {
            saw_padding = true;
            ++padding;
            if (padding > 2U) return false;
            continue;
        }
        return false;
    }
    if (padding != 0U && value.size() % 4U != 0U) return false;
    return value.size() % 4U != 1U;
}

[[nodiscard]] bool has_unsupported_controls(std::string_view value) noexcept {
    for (std::size_t i = 0U; i < value.size();) {
        const auto lead = static_cast<unsigned char>(value[i]);
        std::uint32_t codepoint = lead;
        std::size_t width = 1U;
        if ((lead & 0xe0U) == 0xc0U) {
            codepoint = lead & 0x1fU;
            width = 2U;
        } else if ((lead & 0xf0U) == 0xe0U) {
            codepoint = lead & 0x0fU;
            width = 3U;
        } else if ((lead & 0xf8U) == 0xf0U) {
            codepoint = lead & 0x07U;
            width = 4U;
        }
        for (std::size_t part = 1U; part < width && i + part < value.size(); ++part) {
            codepoint = (codepoint << 6U) | (static_cast<unsigned char>(value[i + part]) & 0x3fU);
        }
        if ((codepoint < 0x20U && codepoint != '\t' && codepoint != '\r' && codepoint != '\n') ||
            (codepoint >= 0x7fU && codepoint <= 0x9fU)) return true;
        i += width;
    }
    return false;
}

[[nodiscard]] std::string unquote(std::string_view value) {
    value = trim_ascii(value);
    if (value.size() >= 2U && value.front() == '"' && value.back() == '"') {
        value.remove_prefix(1U);
        value.remove_suffix(1U);
    }
    return std::string(value);
}

struct ParsedLine {
    VcfContactProperty property;
};

[[nodiscard]] std::optional<ParsedLine> parse_property(std::string_view line, std::string& error_kind) {
    const auto colon = property_colon(line);
    if (!colon.has_value()) {
        error_kind = "missing_colon";
        return std::nullopt;
    }
    const auto parts = split_unquoted(line.substr(0U, *colon), ';');
    if (parts.empty()) {
        error_kind = "missing_name";
        return std::nullopt;
    }
    std::string_view raw_name = parts.front();
    const std::size_t group_separator = raw_name.rfind('.');
    std::string group;
    if (group_separator != std::string_view::npos) {
        const std::string_view raw_group = raw_name.substr(0U, group_separator);
        if (!ascii_token(raw_group)) {
            error_kind = "invalid_group";
            return std::nullopt;
        }
        group = std::string(raw_group);
        std::transform(group.begin(), group.end(), group.begin(), ascii_upper);
        raw_name.remove_prefix(group_separator + 1U);
    }
    if (!ascii_token(raw_name)) {
        error_kind = "invalid_name";
        return std::nullopt;
    }
    ParsedLine result;
    result.property.group = std::move(group);
    result.property.name = upper_ascii(raw_name);
    for (std::size_t i = 1U; i < parts.size(); ++i) {
        const std::string_view parameter = parts[i];
        const std::size_t equals = parameter.find('=');
        if (equals == std::string_view::npos) {
            const std::string value = upper_ascii(trim_ascii(parameter));
            if (!normalize_nfc(value).has_value() || has_unsupported_controls(value)) {
                error_kind = "invalid_parameter_value";
                return std::nullopt;
            }
            result.property.parameters.emplace_back("TYPE", value);
            continue;
        }
        const std::string_view key = trim_ascii(parameter.substr(0U, equals));
        if (!ascii_token(key)) {
            error_kind = "invalid_parameter";
            return std::nullopt;
        }
        std::string value = unquote(parameter.substr(equals + 1U));
        if (!normalize_nfc(value).has_value() || has_unsupported_controls(value)) {
            error_kind = "invalid_parameter_utf8";
            return std::nullopt;
        }
        result.property.parameters.emplace_back(upper_ascii(key), std::move(value));
    }
    result.property.value.assign(line.substr(*colon + 1U));
    return result;
}

[[nodiscard]] std::string parameter_value(const VcfContactProperty& property, std::string_view name) {
    const std::string wanted = upper_ascii(name);
    for (const auto& parameter : property.parameters) {
        if (parameter.first == wanted) return parameter.second;
    }
    return {};
}

void remove_parameter(VcfContactProperty& property, std::string_view name) {
    const std::string wanted = upper_ascii(name);
    property.parameters.erase(std::remove_if(property.parameters.begin(), property.parameters.end(),
                                             [&](const auto& item) { return item.first == wanted; }),
                             property.parameters.end());
}

[[nodiscard]] std::optional<std::string> decode_property_value(VcfContactProperty& property) {
    bool saw_encoding = false;
    bool saw_charset = false;
    for (const auto& parameter : property.parameters) {
        if (parameter.first == "ENCODING") {
            if (saw_encoding) return std::nullopt;
            saw_encoding = true;
        } else if (parameter.first == "CHARSET") {
            if (saw_charset) return std::nullopt;
            saw_charset = true;
        }
    }
    const std::string encoding = upper_ascii(parameter_value(property, "ENCODING"));
    const std::string charset = parameter_value(property, "CHARSET");
    if (encoding == "B" || encoding == "BASE64") {
        property.value_is_binary = true;
        return property.value;
    }
    if (!encoding.empty() && encoding != "QUOTED-PRINTABLE" && encoding != "QP" &&
        encoding != "8BIT" && encoding != "7BIT") {
        return std::nullopt;
    }
    std::string decoded = property.value;
    if (encoding == "QUOTED-PRINTABLE" || encoding == "QP") {
        const auto qp = decode_quoted_printable(decoded);
        if (!qp.has_value()) return std::nullopt;
        decoded = *qp;
    }
    if (encoding == "7BIT" && std::any_of(decoded.begin(), decoded.end(), [](unsigned char c) { return c >= 0x80U; })) {
        return std::nullopt;
    }
    auto converted = convert_declared_charset(decoded, charset);
    if (!converted.has_value()) return std::nullopt;
    property.value = std::move(*converted);
    if (!charset.empty() || !encoding.empty()) {
        remove_parameter(property, "CHARSET");
        if (encoding == "QUOTED-PRINTABLE" || encoding == "QP" || encoding == "8BIT" || encoding == "7BIT")
            remove_parameter(property, "ENCODING");
    }
    return property.value;
}

[[nodiscard]] std::string normalized_email(std::string_view value) {
    value = trim_ascii(value);
    const std::size_t at = value.rfind('@');
    if (at == std::string_view::npos || at == 0U || at + 1U >= value.size() ||
        value.find('@') != at || value.find_first_of(" \t\r\n") != std::string_view::npos) {
        return {};
    }
    std::string local(value.substr(0U, at));
    std::string domain(value.substr(at + 1U));
    if (local.empty() || domain.empty()) return {};
    const auto nfc_local = normalize_nfc(local);
    const auto nfc_domain = normalize_nfc(domain);
    if (!nfc_local.has_value() || !nfc_domain.has_value()) return {};
    local = *nfc_local;
    const auto folded_domain = unicode_lowercase(*nfc_domain);
    if (!folded_domain.has_value()) return {};
    domain = *folded_domain;
    return local + "@" + domain;
}

[[nodiscard]] std::string normalized_phone(std::string_view value) {
    value = trim_ascii(value);
    if (value.empty()) return {};
    const std::string upper = upper_ascii(value);
    const std::size_t ext = upper.find("EXT");
    const std::size_t x_ext = upper.find('X');
    if (ext != std::string::npos || x_ext != std::string::npos) return {};
    std::string digits;
    for (const unsigned char c : value) {
        if (c >= '0' && c <= '9') digits.push_back(static_cast<char>(c));
        else if (c == '+' && digits.empty()) digits.push_back('+');
        else if (std::string_view(" ()-./\t").find(static_cast<char>(c)) == std::string_view::npos) return {};
    }
    const std::size_t digits_only = digits.starts_with('+') ? digits.size() - 1U : digits.size();
    if (digits_only < 7U || digits_only > 15U) return {};
    return digits;
}

[[nodiscard]] std::string normalized_property_value(const VcfContactProperty& property,
                                                    const VcfContactRepairOptions& options) {
    if (property.value_is_binary) return property.value;
    if (property.name == "EMAIL" && options.normalize_email_addresses) {
        const auto value = normalized_email(property.value);
        if (!value.empty()) return value;
    } else if (property.name == "TEL" && options.normalize_phone_numbers) {
        const auto value = normalized_phone(property.value);
        if (!value.empty()) return value;
    }
    return property.value;
}

[[nodiscard]] std::string quote_parameter(std::string_view value) {
    const bool needs_quotes = value.find_first_of(";: \t\"") != std::string_view::npos;
    if (!needs_quotes) return std::string(value);
    std::string result{"\""};
    for (const char c : value) {
        if (c == '\\' || c == '"') result.push_back('\\');
        result.push_back(c);
    }
    result.push_back('"');
    return result;
}

[[nodiscard]] bool append_folded_line(std::string& output, std::string_view line, std::size_t maximum_bytes) {
    std::size_t cursor = 0U;
    bool first = true;
    while (cursor < line.size() || (line.empty() && first)) {
        const std::size_t prefix = first ? 0U : 1U;
        const std::size_t capacity = 75U - prefix;
        std::size_t end = std::min(line.size(), cursor + capacity);
        while (end > cursor && end < line.size() &&
               (static_cast<unsigned char>(line[end]) & 0xc0U) == 0x80U) {
            --end;
        }
        if (end == cursor && cursor < line.size()) return false;
        std::size_t required = output.size();
        const std::size_t segment = prefix + (end - cursor);
        if (!checked_add(required, segment, required) || !checked_add(required, 2U, required) ||
            required > maximum_bytes) return false;
        if (!first) output.push_back(' ');
        output.append(line.substr(cursor, end - cursor));
        output.append("\r\n");
        cursor = end;
        first = false;
        if (line.empty()) break;
    }
    return true;
}

[[nodiscard]] std::string serialize_property(const VcfContactProperty& property,
                                             const VcfContactRepairOptions& options) {
    std::string line = property.group.empty() ? property.name : property.group + "." + property.name;
    for (const auto& parameter : property.parameters) {
        line.push_back(';');
        line += parameter.first;
        line.push_back('=');
        line += quote_parameter(parameter.second);
    }
    line.push_back(':');
    const std::string value = normalized_property_value(property, options);
    for (std::size_t i = 0U; i < value.size(); ++i) {
        const char c = value[i];
        if (c == '\r' || c == '\n') {
            line += "\\n";
            if (c == '\r' && i + 1U < value.size() && value[i + 1U] == '\n') ++i;
        } else {
            line.push_back(c);
        }
    }
    return line;
}

[[nodiscard]] std::string serialize_contact(const VcfContactReview& contact,
                                            const VcfContactRepairOptions& options,
                                            std::size_t maximum_bytes, bool& ok) {
    std::string result;
    ok = append_folded_line(result, "BEGIN:VCARD", maximum_bytes);
    const auto version = std::find_if(contact.properties.begin(), contact.properties.end(),
                                      [](const VcfContactProperty& property) { return property.name == "VERSION"; });
    if (ok && version != contact.properties.end()) {
        std::string version_line = "VERSION:" + version->value;
        ok = append_folded_line(result, version_line, maximum_bytes);
    } else if (ok) {
        ok = append_folded_line(result, "VERSION:4.0", maximum_bytes);
    }
    for (const auto& property : contact.properties) {
        if (!ok) break;
        if (property.name == "VERSION") continue;
        if (property.value_is_binary) {
            // Preserve an opaque 2.1 binary property literally in the explicit candidate.
            // It is not decoded, transcoded, or interpreted.
        }
        ok = append_folded_line(result, serialize_property(property, options), maximum_bytes);
    }
    if (ok) ok = append_folded_line(result, "END:VCARD", maximum_bytes);
    return result;
}

[[nodiscard]] std::vector<std::string> contact_identity_keys(const VcfContactReview& contact) {
    std::set<std::string> keys;
    if (!contact.structurally_valid) return {};
    if (!contact.uid.empty()) keys.insert("U:" + contact.uid);
    for (const auto& property : contact.properties) {
        if (property.value_is_binary) continue;
        if (property.name == "EMAIL") {
            const std::string value = normalized_email(property.value);
            if (!value.empty()) keys.insert("E:" + value);
        } else if (property.name == "TEL") {
            const std::string value = normalized_phone(property.value);
            if (!value.empty()) keys.insert("T:" + value);
        }
    }
    return {keys.begin(), keys.end()};
}

struct DisjointSet {
    explicit DisjointSet(std::size_t size) : parent(size), rank(size, 0U) {
        for (std::size_t i = 0U; i < size; ++i) parent[i] = i;
    }
    std::size_t find(std::size_t value) {
        if (parent[value] != value) parent[value] = find(parent[value]);
        return parent[value];
    }
    void join(std::size_t left, std::size_t right) {
        left = find(left);
        right = find(right);
        if (left == right) return;
        if (rank[left] < rank[right]) std::swap(left, right);
        parent[right] = left;
        if (rank[left] == rank[right]) ++rank[left];
    }
    std::vector<std::size_t> parent;
    std::vector<unsigned int> rank;
};

[[nodiscard]] std::string serialize_merged(const VcfContactReview& survivor,
                                           const std::vector<VcfContactProperty>& properties,
                                           const VcfContactRepairOptions& options,
                                           std::size_t maximum_bytes, bool& ok) {
    VcfContactReview candidate = survivor;
    candidate.properties = properties;
    return serialize_contact(candidate, options, maximum_bytes, ok);
}

void add_finding(VcfContactRepairReport& report, const VcfContactRepairOptions& options,
                 VcfFindingKind kind, VcfFindingSeverity severity, std::size_t contact_index,
                 std::size_t property_index, std::string property_name, std::string explanation) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_omitted;
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(VcfRepairFinding{kind, severity, contact_index, property_index,
                                               std::move(property_name), std::move(explanation)});
}

[[nodiscard]] bool ascii_equal(std::string_view left, std::string_view right) noexcept {
    return upper_ascii(left) == upper_ascii(right);
}

} // namespace

OperationResult<VcfContactRepairReport> repair_vcf_contacts(std::string_view input,
                                                             const VcfContactRepairOptions& options,
                                                             std::stop_token cancellation) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kVcfContactRepairHardMaximumInputBytes ||
        options.maximum_contacts == 0U || options.maximum_contacts > kVcfContactRepairHardMaximumContacts ||
        options.maximum_properties_per_contact == 0U ||
        options.maximum_properties_per_contact > kVcfContactRepairHardMaximumPropertiesPerContact ||
        options.maximum_physical_line_bytes == 0U ||
        options.maximum_physical_line_bytes > kVcfContactRepairHardMaximumPhysicalLineBytes ||
        options.maximum_lines == 0U || options.maximum_lines > kVcfContactRepairHardMaximumLines ||
        options.maximum_findings == 0U || options.maximum_findings > kVcfContactRepairHardMaximumFindings ||
        options.maximum_duplicate_comparisons == 0U ||
        options.maximum_duplicate_comparisons > kVcfContactRepairHardMaximumComparisons ||
        options.maximum_preview_bytes == 0U || options.maximum_preview_bytes > kVcfContactRepairHardMaximumPreviewBytes) {
        return failure(OperationErrorCode::invalid_input, "VCF repair limits are outside supported bounds.");
    }
    if (input.size() > options.maximum_input_bytes || input.size() > kVcfContactRepairHardMaximumInputBytes) {
        return failure(OperationErrorCode::invalid_input, "VCF input exceeds the configured byte limit.");
    }
    if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "VCF repair was cancelled.");
    VcfContactRepairReport report;
    report.input_bytes = input.size();
    auto decoded = decode_source(input, report.detected_encoding, report.input_was_converted);
    if (!decoded.has_value()) {
        add_finding(report, options, VcfFindingKind::invalid_utf8, VcfFindingSeverity::error, 0U, 0U, {},
                    "The source encoding is invalid or cannot be decoded without replacement.");
        report.preview_available = false;
        report.normalized_preview.clear();
        return report;
    }
    if (decoded->find('\0') != std::string::npos) {
        return failure(OperationErrorCode::invalid_input, "Decoded VCF input contains a NUL character.");
    }
    if (report.detected_encoding == "UTF-8 BOM" || report.input_was_converted) {
        add_finding(report, options, VcfFindingKind::encoding_detected, VcfFindingSeverity::information, 0U, 0U, {},
                    "The source encoding was recognized and converted into the UTF-8 review model.");
    }

    bool folded = false;
    bool overlong = false;
    auto lines = unfold_lines(*decoded, options.maximum_physical_line_bytes, options.maximum_lines, folded, overlong);
    if (overlong) {
        return failure(OperationErrorCode::invalid_input, "A physical vCard line exceeds the configured byte limit.");
    }
    if (folded) {
        add_finding(report, options, VcfFindingKind::folded_line, VcfFindingSeverity::information, 0U, 0U, {},
                    "Folded physical lines were unfolded according to the vCard continuation rule.");
    }

    std::optional<VcfContactReview> current;
    std::set<std::string> seen_properties;
    bool cards_omitted = false;
    for (const auto& raw_line : lines) {
        if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "VCF repair was cancelled.");
        const std::string_view trimmed = trim_ascii(raw_line.text);
        if (trimmed.empty()) continue;
        if (ascii_equal(trimmed, "BEGIN:VCARD")) {
            if (current.has_value()) {
                add_finding(report, options, VcfFindingKind::unmatched_card_boundary, VcfFindingSeverity::error,
                            current->index, 0U, {}, "A card began before the previous card was closed.");
                current->structurally_valid = false;
                if (report.contacts.size() < options.maximum_contacts) report.contacts.push_back(std::move(*current));
                current.reset();
            }
            if (report.contacts.size() >= options.maximum_contacts) {
                ++report.contacts_omitted;
                cards_omitted = true;
                continue;
            }
            current = VcfContactReview{};
            current->index = report.contacts.size() + 1U;
            seen_properties.clear();
            continue;
        }
        if (ascii_equal(trimmed, "END:VCARD")) {
            if (!current.has_value()) {
                add_finding(report, options, VcfFindingKind::unmatched_card_boundary, VcfFindingSeverity::error,
                            0U, 0U, {}, "An end-card marker has no matching beginning marker.");
                continue;
            }
            if (current->version.empty()) {
                current->version = "4.0";
                add_finding(report, options, VcfFindingKind::missing_version, VcfFindingSeverity::warning,
                            current->index, 0U, "VERSION", "The card has no VERSION property; a version 4.0 preview is offered.");
            }
            if (current->formatted_name.empty()) {
                add_finding(report, options, VcfFindingKind::missing_formatted_name, VcfFindingSeverity::warning,
                            current->index, 0U, "FN", "The card has no non-empty FN property; no name was inferred.");
            }
            if ((current->version == "2.1" || current->version == "3.0") &&
                std::none_of(current->properties.begin(), current->properties.end(),
                             [](const VcfContactProperty& property) {
                                 return property.name == "N" && !trim_ascii(property.value).empty();
                             })) {
                add_finding(report, options, VcfFindingKind::missing_structured_name, VcfFindingSeverity::warning,
                            current->index, 0U, "N",
                            "This card version normally includes a structured N name; no value was inferred.");
            }
            if (current->version != "2.1" && current->version != "3.0" && current->version != "4.0") {
                add_finding(report, options, VcfFindingKind::unsupported_version, VcfFindingSeverity::error,
                            current->index, 0U, "VERSION", "The card version is not one of the supported vCard versions.");
                current->structurally_valid = false;
            }
            report.contacts.push_back(std::move(*current));
            current.reset();
            continue;
        }
        if (!current.has_value()) {
            report.preview_available = false;
            add_finding(report, options, VcfFindingKind::malformed_line, VcfFindingSeverity::warning, 0U, 0U, {},
                        "A non-empty content line occurs outside a vCard record.");
            continue;
        }
        if (current->properties.size() >= options.maximum_properties_per_contact) {
            current->structurally_valid = false;
            add_finding(report, options, VcfFindingKind::input_truncated_by_limit, VcfFindingSeverity::error,
                        current->index, current->properties.size() + 1U, {},
                        "The card exceeded the configured property limit; remaining properties were skipped.");
            continue;
        }
        std::string parse_error;
        auto parsed = parse_property(raw_line.text, parse_error);
        if (!parsed.has_value()) {
            current->structurally_valid = false;
            add_finding(report, options, VcfFindingKind::malformed_line, VcfFindingSeverity::error, current->index,
                        current->properties.size() + 1U, {}, "A content line has invalid property syntax.");
            continue;
        }
        VcfContactProperty property = std::move(parsed->property);
        const std::size_t property_index = current->properties.size() + 1U;
        const bool duplicate_property = !seen_properties.insert(property.name).second;
        if (duplicate_property && property.name != "EMAIL" && property.name != "TEL" &&
            property.name != "ADR" && property.name != "URL" && property.name != "IMPP" && property.name != "PHOTO" &&
            property.name != "X-ABLABEL") {
            add_finding(report, options, VcfFindingKind::duplicate_property, VcfFindingSeverity::warning,
                        current->index, property_index, property.name,
                        "The card contains multiple instances of this property; source order is preserved.");
        }
        if (property.name == "VERSION" && duplicate_property) {
            current->structurally_valid = false;
        }
        const std::string encoding = upper_ascii(parameter_value(property, "ENCODING"));
        const bool binary = encoding == "B" || encoding == "BASE64";
        auto decoded_value = decode_property_value(property);
        if (!decoded_value.has_value()) {
            current->structurally_valid = false;
            const bool qp = encoding == "QUOTED-PRINTABLE" || encoding == "QP";
            const bool no_encoding = encoding.empty() && parameter_value(property, "CHARSET").empty();
            add_finding(report, options,
                        qp ? VcfFindingKind::invalid_quoted_printable
                           : (no_encoding ? VcfFindingKind::invalid_utf8 : VcfFindingKind::unsupported_encoding),
                        VcfFindingSeverity::error, current->index, property_index, property.name,
                        qp ? "Quoted-printable data is malformed or its declared charset is unsupported."
                           : (no_encoding ? "A property value is not valid UTF-8."
                                          : "A property encoding is invalid or unsupported and was not converted."));
            if (qp) {
                property.value_is_binary = true;
            } else {
                property.value.clear();
            }
        } else if (binary) {
            if (!valid_base64_text(property.value)) {
                current->structurally_valid = false;
                add_finding(report, options, VcfFindingKind::unsupported_binary_encoding, VcfFindingSeverity::error,
                            current->index, property_index, property.name,
                            "An opaque binary property is not valid bounded base64 and is excluded from preview output.");
            } else {
                add_finding(report, options, VcfFindingKind::unsupported_binary_encoding, VcfFindingSeverity::information,
                            current->index, property_index, property.name,
                            "An opaque binary property was retained verbatim and was not inspected or transcoded.");
            }
        } else {
            if (has_unsupported_controls(property.value)) {
                current->structurally_valid = false;
                add_finding(report, options, VcfFindingKind::malformed_line, VcfFindingSeverity::error,
                            current->index, property_index, property.name,
                            "A decoded property contains control bytes that cannot be serialized safely.");
            }
            if (property.name == "EMAIL" && options.normalize_email_addresses) {
                const std::string normalized = normalized_email(property.value);
                if (!normalized.empty() && normalized != property.value) {
                    add_finding(report, options, VcfFindingKind::email_normalized, VcfFindingSeverity::information,
                                current->index, property_index, property.name,
                                "A conservative email normalization is shown in the preview.");
                }
            } else if (property.name == "TEL" && options.normalize_phone_numbers) {
                const std::string normalized = normalized_phone(property.value);
                if (!normalized.empty() && normalized != property.value) {
                    add_finding(report, options, VcfFindingKind::phone_normalized, VcfFindingSeverity::information,
                                current->index, property_index, property.name,
                                "A punctuation-only phone normalization is shown in the preview.");
                }
            }
        }
        if (property.name == "VERSION") {
            current->version = std::string(trim_ascii(property.value));
        } else if (property.name == "FN" && current->formatted_name.empty()) {
            current->formatted_name = property.value;
        } else if (property.name == "UID" && current->uid.empty()) {
            current->uid = property.value;
        }
        current->properties.push_back(std::move(property));
    }
    if (current.has_value()) {
        current->structurally_valid = false;
        add_finding(report, options, VcfFindingKind::unmatched_card_boundary, VcfFindingSeverity::error,
                    current->index, 0U, {}, "The card has no matching end-card marker.");
        report.contacts.push_back(std::move(*current));
    }
    if (cards_omitted) {
        add_finding(report, options, VcfFindingKind::input_truncated_by_limit, VcfFindingSeverity::error, 0U, 0U, {},
                    "The configured contact limit was reached; later cards were omitted.");
        report.preview_available = false;
    }

    // A file preview is emitted only when the complete input was represented and every card is safe to serialize.
    std::string preview;
    bool preview_ok = report.preview_available && !cards_omitted;
    for (const auto& contact : report.contacts) {
        if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "VCF repair was cancelled.");
        if (!contact.structurally_valid) {
            preview_ok = false;
            break;
        }
        bool contact_ok = false;
        const auto serialized = serialize_contact(contact, options, options.maximum_preview_bytes - preview.size(), contact_ok);
        if (!contact_ok) {
            preview_ok = false;
            break;
        }
        preview += serialized;
    }
    if (preview_ok) {
        report.normalized_preview = std::move(preview);
        report.output_bytes = report.normalized_preview.size();
    } else {
        report.preview_available = false;
        report.normalized_preview.clear();
    }

    const std::size_t count = report.contacts.size();
    DisjointSet groups(count);
    std::map<std::string, std::vector<std::size_t>> buckets;
    for (std::size_t i = 0U; i < count; ++i) {
        if ((i & 0xffU) == 0U && cancellation.stop_requested())
            return failure(OperationErrorCode::cancelled, "VCF repair was cancelled.");
        for (auto& key : contact_identity_keys(report.contacts[i])) buckets[std::move(key)].push_back(i);
    }
    bool comparisons_done = false;
    std::set<std::pair<std::size_t, std::size_t>> compared_pairs;
    for (const auto& [key, members] : buckets) {
        (void)key;
        for (std::size_t left = 0U; left < members.size() && !comparisons_done; ++left) {
            for (std::size_t right = left + 1U; right < members.size(); ++right) {
                if ((report.duplicate_comparisons & 0x3ffU) == 0U && cancellation.stop_requested())
                    return failure(OperationErrorCode::cancelled, "VCF repair was cancelled.");
                if (!compared_pairs.emplace(members[left], members[right]).second) continue;
                if (report.duplicate_comparisons >= options.maximum_duplicate_comparisons) {
                    report.duplicate_scan_truncated = true;
                    comparisons_done = true;
                    break;
                }
                ++report.duplicate_comparisons;
                groups.join(members[left], members[right]);
            }
        }
        if (comparisons_done) break;
    }

    std::map<std::size_t, std::vector<std::size_t>> duplicate_groups;
    for (std::size_t i = 0U; i < count; ++i) {
        const auto root = groups.find(i);
        duplicate_groups[root].push_back(i);
    }
    for (const auto& [root, members] : duplicate_groups) {
        (void)root;
        if (members.size() < 2U) continue;
        const std::size_t survivor_index = *std::min_element(members.begin(), members.end());
        VcfMergeSuggestion suggestion;
        suggestion.survivor_contact_index = survivor_index + 1U;
        for (const auto member : members) {
            if (member != survivor_index) suggestion.duplicate_contact_indexes.push_back(member + 1U);
            add_finding(report, options, VcfFindingKind::duplicate_contact, VcfFindingSeverity::warning,
                        member + 1U, 0U, {}, "This card shares a stable identifier, email address, or phone number with another card.");
        }
        const auto& survivor = report.contacts[survivor_index];
        std::map<std::string, std::vector<std::string>> values_by_property;
        for (const auto member : members) {
            for (const auto& property : report.contacts[member].properties) {
                if (property.name == "BEGIN" || property.name == "END" || property.name == "VERSION" ||
                    property.value_is_binary || trim_ascii(property.value).empty()) continue;
                auto& values = values_by_property[property.name];
                const std::string value = normalized_property_value(property, options);
                if (std::find(values.begin(), values.end(), value) == values.end()) values.push_back(value);
            }
        }
        std::map<std::string, std::size_t> survivor_counts;
        for (const auto& property : survivor.properties) {
            if (property.value_is_binary || !trim_ascii(property.value).empty()) ++survivor_counts[property.name];
        }
        std::set<std::string> conflicts;
        std::vector<VcfContactProperty> merged_properties;
        for (const auto& property : survivor.properties) {
            if (!property.value_is_binary && trim_ascii(property.value).empty()) continue;
            if (property.name != "BEGIN" && property.name != "END" && property.name != "VERSION" &&
                !property.value_is_binary && values_by_property[property.name].size() > 1U &&
                property.name != "EMAIL" && property.name != "TEL" && property.name != "ADR" &&
                property.name != "URL" && property.name != "IMPP") {
                conflicts.insert(property.name);
            } else {
                merged_properties.push_back(property);
            }
        }
        for (const auto& [name, values] : values_by_property) {
            if (name == "VERSION" || name == "BEGIN" || name == "END") continue;
            const bool list_property = name == "EMAIL" || name == "TEL" || name == "ADR" || name == "URL" || name == "IMPP";
            if (list_property) {
                bool added_value = false;
                for (const auto& value : values) {
                    const bool already_present = std::any_of(merged_properties.begin(), merged_properties.end(),
                        [&](const VcfContactProperty& existing) {
                            return existing.name == name && normalized_property_value(existing, options) == value;
                        });
                    if (already_present) continue;
                    const auto source = std::find_if(members.begin(), members.end(), [&](std::size_t member) {
                        return std::any_of(report.contacts[member].properties.begin(), report.contacts[member].properties.end(),
                            [&](const VcfContactProperty& property) {
                                return property.name == name && normalized_property_value(property, options) == value;
                            });
                    });
                    if (source != members.end()) {
                        const auto found = std::find_if(report.contacts[*source].properties.begin(),
                            report.contacts[*source].properties.end(), [&](const VcfContactProperty& property) {
                                return property.name == name && normalized_property_value(property, options) == value;
                            });
                        if (found != report.contacts[*source].properties.end()) {
                            merged_properties.push_back(*found);
                            added_value = true;
                        }
                    }
                }
                if (added_value) suggestion.fields_to_copy.push_back(name);
            } else if (values.size() > 1U) {
                conflicts.insert(name);
            } else if (survivor_counts[name] == 0U && !values.empty()) {
                const auto source = std::find_if(members.begin(), members.end(), [&](std::size_t member) {
                    return std::any_of(report.contacts[member].properties.begin(), report.contacts[member].properties.end(),
                        [&](const VcfContactProperty& property) { return property.name == name && !trim_ascii(property.value).empty(); });
                });
                if (source != members.end()) {
                    const auto found = std::find_if(report.contacts[*source].properties.begin(),
                        report.contacts[*source].properties.end(), [&](const VcfContactProperty& property) {
                            return property.name == name && !trim_ascii(property.value).empty();
                        });
                    if (found != report.contacts[*source].properties.end()) {
                        merged_properties.push_back(*found);
                        suggestion.fields_to_copy.push_back(name);
                    }
                }
            }
        }
        for (auto it = merged_properties.begin(); it != merged_properties.end();) {
            if (conflicts.contains(it->name)) it = merged_properties.erase(it);
            else ++it;
        }
        suggestion.conflicting_fields.assign(conflicts.begin(), conflicts.end());
        std::sort(suggestion.fields_to_copy.begin(), suggestion.fields_to_copy.end());
        suggestion.fields_to_copy.erase(std::unique(suggestion.fields_to_copy.begin(), suggestion.fields_to_copy.end()),
                                        suggestion.fields_to_copy.end());
        if (!suggestion.conflicting_fields.empty()) {
            add_finding(report, options, VcfFindingKind::conflicting_merge_fields, VcfFindingSeverity::warning,
                        suggestion.survivor_contact_index, 0U, {},
                        "Some fields have competing non-empty values and are omitted from the merged preview.");
        }
        bool merge_ok = false;
        const std::size_t remaining = options.maximum_preview_bytes > report.output_bytes
                                          ? options.maximum_preview_bytes - report.output_bytes : 0U;
        if (remaining > 0U) {
            suggestion.merged_preview = serialize_merged(survivor, merged_properties, options, remaining, merge_ok);
        }
        if (!merge_ok) {
            report.duplicate_scan_truncated = true;
            continue;
        }
        report.output_bytes += suggestion.merged_preview.size();
        report.merge_suggestions.push_back(std::move(suggestion));
    }
    if (report.duplicate_scan_truncated) {
        add_finding(report, options, VcfFindingKind::input_truncated_by_limit, VcfFindingSeverity::warning,
                    0U, 0U, {}, "Duplicate comparison or merge-preview output reached a configured limit.");
    }
    return report;
}

std::string_view to_string(VcfFindingKind kind) noexcept {
    switch (kind) {
    case VcfFindingKind::encoding_detected: return "encoding_detected";
    case VcfFindingKind::unsupported_encoding: return "unsupported_encoding";
    case VcfFindingKind::invalid_utf8: return "invalid_utf8";
    case VcfFindingKind::malformed_line: return "malformed_line";
    case VcfFindingKind::folded_line: return "folded_line";
    case VcfFindingKind::unmatched_card_boundary: return "unmatched_card_boundary";
    case VcfFindingKind::unsupported_version: return "unsupported_version";
    case VcfFindingKind::missing_version: return "missing_version";
    case VcfFindingKind::missing_formatted_name: return "missing_formatted_name";
    case VcfFindingKind::missing_structured_name: return "missing_structured_name";
    case VcfFindingKind::duplicate_property: return "duplicate_property";
    case VcfFindingKind::invalid_quoted_printable: return "invalid_quoted_printable";
    case VcfFindingKind::unsupported_binary_encoding: return "unsupported_binary_encoding";
    case VcfFindingKind::email_normalized: return "email_normalized";
    case VcfFindingKind::phone_normalized: return "phone_normalized";
    case VcfFindingKind::duplicate_contact: return "duplicate_contact";
    case VcfFindingKind::conflicting_merge_fields: return "conflicting_merge_fields";
    case VcfFindingKind::input_truncated_by_limit: return "input_truncated_by_limit";
    }
    return "unknown";
}

std::string_view to_string(VcfFindingSeverity severity) noexcept {
    switch (severity) {
    case VcfFindingSeverity::information: return "information";
    case VcfFindingSeverity::warning: return "warning";
    case VcfFindingSeverity::error: return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
