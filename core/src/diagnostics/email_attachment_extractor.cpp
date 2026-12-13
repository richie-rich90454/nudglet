// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_attachment_extractor.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::ordered_json;
constexpr std::size_t kIoBufferBytes = 64U << 10U;
constexpr std::size_t kMaximumPathBytes = 4'096U;
constexpr std::size_t kMaximumFilenameBytes = 120U;
constexpr std::string_view kManifestFormat{"nudglet-email-attachments-v1"};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xbfU;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
        } else if (first == 0xe0U) {
            width = 3U;
            minimum_second = 0xa0U;
        } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
            width = 3U;
        } else if (first == 0xedU) {
            width = 3U;
            maximum_second = 0x9fU;
        } else if (first == 0xf0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xf1U && first <= 0xf3U) {
            width = 4U;
        } else if (first == 0xf4U) {
            width = 4U;
            maximum_second = 0x8fU;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < minimum_second || second > maximum_second) {
            return false;
        }
        for (std::size_t offset = 2U; offset < width; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if (byte < 0x80U || byte > 0xbfU) {
                return false;
            }
        }
        index += width;
    }
    return true;
}

[[nodiscard]] bool is_ascii_token_char(unsigned char byte) noexcept {
    if (std::isalnum(byte) != 0) {
        return true;
    }
    constexpr std::string_view punctuation{"!#$%&'*+-.^_`|~"};
    return punctuation.find(static_cast<char>(byte)) != std::string_view::npos;
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), ascii_lower);
    return result;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                              value.front() == '\n')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                              value.back() == '\n')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
#else
    return path.string();
#endif
}

[[nodiscard]] bool path_is_bounded(const std::filesystem::path& path) {
    return !path.empty() && path.native().size() <= kMaximumPathBytes && path_to_utf8(path).size() <= kMaximumPathBytes;
}

[[nodiscard]] std::string path_basename_utf8(const std::filesystem::path& path) {
    auto name = path_to_utf8(path.filename());
    if (name.empty() || !valid_utf8(name)) {
        return "mailbox";
    }
    return name;
}

[[nodiscard]] bool valid_sha256(std::string_view text) noexcept {
    if (text.size() != 64U) {
        return false;
    }
    for (const char byte : text) {
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string sha256(std::span<const unsigned char> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    constexpr unsigned char empty_input{};
    const auto* input = bytes.empty() ? &empty_input : bytes.data();
    if (EVP_Digest(input, bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) {
        return {};
    }
    constexpr char alphabet[] = "0123456789abcdef";
    std::string result(64U, '0');
    for (std::size_t index = 0U; index < 32U; ++index) {
        result[index * 2U] = alphabet[digest[index] >> 4U];
        result[index * 2U + 1U] = alphabet[digest[index] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::string sha256(std::string_view bytes) {
    return sha256(std::span<const unsigned char>{reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()});
}

struct Header {
    std::string name;
    std::string value;
};

struct ParsedHeaders {
    std::vector<Header> fields;
    std::string_view body;
};

[[nodiscard]] std::optional<std::string_view> header_value(const ParsedHeaders& headers, std::string_view name) {
    for (const auto& header : headers.fields) {
        if (header.name == name) {
            return header.value;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool parse_headers(std::string_view raw, const EmailAttachmentExtractorOptions& options,
                                 std::stop_token cancellation, ParsedHeaders& parsed, OperationError& error) {
    std::size_t cursor = 0U;
    std::size_t consumed = 0U;
    std::size_t count = 0U;
    while (cursor < raw.size()) {
        if (cancellation.stop_requested()) {
            error = failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
            return false;
        }
        const auto line_start = cursor;
        const auto newline = raw.find('\n', cursor);
        const auto line_end = newline == std::string_view::npos ? raw.size() : newline;
        auto line = raw.substr(line_start, line_end - line_start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1U);
        }
        cursor = newline == std::string_view::npos ? raw.size() : newline + 1U;
        consumed = cursor;
        if (consumed > options.maximum_header_bytes || line.size() > options.maximum_header_line_bytes) {
            error = failure(OperationErrorCode::invalid_input, "An email MIME header exceeds its configured size limit.");
            return false;
        }
        if (line.empty()) {
            parsed.body = raw.substr(cursor);
            return true;
        }
        for (const unsigned char byte : line) {
            if (byte == 0U || (byte < 0x20U && byte != '\t') || byte == 0x7fU) {
                error = failure(OperationErrorCode::invalid_input, "An email MIME header contains a forbidden control byte.");
                return false;
            }
        }
        if ((line.front() == ' ' || line.front() == '\t')) {
            if (parsed.fields.empty()) {
                error = failure(OperationErrorCode::invalid_input, "An email header begins with an orphan continuation line.");
                return false;
            }
            const auto continuation = trim_ascii(line);
            parsed.fields.back().value.push_back(' ');
            parsed.fields.back().value.append(continuation);
            continue;
        }
        if (++count > options.maximum_headers) {
            error = failure(OperationErrorCode::invalid_input, "An email MIME entity exceeds its header count limit.");
            return false;
        }
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0U) {
            error = failure(OperationErrorCode::invalid_input, "An email MIME header line is malformed.");
            return false;
        }
        for (std::size_t index = 0U; index < colon; ++index) {
            if (!is_ascii_token_char(static_cast<unsigned char>(line[index]))) {
                error = failure(OperationErrorCode::invalid_input, "An email MIME header name is malformed.");
                return false;
            }
        }
        parsed.fields.push_back(Header{lower_ascii(line.substr(0U, colon)),
                                       std::string(trim_ascii(line.substr(colon + 1U)))});
    }
    parsed.body = {};
    return true;
}

struct Parameter {
    std::string name;
    std::string value;
};

struct ParsedValue {
    std::string token;
    std::vector<Parameter> parameters;
};

[[nodiscard]] bool parse_parameterized_value(std::string_view value, ParsedValue& parsed) {
    std::size_t cursor = 0U;
    const auto first_semicolon = value.find(';');
    parsed.token = lower_ascii(trim_ascii(value.substr(0U, first_semicolon)));
    if (parsed.token.empty()) {
        return false;
    }
    if (first_semicolon == std::string_view::npos) {
        return true;
    }
    cursor = first_semicolon + 1U;
    while (cursor < value.size()) {
        while (cursor < value.size() && (value[cursor] == ' ' || value[cursor] == '\t' || value[cursor] == ';')) {
            ++cursor;
        }
        if (cursor == value.size()) {
            break;
        }
        const auto name_start = cursor;
        while (cursor < value.size() && value[cursor] != '=' && value[cursor] != ';' && value[cursor] != ' ' &&
               value[cursor] != '\t') {
            ++cursor;
        }
        const auto name = lower_ascii(value.substr(name_start, cursor - name_start));
        while (cursor < value.size() && (value[cursor] == ' ' || value[cursor] == '\t')) {
            ++cursor;
        }
        if (name.empty() || cursor >= value.size() || value[cursor] != '=') {
            while (cursor < value.size() && value[cursor] != ';') {
                ++cursor;
            }
            continue;
        }
        ++cursor;
        while (cursor < value.size() && (value[cursor] == ' ' || value[cursor] == '\t')) {
            ++cursor;
        }
        std::string parameter_value;
        if (cursor < value.size() && value[cursor] == '"') {
            ++cursor;
            bool closed = false;
            while (cursor < value.size()) {
                const char current = value[cursor++];
                if (current == '"') {
                    closed = true;
                    break;
                }
                if (current == '\\' && cursor < value.size()) {
                    parameter_value.push_back(value[cursor++]);
                } else {
                    parameter_value.push_back(current);
                }
            }
            if (!closed) {
                return false;
            }
            while (cursor < value.size() && value[cursor] != ';') {
                if (value[cursor] != ' ' && value[cursor] != '\t') {
                    return false;
                }
                ++cursor;
            }
        } else {
            const auto value_start = cursor;
            while (cursor < value.size() && value[cursor] != ';') {
                ++cursor;
            }
            parameter_value.assign(trim_ascii(value.substr(value_start, cursor - value_start)));
        }
        parsed.parameters.push_back(Parameter{name, std::move(parameter_value)});
        if (cursor < value.size() && value[cursor] == ';') {
            ++cursor;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::string_view> parameter_value(const ParsedValue& value, std::string_view name) {
    for (auto iterator = value.parameters.rbegin(); iterator != value.parameters.rend(); ++iterator) {
        if (iterator->name == name) {
            return iterator->value;
        }
    }
    return std::nullopt;
}

[[nodiscard]] int hex_digit(char value) noexcept {
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

[[nodiscard]] std::optional<std::string> percent_decode(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (value[index] != '%') {
            result.push_back(value[index]);
            continue;
        }
        if (index + 2U >= value.size()) {
            return std::nullopt;
        }
        const int high = hex_digit(value[index + 1U]);
        const int low = hex_digit(value[index + 2U]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        result.push_back(static_cast<char>((high << 4) | low));
        index += 2U;
    }
    return result;
}

[[nodiscard]] std::optional<std::string> bytes_to_utf8(std::string_view bytes, std::string_view charset) {
    const auto normalized = lower_ascii(trim_ascii(charset));
    if (normalized.empty() || normalized == "utf-8" || normalized == "utf8" || normalized == "us-ascii" ||
        normalized == "ascii") {
        if (!valid_utf8(bytes)) {
            return std::nullopt;
        }
        if (normalized == "us-ascii" || normalized == "ascii") {
            for (const unsigned char byte : bytes) {
                if (byte > 0x7fU) {
                    return std::nullopt;
                }
            }
        }
        return std::string(bytes);
    }
    if (normalized == "windows-1252" || normalized == "cp1252") {
        constexpr std::array<std::uint16_t, 32U> punctuation{
            0x20acU, 0xfffdU, 0x201aU, 0x0192U, 0x201eU, 0x2026U, 0x2020U, 0x2021U,
            0x02c6U, 0x2030U, 0x0160U, 0x2039U, 0x0152U, 0xfffdU, 0x017dU, 0xfffdU,
            0xfffdU, 0x2018U, 0x2019U, 0x201cU, 0x201dU, 0x2022U, 0x2013U, 0x2014U,
            0x02dcU, 0x2122U, 0x0161U, 0x203aU, 0x0153U, 0xfffdU, 0x017eU, 0x0178U};
        std::string result;
        result.reserve(bytes.size() * 3U);
        for (const unsigned char byte : bytes) {
            std::uint32_t codepoint = byte;
            if (byte >= 0x80U && byte <= 0x9fU) {
                codepoint = punctuation[byte - 0x80U];
            }
            if (codepoint <= 0x7fU) {
                result.push_back(static_cast<char>(codepoint));
            } else if (codepoint <= 0x7ffU) {
                result.push_back(static_cast<char>(0xc0U | (codepoint >> 6U)));
                result.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
            } else {
                result.push_back(static_cast<char>(0xe0U | (codepoint >> 12U)));
                result.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
                result.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
            }
        }
        return result;
    }
    if (normalized == "iso-8859-1" || normalized == "latin1" || normalized == "latin-1") {
        std::string result;
        result.reserve(bytes.size() * 2U);
        for (const unsigned char byte : bytes) {
            if (byte < 0x80U) {
                result.push_back(static_cast<char>(byte));
            } else {
                result.push_back(static_cast<char>(0xc0U | (byte >> 6U)));
                result.push_back(static_cast<char>(0x80U | (byte & 0x3fU)));
            }
        }
        return result;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::vector<unsigned char>> decode_base64(std::string_view encoded,
                                                                      std::uint64_t maximum_bytes,
                                                                      std::stop_token cancellation = {}) {
    std::array<int, 256U> table{};
    table.fill(-1);
    constexpr std::string_view alphabet{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
    for (std::size_t index = 0U; index < alphabet.size(); ++index) {
        table[static_cast<unsigned char>(alphabet[index])] = static_cast<int>(index);
    }
    std::string compact;
    compact.reserve(encoded.size());
    std::size_t scanned = 0U;
    for (const unsigned char byte : encoded) {
        if ((scanned++ & 0xffffU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n') {
            continue;
        }
        if (byte != '=' && table[byte] < 0) {
            return std::nullopt;
        }
        compact.push_back(static_cast<char>(byte));
    }
    if (compact.size() % 4U != 0U || compact.size() / 4U > (maximum_bytes + 2U) / 3U + 1U) {
        return std::nullopt;
    }
    std::vector<unsigned char> result;
    result.reserve(std::min<std::uint64_t>(maximum_bytes, (compact.size() / 4U) * 3U));
    for (std::size_t index = 0U; index < compact.size(); index += 4U) {
        if ((index & 0xffffU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        const bool last = index + 4U == compact.size();
        const unsigned char c0 = static_cast<unsigned char>(compact[index]);
        const unsigned char c1 = static_cast<unsigned char>(compact[index + 1U]);
        const unsigned char c2 = static_cast<unsigned char>(compact[index + 2U]);
        const unsigned char c3 = static_cast<unsigned char>(compact[index + 3U]);
        if (c0 == '=' || c1 == '=' || (!last && (c2 == '=' || c3 == '=')) ||
            (c2 == '=' && c3 != '=') ||
            (c2 == '=' && (table[c1] & 0x0f) != 0) ||
            (c3 == '=' && c2 != '=' && (table[c2] & 0x03) != 0)) {
            return std::nullopt;
        }
        const auto v0 = static_cast<unsigned int>(table[c0]);
        const auto v1 = static_cast<unsigned int>(table[c1]);
        const auto v2 = c2 == '=' ? 0U : static_cast<unsigned int>(table[c2]);
        const auto v3 = c3 == '=' ? 0U : static_cast<unsigned int>(table[c3]);
        result.push_back(static_cast<unsigned char>((v0 << 2U) | (v1 >> 4U)));
        if (c2 != '=') {
            result.push_back(static_cast<unsigned char>((v1 << 4U) | (v2 >> 2U)));
        }
        if (c3 != '=') {
            result.push_back(static_cast<unsigned char>((v2 << 6U) | v3));
        }
        if (result.size() > maximum_bytes) {
            return std::nullopt;
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::vector<unsigned char>> decode_quoted_printable(std::string_view encoded,
                                                                                 std::uint64_t maximum_bytes,
                                                                                 std::stop_token cancellation = {}) {
    std::vector<unsigned char> result;
    result.reserve(std::min<std::uint64_t>(encoded.size(), maximum_bytes));
    for (std::size_t index = 0U; index < encoded.size(); ++index) {
        if ((index & 0xffffU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        const auto byte = static_cast<unsigned char>(encoded[index]);
        if (byte != '=') {
            result.push_back(byte);
        } else if (index + 1U < encoded.size() && encoded[index + 1U] == '\n') {
            ++index;
            continue;
        } else if (index + 2U < encoded.size() && encoded[index + 1U] == '\r' && encoded[index + 2U] == '\n') {
            index += 2U;
            continue;
        } else {
            if (index + 2U >= encoded.size()) {
                return std::nullopt;
            }
            const int high = hex_digit(encoded[index + 1U]);
            const int low = hex_digit(encoded[index + 2U]);
            if (high < 0 || low < 0) {
                return std::nullopt;
            }
            result.push_back(static_cast<unsigned char>((high << 4) | low));
            index += 2U;
        }
        if (result.size() > maximum_bytes) {
            return std::nullopt;
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::vector<unsigned char>> decode_transfer_encoding(std::string_view body,
                                                                                  std::string_view encoding,
                                                                                  std::uint64_t maximum_bytes,
                                                                                  std::stop_token cancellation = {}) {
    const auto normalized = lower_ascii(trim_ascii(encoding));
    if (normalized.empty() || normalized == "7bit" || normalized == "8bit" || normalized == "binary") {
        if (body.size() > maximum_bytes) {
            return std::nullopt;
        }
        std::vector<unsigned char> decoded;
        decoded.reserve(body.size());
        for (std::size_t index = 0U; index < body.size(); ++index) {
            if ((index & 0xffffU) == 0U && cancellation.stop_requested()) {
                return std::nullopt;
            }
            decoded.push_back(static_cast<unsigned char>(body[index]));
        }
        return decoded;
    }
    if (normalized == "base64") {
        return decode_base64(body, maximum_bytes, cancellation);
    }
    if (normalized == "quoted-printable") {
        return decode_quoted_printable(body, maximum_bytes, cancellation);
    }
    return std::nullopt;
}

[[nodiscard]] std::string bytes_to_string(const std::vector<unsigned char>& bytes) {
    if (bytes.empty()) {
        return {};
    }
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

[[nodiscard]] std::optional<std::string> decode_rfc2047(std::string_view input) {
    std::string result;
    std::size_t cursor = 0U;
    while (cursor < input.size()) {
        const auto start = input.find("=?", cursor);
        if (start == std::string_view::npos) {
            result.append(input.substr(cursor));
            break;
        }
        result.append(input.substr(cursor, start - cursor));
        const auto charset_end = input.find('?', start + 2U);
        const auto encoding_end = charset_end == std::string_view::npos ? charset_end : input.find('?', charset_end + 1U);
        const auto end = encoding_end == std::string_view::npos ? encoding_end : input.find("?=", encoding_end + 1U);
        if (charset_end == std::string_view::npos || encoding_end == std::string_view::npos || end == std::string_view::npos ||
            encoding_end != charset_end + 2U) {
            result.append(input.substr(start, 2U));
            cursor = start + 2U;
            continue;
        }
        const auto charset = input.substr(start + 2U, charset_end - start - 2U);
        const char mode = ascii_lower(input[charset_end + 1U]);
        const auto encoded = input.substr(encoding_end + 1U, end - encoding_end - 1U);
        std::optional<std::string> decoded;
        if (mode == 'b') {
            const auto bytes = decode_base64(encoded, 4U << 10U);
            if (bytes.has_value()) {
                const auto raw = bytes_to_string(*bytes);
                decoded = bytes_to_utf8(raw, charset);
            }
        } else if (mode == 'q') {
            std::string q_encoded(encoded);
            std::replace(q_encoded.begin(), q_encoded.end(), '_', ' ');
            const auto bytes = decode_quoted_printable(q_encoded, 4U << 10U);
            if (bytes.has_value()) {
                const auto raw = bytes_to_string(*bytes);
                decoded = bytes_to_utf8(raw, charset);
            }
        }
        if (!decoded.has_value()) {
            result.append(input.substr(start, end + 2U - start));
        } else {
            result.append(*decoded);
        }
        cursor = end + 2U;
        if (cursor < input.size() && (input[cursor] == ' ' || input[cursor] == '\t')) {
            const auto whitespace_start = cursor;
            while (cursor < input.size() && (input[cursor] == ' ' || input[cursor] == '\t')) {
                ++cursor;
            }
            if (input.substr(cursor).starts_with("=?")) {
                (void)whitespace_start;
            } else {
                result.append(input.substr(whitespace_start, cursor - whitespace_start));
            }
        }
    }
    if (!valid_utf8(result)) {
        return std::nullopt;
    }
    return result;
}

[[nodiscard]] std::optional<std::string> rfc2231_value(const ParsedValue& parsed, std::string_view base_name) {
    std::map<std::size_t, Parameter> continuations;
    const Parameter* extended = nullptr;
    const Parameter* plain = nullptr;
    for (const auto& parameter : parsed.parameters) {
        if (parameter.name == base_name) {
            plain = &parameter;
        } else if (parameter.name == std::string(base_name) + "*") {
            extended = &parameter;
        } else if (parameter.name.starts_with(std::string(base_name) + "*")) {
            const auto suffix = std::string_view(parameter.name).substr(base_name.size() + 1U);
            const auto star = suffix.find('*');
            const auto digits = suffix.substr(0U, star);
            if (digits.empty() || digits.size() > 3U || !std::all_of(digits.begin(), digits.end(), [](char byte) {
                    return byte >= '0' && byte <= '9';
                })) {
                continue;
            }
            std::size_t index = 0U;
            for (const char digit : digits) {
                index = index * 10U + static_cast<std::size_t>(digit - '0');
            }
            if (index < 32U) {
                continuations[index] = Parameter{star == std::string_view::npos ? "" : "encoded",
                                                 parameter.value};
                if (star != std::string_view::npos && star + 1U != suffix.size()) {
                    continuations.erase(index);
                }
            }
        }
    }
    if (!continuations.empty()) {
        std::string assembled_bytes;
        std::string charset{"utf-8"};
        for (std::size_t index = 0U; index < continuations.size(); ++index) {
            const auto found = continuations.find(index);
            if (found == continuations.end()) {
                return std::nullopt;
            }
            const bool encoded = found->second.name == "encoded";
            std::string_view segment = found->second.value;
            if (index == 0U && encoded) {
                const auto first_quote = segment.find('\'');
                const auto second_quote = first_quote == std::string_view::npos ? first_quote : segment.find('\'', first_quote + 1U);
                if (first_quote == std::string_view::npos || second_quote == std::string_view::npos) {
                    return std::nullopt;
                }
                charset.assign(segment.substr(0U, first_quote));
                segment.remove_prefix(second_quote + 1U);
            }
            if (encoded) {
                const auto decoded = percent_decode(segment);
                if (!decoded.has_value()) {
                    return std::nullopt;
                }
                assembled_bytes.append(*decoded);
            } else {
                assembled_bytes.append(segment);
            }
        }
        const auto converted = bytes_to_utf8(assembled_bytes, charset);
        if (converted.has_value()) {
            return converted;
        }
    }
    if (extended != nullptr) {
        const std::string_view value = extended->value;
        const auto first_quote = value.find('\'');
        const auto second_quote = first_quote == std::string_view::npos ? first_quote : value.find('\'', first_quote + 1U);
        if (first_quote == std::string_view::npos || second_quote == std::string_view::npos) {
            return std::nullopt;
        }
        const auto decoded = percent_decode(value.substr(second_quote + 1U));
        if (!decoded.has_value()) {
            return std::nullopt;
        }
        return bytes_to_utf8(*decoded, value.substr(0U, first_quote));
    }
    if (plain != nullptr) {
        return decode_rfc2047(plain->value);
    }
    return std::nullopt;
}

[[nodiscard]] std::string safe_filename(std::string_view original, std::size_t fallback_index) {
    auto decoded = decode_rfc2047(original);
    std::string_view input = decoded.has_value() ? std::string_view(*decoded) : original;
    const auto slash = input.find_last_of("/\\");
    if (slash != std::string_view::npos) {
        input.remove_prefix(slash + 1U);
    }
    std::string result;
    result.reserve(std::min(input.size(), kMaximumFilenameBytes));
    bool underscore = false;
    for (const unsigned char byte : input) {
        const bool accepted = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
        const char output = accepted ? static_cast<char>(byte) : '_';
        if (output == '_' && underscore) {
            continue;
        }
        if (result.size() >= kMaximumFilenameBytes) {
            break;
        }
        result.push_back(output);
        underscore = output == '_';
    }
    while (!result.empty() && (result.back() == '.' || result.back() == ' ')) {
        result.pop_back();
    }
    while (!result.empty() && result.front() == '.') {
        result.erase(result.begin());
    }
    if (result.empty() || result == "..") {
        result = "attachment-" + std::to_string(fallback_index) + ".bin";
    }
    if (result.size() > kMaximumFilenameBytes) {
        result.resize(kMaximumFilenameBytes);
    }
    return result;
}

[[nodiscard]] bool safe_manifest_filename(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128U || value == "." || value == "..") {
        return false;
    }
    for (const unsigned char byte : value) {
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string attachment_filename(std::size_t number, std::string_view original) {
    auto digits = std::to_string(number);
    if (digits.size() < 8U) {
        digits.insert(0U, 8U - digits.size(), '0');
    }
    return "attachment-" + digits + "-" + safe_filename(original, number);
}

[[nodiscard]] bool output_directory_is_safe(const std::filesystem::path& directory) {
    if (!path_is_bounded(directory)) {
        return false;
    }
    std::error_code error_code;
    const auto status = std::filesystem::symlink_status(directory, error_code);
    return !error_code && std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status);
}

[[nodiscard]] OperationResult<std::string> read_bounded_file(const std::filesystem::path& path,
                                                              std::size_t maximum_bytes,
                                                              std::stop_token cancellation) {
    if (!path_is_bounded(path)) {
        return failure(OperationErrorCode::invalid_input, "An email archive path is empty or exceeds its path limit.");
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status)) {
        return failure(OperationErrorCode::invalid_input, "An email archive must be an ordinary regular file.");
    }
    const auto file_size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error) {
        return failure(OperationErrorCode::io_error, "An email archive size could not be read.");
    }
    if (file_size > maximum_bytes) {
        return failure(OperationErrorCode::invalid_input, "An email archive exceeds its configured input limit.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return failure(OperationErrorCode::io_error, "An email archive could not be opened for reading.");
    }
    std::string bytes;
    bytes.resize(static_cast<std::size_t>(file_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
        }
        const auto count = std::min(kIoBufferBytes, bytes.size() - offset);
        input.read(bytes.data() + offset, static_cast<std::streamsize>(count));
        const auto read_count = input.gcount();
        if (read_count <= 0) {
            return failure(OperationErrorCode::io_error, "An email archive changed or ended while it was being read.");
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char extra{};
    if (input.read(&extra, 1)) {
        return failure(OperationErrorCode::invalid_input, "An email archive changed while it was being read.");
    }
    return bytes;
}

[[nodiscard]] bool write_new_file(const std::filesystem::path& path, std::span<const unsigned char> bytes,
                                  std::stop_token cancellation = {}) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool okay = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const DWORD count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset,
                                                                     static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written = 0U;
        if (!WriteFile(handle, bytes.data() + offset, count, &written, nullptr) || written == 0U) {
            okay = false;
            break;
        }
        offset += written;
    }
    if (okay && !FlushFileBuffers(handle)) {
        okay = false;
    }
    if (!CloseHandle(handle)) {
        okay = false;
    }
    if (!okay) {
        DeleteFileW(path.c_str());
    }
    return okay;
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        return false;
    }
    bool okay = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            okay = false;
            break;
        }
        const auto count = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    if (okay && ::fsync(descriptor) != 0) {
        okay = false;
    }
    if (::close(descriptor) != 0) {
        okay = false;
    }
    if (!okay) {
        (void)::unlink(path.c_str());
    }
    return okay;
#endif
}

[[nodiscard]] OperationResult<std::string> hash_regular_file(const std::filesystem::path& path,
                                                               std::uint64_t expected_size,
                                                               std::uint64_t maximum_size,
                                                               std::stop_token cancellation) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return failure(OperationErrorCode::invalid_input, "An extracted attachment is missing or is not a regular file.");
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size != expected_size || size > maximum_size) {
        return failure(OperationErrorCode::invalid_input, "An extracted attachment has a size that does not match its manifest.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return failure(OperationErrorCode::io_error, "An extracted attachment could not be opened for integrity verification.");
    }
    using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    DigestContext digest{EVP_MD_CTX_new(), &EVP_MD_CTX_free};
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) {
        return failure(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
    }
    std::array<unsigned char, kIoBufferBytes> buffer{};
    std::uint64_t total = 0U;
    while (input) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Email attachment integrity verification was cancelled.");
        }
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count <= 0) {
            break;
        }
        const auto byte_count = static_cast<std::size_t>(count);
        if (total > maximum_size - byte_count || EVP_DigestUpdate(digest.get(), buffer.data(), byte_count) != 1) {
            return failure(OperationErrorCode::invalid_input, "An extracted attachment exceeds its integrity verification limit.");
        }
        total += byte_count;
    }
    if (!input.eof() || total != expected_size) {
        return failure(OperationErrorCode::io_error, "An extracted attachment could not be read completely for verification.");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> hash{};
    unsigned int hash_size = 0U;
    if (EVP_DigestFinal_ex(digest.get(), hash.data(), &hash_size) != 1 || hash_size != 32U) {
        return failure(OperationErrorCode::internal_error, "An extracted attachment checksum could not be finalized.");
    }
    constexpr char alphabet[] = "0123456789abcdef";
    std::string result(64U, '0');
    for (std::size_t index = 0U; index < 32U; ++index) {
        result[index * 2U] = alphabet[hash[index] >> 4U];
        result[index * 2U + 1U] = alphabet[hash[index] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::string manifest_json_without_digest(const EmailAttachmentManifest& manifest) {
    Json root;
    root["format"] = kManifestFormat;
    root["version"] = manifest.version;
    root["unique_attachment_count"] = manifest.unique_attachment_count;
    root["unique_bytes_written"] = manifest.unique_bytes_written;
    root["attachments"] = Json::array();
    for (const auto& attachment : manifest.attachments) {
        Json item;
        item["attachment_number"] = attachment.attachment_number;
        item["source"] = {{"filename", attachment.source.source_filename},
                          {"input_number", attachment.source.input_number},
                          {"message_number", attachment.source.message_number},
                          {"message_id", attachment.source.message_id}};
        item["part_number"] = attachment.part_number;
        item["original_filename"] = attachment.original_filename;
        item["output_filename"] = attachment.output_filename;
        item["content_type"] = attachment.content_type;
        item["transfer_encoding"] = attachment.transfer_encoding;
        item["size"] = attachment.size;
        item["sha256"] = attachment.sha256;
        if (attachment.duplicate_of_attachment.has_value()) {
            item["duplicate_of_attachment"] = *attachment.duplicate_of_attachment;
        } else {
            item["duplicate_of_attachment"] = nullptr;
        }
        root["attachments"].push_back(std::move(item));
    }
    return root.dump();
}

[[nodiscard]] bool valid_source_reference(const EmailAttachmentSourceReference& source) noexcept {
    if (source.source_filename.empty() || source.source_filename.size() > 1'024U || source.input_number == 0U ||
        source.message_number == 0U ||
        source.message_id.size() > 512U || !valid_utf8(source.source_filename) || !valid_utf8(source.message_id)) {
        return false;
    }
    for (const unsigned char byte : source.source_filename) {
        if (byte == '/' || byte == '\\' || byte < 0x20U || byte == 0x7fU) {
            return false;
        }
    }
    for (const unsigned char byte : source.message_id) {
        if (byte < 0x20U || byte == 0x7fU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_output_filename(std::string_view value) noexcept {
    if (value.size() < 21U || value.size() > 256U || !value.starts_with("attachment-") ||
        !valid_utf8(value) || value.back() == '.' || value.back() == ' ') {
        return false;
    }
    const auto digits_end = value.find('-', 11U);
    if (digits_end == std::string_view::npos || digits_end - 11U < 8U || digits_end - 11U > 16U ||
        !std::all_of(value.begin() + 11, value.begin() + static_cast<std::ptrdiff_t>(digits_end), [](char byte) {
            return byte >= '0' && byte <= '9';
        })) {
        return false;
    }
    for (const unsigned char byte : value.substr(11U)) {
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_manifest(const EmailAttachmentManifest& manifest,
                                                       std::size_t maximum_records) {
    if (manifest.version != 1U || manifest.attachments.size() > maximum_records ||
        manifest.unique_attachment_count > manifest.attachments.size() || !valid_sha256(manifest.sha256)) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest fields or limits are invalid.");
    }
    std::set<std::string> unique_files;
    std::size_t expected_unique = 0U;
    std::uint64_t unique_bytes = 0U;
    for (std::size_t index = 0U; index < manifest.attachments.size(); ++index) {
        const auto& item = manifest.attachments[index];
        if (item.attachment_number != index + 1U || !valid_source_reference(item.source) || item.part_number == 0U ||
            item.original_filename.size() > 4'096U || !valid_utf8(item.original_filename) ||
            !valid_output_filename(item.output_filename) || item.content_type.empty() || item.content_type.size() > 256U ||
            item.transfer_encoding.empty() || item.transfer_encoding.size() > 64U ||
            !valid_sha256(item.sha256)) {
            return failure(OperationErrorCode::invalid_input, "The email attachment manifest contains an invalid record.");
        }
        if (!item.duplicate_of_attachment.has_value()) {
            if (!unique_files.insert(item.output_filename).second ||
                item.size > std::numeric_limits<std::uint64_t>::max() - unique_bytes) {
                return failure(OperationErrorCode::invalid_input, "The email attachment manifest contains duplicate output paths or overflowing sizes.");
            }
            unique_bytes += item.size;
            ++expected_unique;
        } else {
            const auto duplicate_index = *item.duplicate_of_attachment;
            if (duplicate_index == 0U || duplicate_index >= item.attachment_number) {
                return failure(OperationErrorCode::invalid_input, "The email attachment manifest contains an invalid duplicate reference.");
            }
            const auto& original = manifest.attachments[duplicate_index - 1U];
            if (original.duplicate_of_attachment.has_value() || original.sha256 != item.sha256 || original.size != item.size ||
                original.output_filename != item.output_filename) {
                return failure(OperationErrorCode::invalid_input, "A duplicate attachment does not match its original record.");
            }
        }
    }
    if (expected_unique != manifest.unique_attachment_count || unique_bytes != manifest.unique_bytes_written) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest summary does not match its records.");
    }
    return true;
}

struct MailboxMessage {
    std::string_view bytes;
    std::size_t number{};
};

[[nodiscard]] std::optional<std::vector<MailboxMessage>> split_mbox(std::string_view bytes,
                                                                    std::size_t maximum_messages,
                                                                    OperationError& error,
                                                                    std::stop_token cancellation) {
    std::vector<MailboxMessage> messages;
    std::size_t cursor = 0U;
    std::size_t current_message_start = std::string_view::npos;
    while (cursor <= bytes.size()) {
        if (cancellation.stop_requested()) {
            error = failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
            return std::nullopt;
        }
        const auto newline = bytes.find('\n', cursor);
        const auto line_end = newline == std::string_view::npos ? bytes.size() : newline;
        const auto line = bytes.substr(cursor, line_end - cursor);
        const bool separator = line.starts_with("From ") && line.size() > 5U;
        if (separator) {
            if (current_message_start != std::string_view::npos) {
                if (messages.size() >= maximum_messages) {
                    error = failure(OperationErrorCode::invalid_input, "An mbox exceeds its configured message limit.");
                    return std::nullopt;
                }
                messages.push_back(MailboxMessage{bytes.substr(current_message_start, cursor - current_message_start),
                                                  messages.size() + 1U});
            }
            current_message_start = newline == std::string_view::npos ? bytes.size() : newline + 1U;
        }
        if (newline == std::string_view::npos) {
            break;
        }
        cursor = newline + 1U;
    }
    if (current_message_start == std::string_view::npos) {
        error = failure(OperationErrorCode::invalid_input, "The selected mbox does not contain a valid From_ message separator.");
        return std::nullopt;
    }
    if (messages.size() >= maximum_messages) {
        error = failure(OperationErrorCode::invalid_input, "An mbox exceeds its configured message limit.");
        return std::nullopt;
    }
    messages.push_back(MailboxMessage{bytes.substr(current_message_start), messages.size() + 1U});
    return messages;
}

[[nodiscard]] std::optional<std::string> restore_mboxrd_body(std::string_view body, std::stop_token cancellation) {
    std::string restored;
    restored.reserve(body.size());
    std::size_t cursor = 0U;
    while (cursor < body.size()) {
        if ((cursor & 0xffffU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        const auto newline = body.find('\n', cursor);
        const auto line_end = newline == std::string_view::npos ? body.size() : newline;
        auto line = body.substr(cursor, line_end - cursor);
        std::size_t greater_count = 0U;
        while (greater_count < line.size() && line[greater_count] == '>') {
            ++greater_count;
        }
        if (greater_count > 0U && line.substr(greater_count).starts_with("From ")) {
            restored.append(line.substr(1U));
        } else {
            restored.append(line);
        }
        if (newline != std::string_view::npos) {
            restored.push_back('\n');
            cursor = newline + 1U;
        } else {
            cursor = body.size();
        }
    }
    return restored;
}

class ExtractionEngine final {
  public:
    ExtractionEngine(const EmailAttachmentExtractorOptions& options, std::stop_token cancellation)
        : options_(options), cancellation_(cancellation) {}

    ~ExtractionEngine() {
        if (!committed_) {
            rollback();
        }
    }

    [[nodiscard]] bool parse_message(std::string_view raw, const std::string& source_filename,
                                     std::size_t input_number, std::size_t message_number) {
        if (cancellation_.stop_requested()) {
            return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
        }
        ParsedHeaders headers;
        if (!parse_headers(raw, options_, cancellation_, headers, error_)) {
            return false;
        }
        current_source_.source_filename = source_filename;
        current_source_.input_number = input_number;
        current_source_.message_number = message_number;
        current_source_.message_id.clear();
        if (const auto id = header_value(headers, "message-id"); id.has_value()) {
            auto trimmed = trim_ascii(*id);
            if (trimmed.size() >= 2U && trimmed.front() == '<' && trimmed.back() == '>') {
                trimmed.remove_prefix(1U);
                trimmed.remove_suffix(1U);
            }
            current_source_.message_id.reserve(std::min<std::size_t>(trimmed.size(), 512U));
            for (const unsigned char byte : trimmed.substr(0U, 512U)) {
                current_source_.message_id.push_back(byte >= 0x21U && byte <= 0x7eU ? static_cast<char>(byte) : '?');
            }
        }
        current_part_number_ = 0U;
        return parse_entity(headers, 0U, false);
    }

    [[nodiscard]] const std::vector<EmailAttachmentRecord>& records() const noexcept { return records_; }
    [[nodiscard]] const std::vector<std::filesystem::path>& created_files() const noexcept { return created_files_; }
    [[nodiscard]] std::uint64_t bytes_written() const noexcept { return bytes_written_; }
    [[nodiscard]] std::size_t unique_count() const noexcept { return unique_count_; }
    [[nodiscard]] std::size_t duplicate_count() const noexcept { return duplicate_count_; }
    [[nodiscard]] std::size_t parts_scanned() const noexcept { return parts_scanned_; }
    [[nodiscard]] const OperationError& error() const noexcept { return error_; }

    void track_output(const std::filesystem::path& path) { created_files_.push_back(path); }
    void commit() noexcept { committed_ = true; }

    void rollback() noexcept {
        for (const auto& path : created_files_) {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
        created_files_.clear();
    }

  private:
    [[nodiscard]] bool fail(OperationErrorCode code, std::string message) {
        error_ = failure(code, std::move(message));
        return false;
    }

    [[nodiscard]] std::optional<std::vector<unsigned char>> decode_nested_container(
        std::string_view body, std::string_view transfer_encoding) {
        const auto remaining = options_.maximum_total_nested_entity_bytes -
                               std::min(options_.maximum_total_nested_entity_bytes, nested_entity_bytes_);
        const auto limit = std::min(options_.maximum_nested_entity_bytes, remaining);
        auto decoded = decode_transfer_encoding(body, transfer_encoding, limit, cancellation_);
        if (!decoded.has_value() || decoded->size() > limit) {
            return std::nullopt;
        }
        nested_entity_bytes_ += decoded->size();
        return decoded;
    }

    [[nodiscard]] static std::string_view decoded_view(const std::vector<unsigned char>& bytes) noexcept {
        if (bytes.empty()) return {};
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }

    [[nodiscard]] bool parse_entity(const ParsedHeaders& headers, std::size_t depth, bool inherited_attachment) {
        if (cancellation_.stop_requested()) {
            return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
        }
        if (depth > options_.maximum_nesting_depth) {
            return fail(OperationErrorCode::invalid_input, "An email MIME message exceeds its nesting depth limit.");
        }
        if (++parts_scanned_ > options_.maximum_mime_parts) {
            return fail(OperationErrorCode::invalid_input, "Email MIME entities exceed the configured part limit.");
        }
        if (++current_part_number_ > options_.maximum_mime_parts) {
            return fail(OperationErrorCode::invalid_input, "An email message exceeds the configured MIME part limit.");
        }
        ParsedValue content_type;
        const auto type_header = header_value(headers, "content-type");
        if (!parse_parameterized_value(type_header.value_or("text/plain"), content_type)) {
            return fail(OperationErrorCode::invalid_input, "An email Content-Type header is malformed.");
        }
        ParsedValue disposition;
        const auto disposition_header = header_value(headers, "content-disposition");
        if (disposition_header.has_value() && !parse_parameterized_value(*disposition_header, disposition)) {
            return fail(OperationErrorCode::invalid_input, "An email Content-Disposition header is malformed.");
        }
        auto filename = rfc2231_value(disposition, "filename");
        if (!filename.has_value()) {
            filename = rfc2231_value(content_type, "name");
        }
        const bool explicitly_attached = disposition.token == "attachment" || filename.has_value();
        const auto transfer = header_value(headers, "content-transfer-encoding").value_or("7bit");
        const auto normalized_transfer = lower_ascii(trim_ascii(transfer));
        if (content_type.token.starts_with("multipart/")) {
            const auto boundary = parameter_value(content_type, "boundary");
            if (!boundary.has_value() || boundary->empty() || boundary->size() > 200U ||
                boundary->find_first_of("\r\n") != std::string_view::npos ||
                boundary->find('\0') != std::string_view::npos) {
                return fail(OperationErrorCode::invalid_input, "A multipart email entity has an invalid boundary parameter.");
            }
            const bool attached_context = inherited_attachment || explicitly_attached;
            if (attached_context) {
                const auto decoded = decode_nested_container(headers.body, normalized_transfer);
                if (!decoded.has_value()) {
                    if (cancellation_.stop_requested()) {
                        return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
                    }
                    return fail(OperationErrorCode::unsupported,
                                "An attached multipart entity uses an unsupported or malformed transfer encoding, or exceeds its nested-entity byte limit.");
                }
                // Multipart containers are traversed, not emitted as opaque files. This preserves
                // individual child filenames and subjects every child to the ordinary part/byte limits.
                return parse_multipart(decoded_view(*decoded), *boundary, depth, true);
            }
            if (!normalized_transfer.empty() && normalized_transfer != "7bit" && normalized_transfer != "8bit" &&
                normalized_transfer != "binary") {
                return fail(OperationErrorCode::unsupported, "A multipart email entity uses an unsupported transfer encoding.");
            }
            return parse_multipart(headers.body, *boundary, depth, false);
        }
        if (content_type.token == "message/rfc822") {
            const auto decoded = decode_nested_container(headers.body, normalized_transfer);
            if (!decoded.has_value()) {
                if (cancellation_.stop_requested()) {
                    return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
                }
                return fail(OperationErrorCode::unsupported,
                            "An embedded email uses an unsupported or malformed transfer encoding, or exceeds its nested-entity byte limit.");
            }
            const auto nested = decoded_view(*decoded);
            ParsedHeaders nested_headers;
            if (!parse_headers(nested, options_, cancellation_, nested_headers, error_)) {
                return false;
            }
            return parse_entity(nested_headers, depth + 1U, inherited_attachment || explicitly_attached);
        }
        if (!explicitly_attached && !inherited_attachment) {
            return true;
        }
        const auto remaining = options_.maximum_total_attachment_bytes - std::min(options_.maximum_total_attachment_bytes,
                                                                                   decoded_attachment_bytes_);
        const auto attachment_limit = std::min(options_.maximum_attachment_bytes, remaining);
        const auto decoded = decode_transfer_encoding(headers.body, normalized_transfer, attachment_limit, cancellation_);
        if (!decoded.has_value()) {
            if (cancellation_.stop_requested()) {
                return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
            }
            return fail(OperationErrorCode::unsupported, "An email attachment uses an unsupported or malformed transfer encoding, or exceeds its decoded size limit.");
        }
        if (decoded->size() > attachment_limit) {
            return fail(OperationErrorCode::invalid_input, "Email attachments exceed the configured batch byte limit.");
        }
        decoded_attachment_bytes_ += decoded->size();
        if (records_.size() >= options_.maximum_records) {
            return fail(OperationErrorCode::invalid_input, "Email attachments exceed the configured record limit.");
        }
        const std::string original_filename = filename.has_value() && !filename->empty()
                                                  ? *filename
                                                  : "attachment-" + std::to_string(records_.size() + 1U) + ".bin";
        const auto digest = sha256(*decoded);
        if (!valid_sha256(digest)) {
            return fail(OperationErrorCode::internal_error, "An email attachment checksum could not be computed.");
        }
        EmailAttachmentRecord record;
        record.attachment_number = records_.size() + 1U;
        record.source = current_source_;
        record.part_number = current_part_number_;
        record.original_filename = original_filename.substr(0U, 4'096U);
        record.content_type = content_type.token.substr(0U, 256U);
        if (!std::all_of(record.content_type.begin(), record.content_type.end(), [](unsigned char byte) {
                return byte >= 0x21U && byte <= 0x7eU;
            })) {
            record.content_type = "application/octet-stream";
        }
        record.transfer_encoding = normalized_transfer.empty() ? "7bit" : normalized_transfer;
        record.size = decoded->size();
        record.sha256 = digest;
        const auto existing = digest_to_record_.find(digest);
        if (existing != digest_to_record_.end()) {
            const auto& first = records_[existing->second - 1U];
            record.output_filename = first.output_filename;
            record.duplicate_of_attachment = existing->second;
            ++duplicate_count_;
        } else {
            record.output_filename = attachment_filename(record.attachment_number, record.original_filename);
            const auto output_path = options_.output_directory / std::filesystem::path(record.output_filename);
            if (!write_new_file(output_path, *decoded, cancellation_)) {
                if (cancellation_.stop_requested()) {
                    return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
                }
                return fail(OperationErrorCode::io_error, "An attachment output could not be created without replacing an existing file.");
            }
            created_files_.push_back(output_path);
            const auto verified = hash_regular_file(output_path, record.size, options_.maximum_attachment_bytes, cancellation_);
            if (std::holds_alternative<OperationError>(verified)) {
                error_ = std::get<OperationError>(verified);
                return false;
            }
            if (std::get<std::string>(verified) != digest) {
                return fail(OperationErrorCode::io_error, "An extracted attachment failed its post-write SHA-256 integrity check.");
            }
            digest_to_record_.emplace(digest, record.attachment_number);
            total_attachment_bytes_ += record.size;
            bytes_written_ += record.size;
            ++unique_count_;
        }
        records_.push_back(std::move(record));
        return true;
    }

    [[nodiscard]] bool parse_multipart(std::string_view body, std::string_view boundary, std::size_t depth,
                                       bool inherited_attachment) {
        const std::string marker = "--" + std::string(boundary);
        std::size_t cursor = 0U;
        std::size_t part_start = std::string_view::npos;
        bool saw_boundary = false;
        bool saw_close = false;
        while (cursor <= body.size()) {
            if (cancellation_.stop_requested()) {
                return fail(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
            }
            const auto newline = body.find('\n', cursor);
            const auto line_end = newline == std::string_view::npos ? body.size() : newline;
            auto line = body.substr(cursor, line_end - cursor);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1U);
            }
            bool closing = false;
            bool matches = line.starts_with(marker);
            if (matches) {
                auto suffix = line.substr(marker.size());
                if (suffix.starts_with("--")) {
                    closing = true;
                    suffix.remove_prefix(2U);
                }
                matches = trim_ascii(suffix).empty();
            }
            if (matches) {
                if (part_start != std::string_view::npos) {
                    auto part = body.substr(part_start, cursor - part_start);
                    if (part.ends_with("\r\n")) {
                        part.remove_suffix(2U);
                    } else if (part.ends_with("\n")) {
                        part.remove_suffix(1U);
                    }
                    ParsedHeaders part_headers;
                    if (!parse_headers(part, options_, cancellation_, part_headers, error_) ||
                        !parse_entity(part_headers, depth + 1U, inherited_attachment)) {
                        return false;
                    }
                } else if (saw_boundary && !closing) {
                    // Empty MIME bodies are legal; parsing them produces no attachments.
                }
                saw_boundary = true;
                if (closing) {
                    saw_close = true;
                    break;
                }
                part_start = newline == std::string_view::npos ? body.size() : newline + 1U;
            }
            if (newline == std::string_view::npos) {
                break;
            }
            cursor = newline + 1U;
        }
        if (!saw_boundary || !saw_close) {
            return fail(OperationErrorCode::invalid_input, "A multipart email is missing a valid opening or closing boundary.");
        }
        return true;
    }

    const EmailAttachmentExtractorOptions& options_;
    std::stop_token cancellation_;
    OperationError error_{OperationErrorCode::internal_error, "Email attachment extraction failed."};
    EmailAttachmentSourceReference current_source_;
    std::size_t current_part_number_{};
    std::size_t parts_scanned_{};
    std::uint64_t decoded_attachment_bytes_{};
    std::uint64_t nested_entity_bytes_{};
    std::uint64_t total_attachment_bytes_{};
    std::uint64_t bytes_written_{};
    std::size_t unique_count_{};
    std::size_t duplicate_count_{};
    std::vector<EmailAttachmentRecord> records_;
    std::vector<std::filesystem::path> created_files_;
    std::map<std::string, std::size_t> digest_to_record_;
    bool committed_{};
};

} // namespace

OperationResult<std::string> serialize_email_attachment_manifest(EmailAttachmentManifest& manifest,
                                                                  std::size_t maximum_bytes) {
    if (maximum_bytes == 0U || maximum_bytes > kEmailAttachmentMaximumManifestBytes) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest output limit is invalid.");
    }
    if (manifest.sha256.empty()) {
        manifest.sha256.assign(64U, '0');
    }
    auto validated = validate_manifest(manifest, kEmailAttachmentMaximumRecords);
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    if (sha256(manifest_json_without_digest(manifest)) != manifest.sha256) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest checksum does not match its contents.");
    }
    try {
        const auto without_digest = manifest_json_without_digest(manifest);
        manifest.sha256 = sha256(without_digest);
        if (!valid_sha256(manifest.sha256)) {
            return failure(OperationErrorCode::internal_error, "The email attachment manifest checksum could not be computed.");
        }
        Json root = Json::parse(without_digest);
        root["manifest_sha256"] = manifest.sha256;
        std::string serialized = root.dump(2);
        serialized.push_back('\n');
        if (serialized.size() > maximum_bytes) {
            return failure(OperationErrorCode::invalid_input, "The email attachment manifest exceeds its configured output limit.");
        }
        return serialized;
    } catch (const std::exception&) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest could not be serialized safely.");
    }
}

OperationResult<EmailAttachmentManifest> parse_email_attachment_manifest(const std::string& json,
                                                                          std::size_t maximum_records,
                                                                          std::size_t maximum_bytes) {
    if (json.empty() || json.size() > maximum_bytes || maximum_bytes == 0U ||
        maximum_bytes > kEmailAttachmentMaximumManifestBytes || maximum_records > kEmailAttachmentMaximumRecords) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest size or limits are invalid.");
    }
    try {
        const auto root = Json::parse(json);
        if (!root.is_object() || root.size() != 6U || !root.contains("format") || !root["format"].is_string() ||
            root["format"].get<std::string>() != kManifestFormat || !root.contains("version") ||
            !root["version"].is_number_unsigned() || root["version"].get<std::uint32_t>() != 1U ||
            !root.contains("unique_attachment_count") || !root["unique_attachment_count"].is_number_unsigned() ||
            !root.contains("unique_bytes_written") || !root["unique_bytes_written"].is_number_unsigned() ||
            !root.contains("attachments") || !root["attachments"].is_array() ||
            !root.contains("manifest_sha256") || !root["manifest_sha256"].is_string()) {
            return failure(OperationErrorCode::invalid_input, "The email attachment manifest structure is invalid.");
        }
        if (root["attachments"].size() > maximum_records) {
            return failure(OperationErrorCode::invalid_input, "The email attachment manifest exceeds its record limit.");
        }
        EmailAttachmentManifest manifest;
        manifest.version = 1U;
        manifest.unique_attachment_count = root["unique_attachment_count"].get<std::size_t>();
        manifest.unique_bytes_written = root["unique_bytes_written"].get<std::uint64_t>();
        manifest.sha256 = root["manifest_sha256"].get<std::string>();
        for (const auto& item : root["attachments"]) {
            if (!item.is_object() || item.size() != 10U || !item.contains("attachment_number") ||
                !item["attachment_number"].is_number_unsigned() || !item.contains("source") ||
                !item["source"].is_object() || item["source"].size() != 4U ||
                !item["source"].contains("filename") || !item["source"]["filename"].is_string() ||
                !item["source"].contains("input_number") || !item["source"]["input_number"].is_number_unsigned() ||
                !item["source"].contains("message_number") || !item["source"]["message_number"].is_number_unsigned() ||
                !item["source"].contains("message_id") || !item["source"]["message_id"].is_string() ||
                !item.contains("part_number") || !item["part_number"].is_number_unsigned() ||
                !item.contains("original_filename") || !item["original_filename"].is_string() ||
                !item.contains("output_filename") || !item["output_filename"].is_string() ||
                !item.contains("content_type") || !item["content_type"].is_string() ||
                !item.contains("transfer_encoding") || !item["transfer_encoding"].is_string() ||
                !item.contains("size") || !item["size"].is_number_unsigned() ||
                !item.contains("sha256") || !item["sha256"].is_string() || !item.contains("duplicate_of_attachment")) {
                return failure(OperationErrorCode::invalid_input, "The email attachment manifest contains a malformed record.");
            }
            EmailAttachmentRecord record;
            record.attachment_number = item["attachment_number"].get<std::size_t>();
            record.source.source_filename = item["source"]["filename"].get<std::string>();
            record.source.input_number = item["source"]["input_number"].get<std::size_t>();
            record.source.message_number = item["source"]["message_number"].get<std::size_t>();
            record.source.message_id = item["source"]["message_id"].get<std::string>();
            record.part_number = item["part_number"].get<std::size_t>();
            record.original_filename = item["original_filename"].get<std::string>();
            record.output_filename = item["output_filename"].get<std::string>();
            record.content_type = item["content_type"].get<std::string>();
            record.transfer_encoding = item["transfer_encoding"].get<std::string>();
            record.size = item["size"].get<std::uint64_t>();
            record.sha256 = item["sha256"].get<std::string>();
            if (!item["duplicate_of_attachment"].is_null()) {
                if (!item["duplicate_of_attachment"].is_number_unsigned()) {
                    return failure(OperationErrorCode::invalid_input, "The email attachment manifest duplicate reference is malformed.");
                }
                record.duplicate_of_attachment = item["duplicate_of_attachment"].get<std::size_t>();
            }
            manifest.attachments.push_back(std::move(record));
        }
        const auto expected_digest = manifest.sha256;
        const auto without_digest = manifest_json_without_digest(manifest);
        if (sha256(without_digest) != expected_digest) {
            return failure(OperationErrorCode::invalid_input, "The email attachment manifest checksum does not match its contents.");
        }
        auto validated = validate_manifest(manifest, maximum_records);
        if (std::holds_alternative<OperationError>(validated)) {
            return std::get<OperationError>(std::move(validated));
        }
        return manifest;
    } catch (const std::exception&) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest is malformed or out of range.");
    }
}

OperationResult<bool> verify_email_attachment_manifest_files(const EmailAttachmentManifest& manifest,
                                                              const std::filesystem::path& output_directory,
                                                              std::uint64_t maximum_file_bytes,
                                                              std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Email attachment integrity verification was cancelled.");
    }
    if (!output_directory_is_safe(output_directory) || maximum_file_bytes == 0U ||
        maximum_file_bytes > kEmailAttachmentMaximumBytes) {
        return failure(OperationErrorCode::invalid_input, "The attachment verification directory or file limit is invalid.");
    }
    auto validated = validate_manifest(manifest, kEmailAttachmentMaximumRecords);
    if (std::holds_alternative<OperationError>(validated)) {
        return std::get<OperationError>(std::move(validated));
    }
    if (sha256(manifest_json_without_digest(manifest)) != manifest.sha256) {
        return failure(OperationErrorCode::invalid_input, "The email attachment manifest checksum does not match its contents.");
    }
    std::set<std::string> checked;
    for (const auto& attachment : manifest.attachments) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Email attachment integrity verification was cancelled.");
        }
        if (!checked.insert(attachment.output_filename).second) {
            continue;
        }
        if (attachment.size > maximum_file_bytes) {
            return failure(OperationErrorCode::invalid_input, "An attachment exceeds the configured integrity verification limit.");
        }
        const auto digest = hash_regular_file(output_directory / attachment.output_filename,
                                              attachment.size, maximum_file_bytes, cancellation);
        if (std::holds_alternative<OperationError>(digest)) {
            return std::get<OperationError>(std::move(digest));
        }
        if (std::get<std::string>(digest) != attachment.sha256) {
            return failure(OperationErrorCode::invalid_input, "An extracted attachment failed its manifest SHA-256 check.");
        }
    }
    return true;
}

OperationResult<EmailAttachmentExtractionReport>
extract_email_attachments(const EmailAttachmentExtractorOptions& options, std::stop_token cancellation) try {
    if (options.input_files.empty() || options.input_files.size() > 10'000U ||
        !output_directory_is_safe(options.output_directory) || !safe_manifest_filename(options.manifest_filename) ||
        options.maximum_total_input_bytes == 0U || options.maximum_total_input_bytes > (4ULL << 30U) ||
        options.maximum_input_file_bytes == 0U || options.maximum_input_file_bytes > kEmailAttachmentMaximumInputFileBytes ||
        options.maximum_messages == 0U || options.maximum_messages > kEmailAttachmentMaximumMessages ||
        options.maximum_mime_parts == 0U || options.maximum_mime_parts > kEmailAttachmentMaximumParts ||
        options.maximum_headers == 0U || options.maximum_headers > kEmailAttachmentMaximumHeaders ||
        options.maximum_header_bytes == 0U || options.maximum_header_bytes > kEmailAttachmentMaximumHeaderBytes ||
        options.maximum_header_line_bytes == 0U || options.maximum_header_line_bytes > kEmailAttachmentMaximumHeaderLineBytes ||
        options.maximum_nesting_depth == 0U || options.maximum_nesting_depth > kEmailAttachmentMaximumDepth ||
        options.maximum_attachment_bytes == 0U || options.maximum_attachment_bytes > kEmailAttachmentMaximumBytes ||
        options.maximum_total_attachment_bytes == 0U || options.maximum_total_attachment_bytes > kEmailAttachmentMaximumBatchBytes ||
        options.maximum_nested_entity_bytes == 0U ||
        options.maximum_nested_entity_bytes > kEmailAttachmentMaximumNestedEntityBytes ||
        options.maximum_total_nested_entity_bytes == 0U ||
        options.maximum_total_nested_entity_bytes > kEmailAttachmentMaximumTotalNestedEntityBytes ||
        options.maximum_records == 0U || options.maximum_records > kEmailAttachmentMaximumRecords ||
        options.maximum_manifest_bytes == 0U || options.maximum_manifest_bytes > kEmailAttachmentMaximumManifestBytes) {
        return failure(OperationErrorCode::invalid_input, "Email attachment extraction paths or resource limits are invalid.");
    }
    const auto manifest_path = options.output_directory / options.manifest_filename;
    std::error_code filesystem_error;
    if (std::filesystem::exists(manifest_path, filesystem_error) || filesystem_error) {
        return failure(OperationErrorCode::io_error, "The email attachment manifest destination already exists or cannot be checked.");
    }

    ExtractionEngine engine{options, cancellation};
    std::uint64_t input_bytes = 0U;
    std::size_t messages_scanned = 0U;
    for (std::size_t input_index = 0U; input_index < options.input_files.size(); ++input_index) {
        const auto& input_path = options.input_files[input_index];
        if (cancellation.stop_requested()) {
            engine.rollback();
            return failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
        }
        auto read_result = read_bounded_file(input_path, options.maximum_input_file_bytes, cancellation);
        if (std::holds_alternative<OperationError>(read_result)) {
            engine.rollback();
            return std::get<OperationError>(std::move(read_result));
        }
        auto bytes = std::get<std::string>(std::move(read_result));
        if (bytes.empty()) {
            engine.rollback();
            return failure(OperationErrorCode::invalid_input, "An email archive is empty.");
        }
        if (bytes.size() > options.maximum_total_input_bytes - std::min(options.maximum_total_input_bytes, input_bytes)) {
            engine.rollback();
            return failure(OperationErrorCode::invalid_input, "The batch of email archives exceeds its total input byte limit.");
        }
        input_bytes += bytes.size();
        const std::string source_name = path_basename_utf8(input_path);
        const auto extension = lower_ascii(path_to_utf8(input_path.extension()));
        const bool explicit_mbox = extension == ".mbox" || extension == ".mbx";
        const bool sniff_mbox = bytes.starts_with("From ");
        if (explicit_mbox || sniff_mbox) {
            OperationError split_error{OperationErrorCode::invalid_input, "The mbox could not be split safely."};
            auto messages = split_mbox(bytes, options.maximum_messages - messages_scanned, split_error, cancellation);
            if (!messages.has_value()) {
                engine.rollback();
                return split_error;
            }
            for (const auto& message : *messages) {
                if (messages_scanned >= options.maximum_messages) {
                    engine.rollback();
                    return failure(OperationErrorCode::invalid_input, "The email batch exceeds its configured message limit.");
                }
                ParsedHeaders headers;
                OperationError header_error{OperationErrorCode::invalid_input, "An mbox message header is malformed."};
                if (!parse_headers(message.bytes, options, cancellation, headers, header_error)) {
                    engine.rollback();
                    return header_error;
                }
                std::string normalized(message.bytes.substr(0U, message.bytes.size() - headers.body.size()));
                auto restored_body = restore_mboxrd_body(headers.body, cancellation);
                if (!restored_body.has_value()) {
                    engine.rollback();
                    return failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
                }
                normalized.append(*restored_body);
                if (!engine.parse_message(normalized, source_name, input_index + 1U, message.number)) {
                    engine.rollback();
                    return engine.error();
                }
                ++messages_scanned;
            }
        } else {
            if (messages_scanned >= options.maximum_messages) {
                engine.rollback();
                return failure(OperationErrorCode::invalid_input, "The email batch exceeds its configured message limit.");
            }
            if (!engine.parse_message(bytes, source_name, input_index + 1U, 1U)) {
                engine.rollback();
                return engine.error();
            }
            ++messages_scanned;
        }
    }

    EmailAttachmentManifest manifest;
    manifest.attachments = engine.records();
    manifest.unique_attachment_count = engine.unique_count();
    manifest.unique_bytes_written = engine.bytes_written();
    auto serialized = serialize_email_attachment_manifest(manifest, options.maximum_manifest_bytes);
    if (std::holds_alternative<OperationError>(serialized)) {
        engine.rollback();
        return std::get<OperationError>(std::move(serialized));
    }
    const auto manifest_text = std::get<std::string>(std::move(serialized));
    const auto manifest_bytes = std::span<const unsigned char>{reinterpret_cast<const unsigned char*>(manifest_text.data()),
                                                               manifest_text.size()};
    if (!write_new_file(manifest_path, manifest_bytes, cancellation)) {
        engine.rollback();
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Email attachment extraction was cancelled.");
        }
        return failure(OperationErrorCode::io_error, "The attachment manifest could not be created without replacing an existing file.");
    }
    engine.track_output(manifest_path);
    // Manifest is added after attachment outputs so no rollback path can remove an unrelated file.
    auto verified = verify_email_attachment_manifest_files(manifest, options.output_directory,
                                                            options.maximum_attachment_bytes, cancellation);
    if (std::holds_alternative<OperationError>(verified) || !std::get<bool>(verified)) {
        engine.rollback();
        if (std::holds_alternative<OperationError>(verified)) {
            return std::get<OperationError>(std::move(verified));
        }
        return failure(OperationErrorCode::io_error, "The extracted attachment files failed final integrity verification.");
    }
    EmailAttachmentExtractionReport report;
    report.manifest = std::move(manifest);
    report.manifest_path = manifest_path;
    report.messages_scanned = messages_scanned;
    report.unique_attachments_written = engine.unique_count();
    report.duplicate_attachments = engine.duplicate_count();
    engine.commit();
    return report;
} catch (const std::exception&) {
    return failure(OperationErrorCode::internal_error, "Email attachment extraction could not complete safely.");
}

} // namespace nudglet::diagnostics
