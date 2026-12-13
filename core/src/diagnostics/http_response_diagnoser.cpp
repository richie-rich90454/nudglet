// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/http_response_diagnoser.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Header {
    std::string name;
    std::string value;
};

struct ParsedMessage {
    std::string version;
    std::string method;
    std::optional<int> status;
    std::vector<Header> headers;
    std::size_t header_line_count{};
    std::string_view body;
};

[[nodiscard]] bool is_token_character(unsigned char ch) noexcept {
    if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
        return true;
    }
    switch (ch) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool is_token(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char ch) {
               return is_token_character(ch);
           });
}

[[nodiscard]] char ascii_lower(char ch) noexcept {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(),
                   [](char ch) { return ascii_lower(ch); });
    return result;
}

[[nodiscard]] std::string upper_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - ('a' - 'A') : ch);
    });
    return result;
}

[[nodiscard]] std::string_view trim_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool contains_forbidden_field_byte(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch < 0x20U && ch != '\t') || ch == 0x7FU || ch == '\r' || ch == '\n';
    });
}

[[nodiscard]] OperationError invalid_message(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

void add_finding(HttpResponseDiagnoserReport& report, HttpResponseFinding finding) {
    ++report.finding_count;
    if (report.findings.size() < kHttpResponseDiagnoserMaximumFindings) {
        if (!finding.status_code.has_value()) {
            finding.status_code = report.response_status;
        }
        report.findings.emplace_back(std::move(finding));
    } else {
        report.findings_truncated = true;
    }
}

void add_finding(HttpResponseDiagnoserReport& report, HttpResponseFindingKind kind,
                 HttpResponseFindingSeverity severity, std::string detail,
                 std::optional<std::string> header_name = std::nullopt) {
    HttpResponseFinding finding;
    finding.kind = kind;
    finding.severity = severity;
    finding.detail = std::move(detail);
    finding.header_name = std::move(header_name);
    add_finding(report, std::move(finding));
}

[[nodiscard]] OperationResult<ParsedMessage> parse_message(std::string_view message, bool response,
                                                           HttpResponseDiagnoserReport& report,
                                                           std::stop_token cancellation) {
    if (message.empty()) {
        return invalid_message(response ? "Supply an HTTP response message." :
                                           "The supplied HTTP request message is empty.");
    }
    if (message.size() > kHttpResponseDiagnoserMaximumMessageBytes) {
        return invalid_message("An HTTP message exceeds the 2 MiB processing limit.");
    }
    const auto separator = message.find("\r\n\r\n");
    if (separator == std::string_view::npos) {
        return invalid_message("An HTTP message must contain a CRLF header/body separator.");
    }
    if (separator + 4U > kHttpResponseDiagnoserMaximumHeaderBytes) {
        return invalid_message("An HTTP message header block exceeds the 64 KiB limit.");
    }
    const auto body = message.substr(separator + 4U);
    if (body.size() > kHttpResponseDiagnoserMaximumBodyBytes) {
        return invalid_message("An HTTP message body exceeds the 1 MiB processing limit.");
    }

    ParsedMessage parsed;
    parsed.body = body;
    auto header_block = message.substr(0U, separator);
    const auto first_end = header_block.find("\r\n");
    const auto status_or_request_line = header_block.substr(0U, first_end);
    if (status_or_request_line.size() > kHttpResponseDiagnoserMaximumLineBytes) {
        return invalid_message("An HTTP start line exceeds the 8 KiB line limit.");
    }
    if (status_or_request_line.find_first_of("\r\n") != std::string_view::npos) {
        return invalid_message("HTTP lines must use CRLF line endings.");
    }

    if (response) {
        if (status_or_request_line.starts_with("HTTP/2") || status_or_request_line.starts_with("HTTP/3")) {
            return invalid_message("Only HTTP/1.0 and HTTP/1.1 response messages are accepted.");
        }
        if (status_or_request_line.size() < 12U || !status_or_request_line.starts_with("HTTP/1.")) {
            return invalid_message("The response start line is not a valid HTTP/1.x status line.");
        }
        if (status_or_request_line[7] != '0' && status_or_request_line[7] != '1') {
            return invalid_message("Only HTTP/1.0 and HTTP/1.1 response messages are accepted.");
        }
        parsed.version.assign(status_or_request_line.substr(0U, 8U));
        if (status_or_request_line[8] != ' ') {
            return invalid_message("The response status line has an invalid status separator.");
        }
        const auto status_field = status_or_request_line.substr(9U, 3U);
        if (status_field.size() != 3U || !std::all_of(status_field.begin(), status_field.end(),
                                                      [](unsigned char ch) { return ch >= '0' && ch <= '9'; })) {
            return invalid_message("The response status line must contain a three-digit status code.");
        }
        if (status_or_request_line.size() > 12U && status_or_request_line[12] != ' ') {
            return invalid_message("The response status line has malformed reason-phrase spacing.");
        }
        if (status_or_request_line.size() > 13U &&
            contains_forbidden_field_byte(status_or_request_line.substr(13U))) {
            return invalid_message("The response status reason phrase contains an invalid control byte.");
        }
        const auto status = (status_field[0] - '0') * 100 + (status_field[1] - '0') * 10 +
                            (status_field[2] - '0');
        if (status < 100 || status > 599) {
            return invalid_message("The response status code is outside the valid 100–599 range.");
        }
        parsed.status = status;
        report.response_status = status;
        report.response_version = parsed.version;
    } else {
        if (status_or_request_line.starts_with("HTTP/2") || status_or_request_line.starts_with("HTTP/3")) {
            return invalid_message("Only HTTP/1.0 and HTTP/1.1 request messages are accepted.");
        }
        const auto first_space = status_or_request_line.find(' ');
        const auto second_space = first_space == std::string_view::npos
                                      ? std::string_view::npos
                                      : status_or_request_line.find(' ', first_space + 1U);
        if (first_space == std::string_view::npos || second_space == std::string_view::npos ||
            status_or_request_line.find(' ', second_space + 1U) != std::string_view::npos) {
            return invalid_message("The request start line must contain method, target, and HTTP/1.x version.");
        }
        const auto method = status_or_request_line.substr(0U, first_space);
        const auto target = status_or_request_line.substr(first_space + 1U, second_space - first_space - 1U);
        const auto version = status_or_request_line.substr(second_space + 1U);
        if (!is_token(method) || target.empty() || target.find('#') != std::string_view::npos ||
            target.find('\\') != std::string_view::npos ||
            std::any_of(target.begin(), target.end(), [](unsigned char ch) { return ch <= 0x20U || ch >= 0x7FU; })) {
            return invalid_message("The request start line contains an invalid method or target.");
        }
        if (version != "HTTP/1.0" && version != "HTTP/1.1") {
            return invalid_message("Only HTTP/1.0 and HTTP/1.1 request messages are accepted.");
        }
        parsed.method = upper_ascii(method);
        parsed.version.assign(version);
        report.request_method = parsed.method;
    }

    auto offset = first_end == std::string_view::npos ? header_block.size() : first_end + 2U;
    std::size_t header_lines = 0U;
    while (offset < header_block.size()) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
        }
        const auto line_end = header_block.find("\r\n", offset);
        const auto end = line_end == std::string_view::npos ? header_block.size() : line_end;
        const auto line = header_block.substr(offset, end - offset);
        ++parsed.header_line_count;
        if (line.size() > kHttpResponseDiagnoserMaximumLineBytes) {
            return invalid_message("An HTTP header line exceeds the 8 KiB line limit.");
        }
        if (line.empty()) {
            return invalid_message("The HTTP header block contains an unexpected empty line.");
        }
        if (++header_lines > kHttpResponseDiagnoserMaximumHeaders) {
            return invalid_message("An HTTP message exceeds the 256-header limit.");
        }
        if (line.front() == ' ' || line.front() == '\t') {
            add_finding(report, HttpResponseFindingKind::malformed_header,
                        HttpResponseFindingSeverity::warning,
                        response ? "A response header uses obsolete folded-line syntax and was ignored."
                                 : "A request header uses obsolete folded-line syntax and was ignored.");
        } else {
            const auto colon = line.find(':');
            const auto name = colon == std::string_view::npos ? std::string_view{} : line.substr(0U, colon);
            const auto raw_value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1U);
            if (colon == std::string_view::npos || !is_token(name) || contains_forbidden_field_byte(raw_value)) {
                add_finding(report, HttpResponseFindingKind::malformed_header,
                            HttpResponseFindingSeverity::warning,
                            response ? "A response header has invalid syntax and was ignored."
                                     : "A request header has invalid syntax and was ignored.");
            } else {
                parsed.headers.push_back(Header{lower_ascii(name), std::string(trim_ows(raw_value))});
            }
        }
        if (line_end == std::string_view::npos) {
            break;
        }
        offset = line_end + 2U;
    }
    return parsed;
}

[[nodiscard]] std::map<std::string, std::vector<std::string>> collect_headers(const ParsedMessage& message) {
    std::map<std::string, std::vector<std::string>> result;
    for (const auto& header : message.headers) {
        result[header.name].push_back(header.value);
    }
    return result;
}

[[nodiscard]] std::optional<std::string_view> single_header(
    const std::map<std::string, std::vector<std::string>>& headers, std::string_view name) {
    const auto found = headers.find(std::string(name));
    if (found == headers.end() || found->second.size() != 1U) {
        return std::nullopt;
    }
    return found->second.front();
}

[[nodiscard]] bool is_repeatable_header(std::string_view name) noexcept {
    return name == "set-cookie" || name == "www-authenticate" || name == "proxy-authenticate" ||
           name == "warning";
}

[[nodiscard]] bool is_list_header(std::string_view name) noexcept {
    static constexpr std::array<std::string_view, 18> names{
        "accept", "accept-encoding", "accept-language", "allow", "cache-control", "connection",
        "content-encoding", "if-match", "if-none-match", "link", "pragma", "te", "trailer",
        "transfer-encoding", "upgrade", "vary", "access-control-allow-headers", "access-control-allow-methods"};
    return std::find(names.begin(), names.end(), name) != names.end();
}

void inspect_duplicates(const std::map<std::string, std::vector<std::string>>& headers,
                        HttpResponseDiagnoserReport& report, bool response) {
    for (const auto& [name, values] : headers) {
        if (values.size() < 2U || is_repeatable_header(name) || (response && is_list_header(name))) {
            continue;
        }
        const bool conflicting = std::any_of(values.begin() + 1, values.end(),
                                             [&values](const auto& value) { return value != values.front(); });
        add_finding(report,
                    conflicting ? HttpResponseFindingKind::inconsistent_header
                                : HttpResponseFindingKind::duplicate_header,
                    conflicting ? HttpResponseFindingSeverity::error : HttpResponseFindingSeverity::warning,
                    conflicting ? "Repeated header fields contain conflicting values."
                                : "A single-value header is repeated.",
                    name);
    }
}

[[nodiscard]] bool parse_decimal_size(std::string_view value, std::size_t& parsed) noexcept {
    if (value.empty() || !std::all_of(value.begin(), value.end(),
                                      [](unsigned char ch) { return ch >= '0' && ch <= '9'; })) {
        return false;
    }
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    return result.ec == std::errc{} && result.ptr == value.data() + value.size();
}

[[nodiscard]] std::vector<std::string> comma_tokens(std::string_view value) {
    std::vector<std::string> result;
    std::size_t start = 0U;
    while (start <= value.size()) {
        const auto comma = value.find(',', start);
        const auto end = comma == std::string_view::npos ? value.size() : comma;
        auto token = trim_ows(value.substr(start, end - start));
        if (!token.empty()) {
            result.emplace_back(lower_ascii(token));
        } else {
            result.emplace_back();
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1U;
    }
    return result;
}

[[nodiscard]] std::optional<std::string_view> first_value(
    const std::map<std::string, std::vector<std::string>>& headers, std::string_view name) {
    const auto found = headers.find(std::string(name));
    if (found == headers.end() || found->second.empty()) {
        return std::nullopt;
    }
    return found->second.front();
}

[[nodiscard]] std::optional<std::string> combined_values(
    const std::map<std::string, std::vector<std::string>>& headers, std::string_view name) {
    const auto found = headers.find(std::string(name));
    if (found == headers.end() || found->second.empty()) {
        return std::nullopt;
    }
    std::string result;
    bool first = true;
    for (const auto& value : found->second) {
        if (!first) {
            result.push_back(',');
        }
        result += value;
        first = false;
    }
    return result;
}

[[nodiscard]] bool starts_with_ascii_case_insensitive(std::string_view value,
                                                      std::string_view prefix) noexcept {
    if (value.size() < prefix.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < prefix.size(); ++index) {
        if (ascii_lower(value[index]) != ascii_lower(prefix[index])) {
            return false;
        }
    }
    return true;
}

enum class BodySignature { unknown, png, jpeg, gif, pdf, zip, gzip, zlib_deflate, zstd, html, json, xml };

[[nodiscard]] BodySignature sniff_body(std::string_view body) noexcept {
    if (body.size() >= 8U && static_cast<unsigned char>(body[0]) == 0x89U && body.substr(1U, 3U) == "PNG" &&
        body[4] == '\r' && body[5] == '\n' && static_cast<unsigned char>(body[6]) == 0x1AU && body[7] == '\n') {
        return BodySignature::png;
    }
    if (body.size() >= 3U && static_cast<unsigned char>(body[0]) == 0xFFU &&
        static_cast<unsigned char>(body[1]) == 0xD8U && static_cast<unsigned char>(body[2]) == 0xFFU) {
        return BodySignature::jpeg;
    }
    if (body.starts_with("GIF87a") || body.starts_with("GIF89a")) {
        return BodySignature::gif;
    }
    if (body.starts_with("%PDF-")) {
        return BodySignature::pdf;
    }
    if (body.size() >= 4U && body.substr(0U, 4U) == "PK\x03\x04") {
        return BodySignature::zip;
    }
    if (body.size() >= 2U && static_cast<unsigned char>(body[0]) == 0x1FU &&
        static_cast<unsigned char>(body[1]) == 0x8BU) {
        return BodySignature::gzip;
    }
    if (body.size() >= 2U) {
        const auto cmf = static_cast<unsigned char>(body[0]);
        const auto flg = static_cast<unsigned char>(body[1]);
        if ((cmf & 0x0FU) == 8U && (cmf >> 4U) <= 7U &&
            ((static_cast<unsigned>(cmf) << 8U) + static_cast<unsigned>(flg)) % 31U == 0U) {
            return BodySignature::zlib_deflate;
        }
    }
    if (body.size() >= 4U && static_cast<unsigned char>(body[0]) == 0x28U &&
        static_cast<unsigned char>(body[1]) == 0xB5U && static_cast<unsigned char>(body[2]) == 0x2FU &&
        static_cast<unsigned char>(body[3]) == 0xFDU) {
        return BodySignature::zstd;
    }
    auto text = body;
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' ||
                             text.front() == '\n')) {
        text.remove_prefix(1U);
    }
    if (starts_with_ascii_case_insensitive(text, "<!doctype html") ||
        starts_with_ascii_case_insensitive(text, "<html")) {
        return BodySignature::html;
    }
    if (!text.empty() && (text.front() == '{' || text.front() == '[')) {
        return BodySignature::json;
    }
    if (starts_with_ascii_case_insensitive(text, "<?xml")) {
        return BodySignature::xml;
    }
    return BodySignature::unknown;
}

[[nodiscard]] bool content_type_matches(BodySignature signature, std::string_view media_type) noexcept {
    switch (signature) {
    case BodySignature::png:
        return media_type == "image/png" || media_type == "application/octet-stream";
    case BodySignature::jpeg:
        return media_type == "image/jpeg" || media_type == "image/jpg" || media_type == "application/octet-stream";
    case BodySignature::gif:
        return media_type == "image/gif" || media_type == "application/octet-stream";
    case BodySignature::pdf:
        return media_type == "application/pdf" || media_type == "application/octet-stream";
    case BodySignature::zip:
        return media_type == "application/zip" || media_type == "application/x-zip-compressed" ||
               media_type == "application/octet-stream";
    case BodySignature::gzip:
        return media_type == "application/gzip" || media_type == "application/x-gzip" ||
               media_type == "application/octet-stream";
    case BodySignature::zlib_deflate:
    case BodySignature::zstd:
        return true; // Content-Type describes the representation after content decoding.
    case BodySignature::html:
        return media_type == "text/html" || media_type == "application/xhtml+xml" || media_type == "text/plain";
    case BodySignature::json:
        return media_type == "application/json" || media_type == "text/plain" ||
               media_type == "text/javascript" || media_type == "application/javascript" ||
               (media_type.size() > 5U && media_type.ends_with("+json")) ||
               (media_type != "text/html" && media_type != "application/xhtml+xml" &&
                media_type != "text/xml" && media_type != "application/xml" &&
                !media_type.starts_with("image/") && !media_type.starts_with("audio/") &&
                !media_type.starts_with("video/") && media_type != "application/pdf" &&
                media_type != "application/zip" && media_type != "application/gzip" &&
                media_type != "application/x-gzip");
    case BodySignature::xml:
        return media_type == "application/xml" || media_type == "text/xml" || media_type == "text/plain" ||
               (media_type.size() > 4U && media_type.ends_with("+xml")) ||
               (media_type != "text/html" && media_type != "application/xhtml+xml" &&
                media_type != "application/json" && !media_type.starts_with("image/") &&
                !media_type.starts_with("audio/") && !media_type.starts_with("video/") &&
                media_type != "application/pdf" && media_type != "application/zip" &&
                media_type != "application/gzip" && media_type != "application/x-gzip");
    case BodySignature::unknown:
        return true;
    }
    return true;
}

[[nodiscard]] std::string_view signature_name(BodySignature signature) noexcept {
    switch (signature) {
    case BodySignature::png: return "PNG image";
    case BodySignature::jpeg: return "JPEG image";
    case BodySignature::gif: return "GIF image";
    case BodySignature::pdf: return "PDF document";
    case BodySignature::zip: return "ZIP archive";
    case BodySignature::gzip: return "gzip-compressed data";
    case BodySignature::zlib_deflate: return "zlib-wrapped deflate data";
    case BodySignature::zstd: return "zstd-compressed data";
    case BodySignature::html: return "HTML document";
    case BodySignature::json: return "JSON-like text";
    case BodySignature::xml: return "XML document";
    case BodySignature::unknown: return "unknown data";
    }
    return "unknown data";
}

[[nodiscard]] std::size_t count_path_segments(std::string_view path) noexcept {
    std::size_t count = 0U;
    bool in_segment = false;
    for (const char ch : path) {
        if (ch == '/') {
            in_segment = false;
        } else if (!in_segment) {
            in_segment = true;
            ++count;
        }
    }
    return count;
}

[[nodiscard]] bool valid_scheme(std::string_view value) noexcept {
    if (value.empty() || !((value.front() >= 'A' && value.front() <= 'Z') ||
                           (value.front() >= 'a' && value.front() <= 'z'))) {
        return false;
    }
    return std::all_of(value.begin() + 1, value.end(), [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
               ch == '+' || ch == '-' || ch == '.';
    });
}

[[nodiscard]] bool is_uri_reference_character(unsigned char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
           ch == '-' || ch == '.' || ch == '_' || ch == '~' || ch == ':' || ch == '/' || ch == '?' ||
           ch == '#' || ch == '[' || ch == ']' || ch == '@' || ch == '!' || ch == '$' || ch == '&' ||
           ch == '\'' || ch == '(' || ch == ')' || ch == '*' || ch == '+' || ch == ',' || ch == ';' ||
           ch == '=' || ch == '%';
}

[[nodiscard]] bool is_hex_digit(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

[[nodiscard]] std::optional<HttpResponseSafeLocation> summarize_location(std::string_view raw) {
    const auto value = trim_ows(raw);
    if (value.empty() || value.size() > 4U * 1'024U ||
        std::any_of(value.begin(), value.end(), [](unsigned char ch) {
            return !is_uri_reference_character(ch);
        })) {
        return std::nullopt;
    }
    const auto first_fragment = value.find('#');
    if (first_fragment != std::string_view::npos && value.find('#', first_fragment + 1U) != std::string_view::npos) {
        return std::nullopt;
    }
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (value[index] == '%') {
            if (index + 2U >= value.size() || !is_hex_digit(value[index + 1U]) || !is_hex_digit(value[index + 2U])) {
                return std::nullopt;
            }
            index += 2U;
        }
    }
    HttpResponseSafeLocation summary;
    const auto fragment = value.find('#');
    summary.has_fragment = fragment != std::string_view::npos;
    const auto before_fragment = value.substr(0U, fragment);
    const auto query = before_fragment.find('?');
    summary.has_query = query != std::string_view::npos;
    const auto target = before_fragment.substr(0U, query);
    std::string_view remainder = target;

    const auto colon = target.find(':');
    const auto first_delimiter = target.find_first_of("/?");
    if (colon != std::string_view::npos && (first_delimiter == std::string_view::npos || colon < first_delimiter)) {
        const auto scheme = target.substr(0U, colon);
        if (!valid_scheme(scheme)) {
            return std::nullopt;
        }
        summary.absolute = true;
        summary.scheme = lower_ascii(scheme);
        remainder = target.substr(colon + 1U);
    }

    if (remainder.starts_with("//")) {
        summary.absolute = true;
        remainder.remove_prefix(2U);
        const auto authority_end = remainder.find('/');
        auto authority = remainder.substr(0U, authority_end);
        if (authority.empty()) {
            return std::nullopt;
        }
        if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
            authority.remove_prefix(at + 1U);
        }
        if (authority.empty()) {
            return std::nullopt;
        }
        std::string_view host = authority;
        std::optional<std::string_view> port_text;
        if (host.front() == '[') {
            const auto close = host.find(']');
            if (close == std::string_view::npos) {
                return std::nullopt;
            }
            const auto ipv6 = host.substr(1U, close - 1U);
            if (ipv6.empty()) {
                return std::nullopt;
            }
            summary.host = "[" + lower_ascii(ipv6) + "]";
            const auto suffix = host.substr(close + 1U);
            if (!suffix.empty()) {
                if (!suffix.starts_with(':')) {
                    return std::nullopt;
                }
                port_text = suffix.substr(1U);
            }
        } else {
            const auto port_colon = host.rfind(':');
            if (port_colon != std::string_view::npos) {
                if (host.find(':') != port_colon) {
                    return std::nullopt;
                }
                port_text = host.substr(port_colon + 1U);
                host = host.substr(0U, port_colon);
            }
            if (host.empty() || host.find_first_of("@[]") != std::string_view::npos) {
                return std::nullopt;
            }
            summary.host = lower_ascii(host);
        }
        if (port_text.has_value()) {
            unsigned port = 0U;
            const auto parsed = std::from_chars(port_text->data(), port_text->data() + port_text->size(), port);
            if (port_text->empty() || parsed.ec != std::errc{} || parsed.ptr != port_text->data() + port_text->size() ||
                port == 0U || port > 65535U) {
                return std::nullopt;
            }
            summary.port = static_cast<std::uint16_t>(port);
        }
        remainder = authority_end == std::string_view::npos ? std::string_view{} : remainder.substr(authority_end);
    }
    summary.path_segment_count = count_path_segments(remainder);
    return summary;
}

[[nodiscard]] std::string media_type_of(std::string_view value) {
    value = trim_ows(value);
    const auto semicolon = value.find(';');
    auto media_type = trim_ows(value.substr(0U, semicolon));
    return lower_ascii(media_type);
}

void inspect_content_type(const ParsedMessage& response,
                          const std::map<std::string, std::vector<std::string>>& headers,
                          HttpResponseDiagnoserReport& report) {
    if (response.body.empty()) {
        return;
    }
    const auto type = single_header(headers, "content-type");
    if (!type.has_value()) {
        return;
    }
    const auto media_type = media_type_of(*type);
    const auto slash = media_type.find('/');
    if (slash == std::string::npos || media_type.find('/', slash + 1U) != std::string::npos ||
        !is_token(std::string_view(media_type).substr(0U, slash)) ||
        !is_token(std::string_view(media_type).substr(slash + 1U))) {
        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                    HttpResponseFindingSeverity::warning,
                    "Content-Type does not contain a valid media type token pair.", "content-type");
        return;
    }
    const auto signature = sniff_body(response.body);
    if (const auto encoding = combined_values(headers, "content-encoding"); encoding.has_value()) {
        const auto codings = comma_tokens(*encoding);
        if (!codings.empty() &&
            ((signature == BodySignature::gzip && codings.back() == "gzip") ||
             (signature == BodySignature::zlib_deflate && codings.back() == "deflate") ||
             (signature == BodySignature::zstd && codings.back() == "zstd"))) {
            return; // Content-Type describes the representation after decoding.
        }
    }
    if (signature != BodySignature::unknown && !content_type_matches(signature, media_type)) {
        add_finding(report, HttpResponseFindingKind::content_type_body_mismatch,
                    HttpResponseFindingSeverity::warning,
                    "The declared media type conflicts with a conservative body signature (" +
                        std::string(signature_name(signature)) + ").",
                    "content-type");
    }
}

void inspect_content_encoding(const ParsedMessage& response,
                              const std::map<std::string, std::vector<std::string>>& headers,
                              HttpResponseDiagnoserReport& report) {
    const auto encoding = combined_values(headers, "content-encoding");
    const auto signature = sniff_body(response.body);
    if (!encoding.has_value()) {
        const auto type = single_header(headers, "content-type");
        const auto media_type = type.has_value() ? media_type_of(*type) : std::string{};
        const bool gzip_file_type = media_type == "application/gzip" || media_type == "application/x-gzip";
        if ((signature == BodySignature::gzip && !gzip_file_type && media_type != "application/octet-stream") ||
            ((signature == BodySignature::zlib_deflate || signature == BodySignature::zstd) &&
             media_type != "application/octet-stream")) {
            add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                        HttpResponseFindingSeverity::warning,
                        "The body has a recognizable compressed-data signature but no matching Content-Encoding was supplied.",
                        "content-encoding");
        }
        return;
    }
    const auto codings = comma_tokens(*encoding);
    if (codings.empty() || std::any_of(codings.begin(), codings.end(), [](const auto& coding) {
            return coding.empty() || !is_token(coding);
        })) {
        add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                    HttpResponseFindingSeverity::warning,
                    "Content-Encoding contains an empty or malformed coding token.", "content-encoding");
        return;
    }
    if (codings.back() == "gzip" && (response.body.empty() || signature != BodySignature::gzip)) {
        add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                    HttpResponseFindingSeverity::warning,
                    "The final gzip content coding is not supported by the supplied body signature.",
                    "content-encoding");
    } else if (codings.back() == "deflate" && (response.body.empty() || signature != BodySignature::zlib_deflate)) {
        add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                    HttpResponseFindingSeverity::warning,
                    "The final deflate content coding is not supported by a conservative zlib body signature.",
                    "content-encoding");
    } else if (codings.back() == "zstd" && (response.body.empty() || signature != BodySignature::zstd)) {
        add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                    HttpResponseFindingSeverity::warning,
                    "The final zstd content coding is not supported by the supplied body signature.",
                    "content-encoding");
    } else if ((codings.back() == "identity" &&
                (signature == BodySignature::gzip || signature == BodySignature::zlib_deflate ||
                 signature == BodySignature::zstd)) ||
               (signature == BodySignature::gzip && codings.back() != "gzip") ||
               (signature == BodySignature::zlib_deflate && codings.back() != "deflate") ||
               (signature == BodySignature::zstd && codings.back() != "zstd")) {
        add_finding(report, HttpResponseFindingKind::content_encoding_inconsistent,
                    HttpResponseFindingSeverity::warning,
                    "The supplied content coding conflicts with a gzip body signature.", "content-encoding");
    }
}

void inspect_redirect(const ParsedMessage& response,
                      const std::map<std::string, std::vector<std::string>>& headers,
                      HttpResponseDiagnoserReport& report) {
    const auto status = response.status.value_or(0);
    const bool redirect = status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    const bool redirect_target = redirect || status == 300 || status == 305;
    const auto location = single_header(headers, "location");
    if (redirect && !location.has_value()) {
        add_finding(report, HttpResponseFindingKind::redirect_missing_location,
                    HttpResponseFindingSeverity::warning,
                    "A redirect status has no usable single Location header.", "location");
        return;
    }
    if (!location.has_value()) {
        return;
    }
    const auto summary = summarize_location(*location);
    if (!summary.has_value()) {
        add_finding(report, HttpResponseFindingKind::invalid_location, HttpResponseFindingSeverity::warning,
                    "Location is not a safe, valid URI reference and was not retained.", "location");
        return;
    }
    if (redirect_target) {
        HttpResponseFinding finding;
        finding.kind = HttpResponseFindingKind::redirect_target;
        finding.severity = HttpResponseFindingSeverity::information;
        finding.header_name = "location";
        finding.detail = "The redirect target is summarized without retaining its path or query values.";
        finding.safe_location = *summary;
        add_finding(report, std::move(finding));
    } else {
        HttpResponseFinding finding;
        finding.kind = HttpResponseFindingKind::location_without_redirect;
        finding.severity = HttpResponseFindingSeverity::information;
        finding.header_name = "location";
        finding.detail = status == 201 || status == 304
                             ? "Location identifies a resource for this status and is not treated as a redirect."
                             : "Location is present on a status not normally followed as a redirect.";
        finding.safe_location = *summary;
        add_finding(report, std::move(finding));
    }
}

[[nodiscard]] std::optional<std::string> normalize_origin(std::string_view origin) {
    if (origin.empty() || origin.size() > 2U * 1'024U || contains_forbidden_field_byte(origin) ||
        origin.find_first_of(" \t\r\n") != std::string_view::npos) {
        return std::nullopt;
    }
    if (origin == "null") {
        return std::string("null");
    }
    const auto colon = origin.find("://");
    if (colon == std::string_view::npos || colon == 0U) {
        return std::nullopt;
    }
    const auto scheme = origin.substr(0U, colon);
    if (!valid_scheme(scheme)) {
        return std::nullopt;
    }
    const auto authority = origin.substr(colon + 3U);
    if (authority.empty() || authority.find_first_of("/?#@") != std::string_view::npos ||
        std::any_of(authority.begin(), authority.end(), [](unsigned char ch) { return ch <= 0x20U || ch >= 0x7FU; })) {
        return std::nullopt;
    }
    const auto normalized_scheme = lower_ascii(scheme);
    std::string_view host = authority;
    std::optional<std::string_view> port_text;
    if (host.front() == '[') {
        const auto closing_bracket = host.find(']');
        if (closing_bracket == std::string_view::npos || closing_bracket == 1U) {
            return std::nullopt;
        }
        const auto address = host.substr(1U, closing_bracket - 1U);
        if (!std::all_of(address.begin(), address.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F') ||
                       ch == ':' || ch == '.';
            })) {
            return std::nullopt;
        }
        const auto suffix = host.substr(closing_bracket + 1U);
        if (!suffix.empty()) {
            if (!suffix.starts_with(':')) {
                return std::nullopt;
            }
            port_text = suffix.substr(1U);
        }
        host = host.substr(0U, closing_bracket + 1U);
    } else if (const auto port_colon = authority.rfind(':'); port_colon != std::string_view::npos) {
        if (authority.find(':') != port_colon) {
            return std::nullopt;
        }
        host = authority.substr(0U, port_colon);
        port_text = authority.substr(port_colon + 1U);
    }
    if (host.empty()) {
        return std::nullopt;
    }
    if (host.front() != '[' && !std::all_of(host.begin(), host.end(), [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                   (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
        })) {
        return std::nullopt;
    }
    std::string normalized_authority = lower_ascii(host);
    if (port_text.has_value()) {
        unsigned port = 0U;
        const auto parsed = std::from_chars(port_text->data(), port_text->data() + port_text->size(), port);
        if (port_text->empty() || parsed.ec != std::errc{} || parsed.ptr != port_text->data() + port_text->size() ||
            port == 0U || port > 65535U) {
            return std::nullopt;
        }
        const bool default_port = (normalized_scheme == "http" && port == 80U) ||
                                  (normalized_scheme == "https" && port == 443U);
        if (!default_port) {
            normalized_authority += ':' + std::to_string(port);
        }
    }
    return normalized_scheme + "://" + normalized_authority;
}

void inspect_cors(const ParsedMessage* request,
                  const std::map<std::string, std::vector<std::string>>& request_headers,
                  const std::map<std::string, std::vector<std::string>>& response_headers,
                  const HttpResponseDiagnoserOptions& options,
                  HttpResponseDiagnoserReport& report) {
    HttpResponseCorsRequest context;
    bool has_context = false;
    if (options.cors_request.has_value()) {
        context = *options.cors_request;
        has_context = true;
    }
    if (request != nullptr) {
        if (context.origin.empty()) {
            if (const auto origin = single_header(request_headers, "origin"); origin.has_value()) {
                context.origin = std::string(*origin);
                has_context = true;
            }
        }
        if (!context.method.has_value()) {
            if (const auto method = single_header(request_headers, "access-control-request-method");
                request->method == "OPTIONS" && method.has_value()) {
                context.method = upper_ascii(trim_ows(*method));
                context.preflight = true;
            } else {
                context.method = request->method;
                if (!context.preflight.has_value()) {
                    context.preflight = false;
                }
            }
        }
        if (context.headers.empty()) {
            if (const auto headers = combined_values(request_headers, "access-control-request-headers");
                headers.has_value()) {
                for (auto& header : comma_tokens(*headers)) {
                    if (!header.empty()) {
                        context.headers.emplace_back(std::move(header));
                    }
                }
            }
        }
        has_context = has_context || !context.origin.empty();
    }
    if (!has_context) {
        return;
    }
    if (context.origin.empty()) {
        return;
    }
    const auto normalized_request_origin = normalize_origin(context.origin);
    if (!normalized_request_origin.has_value()) {
        add_finding(report, HttpResponseFindingKind::cors_origin_mismatch,
                    HttpResponseFindingSeverity::warning,
                    "The supplied CORS Origin context is malformed and was not echoed.", "access-control-allow-origin");
        return;
    }
    const auto allow_origin = single_header(response_headers, "access-control-allow-origin");
    if (!allow_origin.has_value()) {
        add_finding(report, HttpResponseFindingKind::cors_origin_missing,
                    HttpResponseFindingSeverity::warning,
                    "The response does not contain one unambiguous Access-Control-Allow-Origin value.",
                    "access-control-allow-origin");
    }
    const auto allowed = allow_origin.has_value() ? trim_ows(*allow_origin) : std::string_view{};
    const bool wildcard = allowed == "*";
    const auto normalized_allow_origin = allow_origin.has_value() ? normalize_origin(allowed) : std::nullopt;
    if (allow_origin.has_value() && !wildcard &&
        (!normalized_allow_origin.has_value() || *normalized_allow_origin != *normalized_request_origin)) {
        add_finding(report, HttpResponseFindingKind::cors_origin_mismatch,
                    HttpResponseFindingSeverity::warning,
                    "Access-Control-Allow-Origin does not match the supplied request Origin.",
                    "access-control-allow-origin");
    }
    bool credentials = false;
    if (const auto allow_credentials = single_header(response_headers, "access-control-allow-credentials");
        allow_credentials.has_value()) {
        credentials = trim_ows(*allow_credentials) == "true";
        if (!credentials && trim_ows(*allow_credentials) != "false") {
            add_finding(report, HttpResponseFindingKind::inconsistent_header,
                        HttpResponseFindingSeverity::warning,
                        "Access-Control-Allow-Credentials must be the token true or false.",
                        "access-control-allow-credentials");
        }
        if (wildcard && credentials) {
            add_finding(report, HttpResponseFindingKind::cors_credentials_wildcard,
                        HttpResponseFindingSeverity::error,
                        "A wildcard allowed origin cannot be used for a credentialed CORS response.",
                        "access-control-allow-origin");
        }
    }
    if (allow_origin.has_value() && !wildcard) {
        bool varies_by_origin = false;
        if (const auto vary = combined_values(response_headers, "vary"); vary.has_value()) {
            const auto tokens = comma_tokens(*vary);
            varies_by_origin = std::find(tokens.begin(), tokens.end(), "origin") != tokens.end() ||
                               std::find(tokens.begin(), tokens.end(), "*") != tokens.end();
        }
        if (!varies_by_origin) {
            add_finding(report, HttpResponseFindingKind::cors_cache_variance_missing,
                        HttpResponseFindingSeverity::information,
                        "If this explicit origin is selected dynamically, Vary should mention Origin to keep shared caches correct.",
                        "vary");
        }
    }
    const bool preflight = context.preflight.value_or(request != nullptr && request->method == "OPTIONS");
    if (!preflight) {
        return;
    }
    if (context.method.has_value() && !context.method->empty()) {
        const auto requested_method = upper_ascii(*context.method);
        if (!is_token(requested_method)) {
            add_finding(report, HttpResponseFindingKind::cors_method_mismatch,
                        HttpResponseFindingSeverity::warning,
                        "The supplied CORS method is malformed and was not echoed.",
                        "access-control-allow-methods");
        } else if (const auto allow_methods = combined_values(response_headers, "access-control-allow-methods");
                   allow_methods.has_value()) {
            const auto tokens = comma_tokens(*allow_methods);
            const bool method_allowed = std::find(tokens.begin(), tokens.end(), lower_ascii(requested_method)) !=
                                            tokens.end() ||
                                        (!credentials && std::find(tokens.begin(), tokens.end(), "*") != tokens.end());
            if (!method_allowed) {
                add_finding(report, HttpResponseFindingKind::cors_method_mismatch,
                            HttpResponseFindingSeverity::warning,
                            "Access-Control-Allow-Methods does not include the requested preflight method.",
                            "access-control-allow-methods");
            }
        } else {
            add_finding(report, HttpResponseFindingKind::cors_method_mismatch,
                        HttpResponseFindingSeverity::warning,
                        "The preflight response has no Access-Control-Allow-Methods value.",
                        "access-control-allow-methods");
        }
    }
    if (!context.headers.empty()) {
        std::set<std::string> allowed_headers;
        bool allow_all_headers = false;
        if (const auto allow_headers = combined_values(response_headers, "access-control-allow-headers");
            allow_headers.has_value()) {
            for (const auto& token : comma_tokens(*allow_headers)) {
                if (token == "*") {
                    allow_all_headers = !credentials;
                } else if (is_token(token)) {
                    allowed_headers.insert(token);
                }
            }
        }
        const bool requested_not_allowed = std::any_of(context.headers.begin(), context.headers.end(),
                                                       [&](const auto& header) {
            return !is_token(header) || (!allow_all_headers && !allowed_headers.contains(lower_ascii(header)));
        });
        if (requested_not_allowed) {
            add_finding(report, HttpResponseFindingKind::cors_header_mismatch,
                        HttpResponseFindingSeverity::warning,
                        "Access-Control-Allow-Headers does not cover all requested header names.",
                        "access-control-allow-headers");
        }
    }
}

void inspect_content_length(const ParsedMessage& message,
                            const std::map<std::string, std::vector<std::string>>& headers,
                            HttpResponseDiagnoserReport& report, bool compare_to_message_body = true,
                            bool length_forbidden = false) {
    const auto length = headers.find("content-length");
    const auto transfer = headers.find("transfer-encoding");
    if (length == headers.end()) {
        return;
    }
    if (transfer != headers.end()) {
        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                    HttpResponseFindingSeverity::error,
                    "Content-Length and Transfer-Encoding are both present; the byte boundary is ambiguous.",
                    "content-length");
        return;
    }
    if (length_forbidden) {
        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                    HttpResponseFindingSeverity::error,
                    "Content-Length is not permitted for this response status.", "content-length");
        return;
    }
    std::optional<std::size_t> expected;
    bool conflicting_values = false;
    for (const auto& raw_value : length->second) {
        for (const auto& token : comma_tokens(raw_value)) {
            std::size_t parsed = 0U;
            if (!parse_decimal_size(token, parsed)) {
                add_finding(report, HttpResponseFindingKind::inconsistent_header,
                            HttpResponseFindingSeverity::error,
                            "Content-Length is not a valid non-negative decimal byte count.",
                            "content-length");
                return;
            }
            if (expected.has_value() && *expected != parsed) {
                conflicting_values = true;
            }
            expected = parsed;
        }
    }
    if (conflicting_values) {
        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                    HttpResponseFindingSeverity::error,
                    "Content-Length contains conflicting byte counts.", "content-length");
        return;
    }
    if (!compare_to_message_body || !expected.has_value() || *expected == message.body.size()) {
        return;
    }
    HttpResponseFinding finding;
    finding.kind = message.body.size() < *expected ? HttpResponseFindingKind::payload_truncated
                                                   : HttpResponseFindingKind::content_length_mismatch;
    finding.severity = message.body.size() < *expected ? HttpResponseFindingSeverity::error
                                                       : HttpResponseFindingSeverity::warning;
    finding.header_name = "content-length";
    finding.expected_bytes = *expected;
    finding.observed_bytes = message.body.size();
    finding.detail = message.body.size() < *expected
                         ? "The supplied HTTP message body is shorter than the declared Content-Length."
                         : "The supplied HTTP message body is longer than the declared Content-Length.";
    add_finding(report, std::move(finding));
}

void inspect_request_requirements(const ParsedMessage& request,
                                  const std::map<std::string, std::vector<std::string>>& headers,
                                  HttpResponseDiagnoserReport& report) {
    if (request.version == "HTTP/1.1") {
        const auto host = headers.find("host");
        if (host == headers.end()) {
            add_finding(report, HttpResponseFindingKind::inconsistent_header,
                        HttpResponseFindingSeverity::error,
                        "An HTTP/1.1 request must contain one Host header.", "host");
        } else if (host->second.size() == 1U && trim_ows(host->second.front()).empty()) {
            add_finding(report, HttpResponseFindingKind::inconsistent_header,
                        HttpResponseFindingSeverity::error,
                        "The HTTP/1.1 request Host value is empty.", "host");
        }
    }
}

void inspect_transfer_encoding(const ParsedMessage& response,
                               const std::map<std::string, std::vector<std::string>>& headers,
                               HttpResponseDiagnoserReport& report, bool body_has_transfer_framing = true,
                               bool transfer_forbidden = false) {
    const auto transfer = combined_values(headers, "transfer-encoding");
    if (!transfer.has_value()) {
        return;
    }
    if (transfer_forbidden) {
        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                    HttpResponseFindingSeverity::error,
                    "Transfer-Encoding is not permitted for this response status.", "transfer-encoding");
        return;
    }
    const auto codings = comma_tokens(*transfer);
    bool valid = !codings.empty();
    for (std::size_t index = 0U; index < codings.size(); ++index) {
        if (codings[index].empty() || !is_token(codings[index]) ||
            (codings[index] == "chunked" && index + 1U != codings.size())) {
            valid = false;
        }
    }
    if (!valid) {
        add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                    HttpResponseFindingSeverity::error,
                    "Transfer-Encoding has invalid or incorrectly ordered coding tokens.", "transfer-encoding");
        return;
    }
    if (!body_has_transfer_framing) {
        return; // HEAD and 304 metadata can describe the transfer coding of the corresponding GET.
    }
    if (codings.back() != "chunked") {
        add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                    HttpResponseFindingSeverity::warning,
                    "The supplied Transfer-Encoding does not end with chunked framing, so body boundaries cannot be verified.",
                    "transfer-encoding");
        return;
    }
    // Validate framing lengths without decoding or retaining the payload. Payload bytes are never
    // copied into a finding; only aggregate sizes are reported.
    std::size_t offset = 0U;
    std::size_t decoded_bytes = 0U;
    std::size_t chunks = 0U;
    while (offset < response.body.size()) {
        if (++chunks > kHttpResponseDiagnoserMaximumHeaders) {
            add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                        HttpResponseFindingSeverity::warning,
                        "Chunk framing exceeds the bounded chunk-count limit.", "transfer-encoding");
            return;
        }
        const auto line_end = response.body.find("\r\n", offset);
        if (line_end == std::string_view::npos || line_end - offset > kHttpResponseDiagnoserMaximumLineBytes) {
            add_finding(report, HttpResponseFindingKind::payload_truncated, HttpResponseFindingSeverity::error,
                        "The chunked HTTP message ends before a complete chunk-size line is supplied.",
                        "transfer-encoding");
            return;
        }
        auto size_text = response.body.substr(offset, line_end - offset);
        if (const auto extension = size_text.find(';'); extension != std::string_view::npos) {
            size_text = size_text.substr(0U, extension);
        }
        if (size_text.empty() || size_text.size() > 16U ||
            !std::all_of(size_text.begin(), size_text.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
            })) {
            add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                        HttpResponseFindingSeverity::error,
                        "The chunked HTTP message contains an invalid chunk-size line.", "transfer-encoding");
            return;
        }
        std::size_t chunk_size = 0U;
        const auto parsed = std::from_chars(size_text.data(), size_text.data() + size_text.size(), chunk_size, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != size_text.data() + size_text.size()) {
            add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                        HttpResponseFindingSeverity::error,
                        "The chunked HTTP message contains an out-of-range chunk size.", "transfer-encoding");
            return;
        }
        offset = line_end + 2U;
        if (chunk_size == 0U) {
            // Trailer contents are parsed only for structure and are never retained.
            const auto trailer_end = response.body.find("\r\n\r\n", offset);
            if (offset + 2U == response.body.size() && response.body.substr(offset, 2U) == "\r\n") {
                return;
            }
            if (trailer_end == std::string_view::npos || trailer_end + 4U != response.body.size()) {
                add_finding(report, HttpResponseFindingKind::payload_truncated,
                            HttpResponseFindingSeverity::error,
                            "The chunked HTTP message has no complete terminating trailer section.",
                            "transfer-encoding");
                return;
            }
            const auto trailer_block = response.body.substr(offset, trailer_end - offset);
            if (trailer_block.size() > kHttpResponseDiagnoserMaximumHeaderBytes) {
                add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                            HttpResponseFindingSeverity::error,
                            "The chunk trailer block exceeds the 64 KiB header limit.", "transfer-encoding");
                return;
            }
            std::size_t trailer_offset = 0U;
            std::size_t trailer_count = 0U;
            while (trailer_offset < trailer_block.size()) {
                if (++trailer_count > kHttpResponseDiagnoserMaximumHeaders) {
                    add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                                HttpResponseFindingSeverity::error,
                                "The chunk trailer block exceeds the 256-header limit.", "transfer-encoding");
                    return;
                }
                const auto trailer_line_end = trailer_block.find("\r\n", trailer_offset);
                const auto trailer_line_limit = trailer_line_end == std::string_view::npos
                                                    ? trailer_block.size()
                                                    : trailer_line_end;
                const auto trailer_line = trailer_block.substr(trailer_offset,
                                                                trailer_line_limit - trailer_offset);
                const auto colon = trailer_line.find(':');
                const auto name = colon == std::string_view::npos ? std::string_view{}
                                                                   : trailer_line.substr(0U, colon);
                const auto value = colon == std::string_view::npos ? std::string_view{}
                                                                    : trailer_line.substr(colon + 1U);
                if (trailer_line.size() > kHttpResponseDiagnoserMaximumLineBytes) {
                    add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                                HttpResponseFindingSeverity::error,
                                "A chunk trailer line exceeds the 8 KiB line limit.", "transfer-encoding");
                    return;
                }
                if (colon == std::string_view::npos || !is_token(name) || contains_forbidden_field_byte(value)) {
                    add_finding(report, HttpResponseFindingKind::malformed_header,
                                HttpResponseFindingSeverity::warning,
                                "A chunk trailer has invalid HTTP header syntax and was ignored.");
                } else {
                    const auto trailer_name = lower_ascii(name);
                    if (trailer_name == "content-length" || trailer_name == "transfer-encoding" ||
                        trailer_name == "host" || trailer_name == "trailer") {
                        add_finding(report, HttpResponseFindingKind::inconsistent_header,
                                    HttpResponseFindingSeverity::error,
                                    "A framing or routing header is not valid in the chunk trailer section.",
                                    trailer_name);
                    }
                }
                if (trailer_line_end == std::string_view::npos) {
                    break;
                }
                trailer_offset = trailer_line_end + 2U;
            }
            return;
        }
        if (chunk_size > response.body.size() - offset || decoded_bytes > kHttpResponseDiagnoserMaximumBodyBytes - chunk_size) {
            HttpResponseFinding finding;
            finding.kind = HttpResponseFindingKind::payload_truncated;
            finding.severity = HttpResponseFindingSeverity::error;
            finding.header_name = "transfer-encoding";
            finding.expected_bytes = chunk_size;
            finding.observed_bytes = response.body.size() - offset;
            finding.detail = "The supplied chunk data is shorter than its declared chunk size.";
            add_finding(report, std::move(finding));
            return;
        }
        decoded_bytes += chunk_size;
        offset += chunk_size;
        if (offset + 2U > response.body.size() || response.body.substr(offset, 2U) != "\r\n") {
            add_finding(report, HttpResponseFindingKind::malformed_transfer_encoding,
                        HttpResponseFindingSeverity::error,
                        "A chunk is not followed by the required CRLF delimiter.", "transfer-encoding");
            return;
        }
        offset += 2U;
    }
    add_finding(report, HttpResponseFindingKind::payload_truncated, HttpResponseFindingSeverity::error,
            "The chunked HTTP message ends before its zero-size terminator.", "transfer-encoding");
}

[[nodiscard]] OperationResult<bool> validate_options(const HttpResponseDiagnoserOptions& options) {
    if (options.expected_statuses.size() > 32U) {
        return invalid_message("At most 32 expected status codes may be supplied.");
    }
    for (const int status : options.expected_statuses) {
        if (status < 100 || status > 599) {
            return invalid_message("Expected HTTP status codes must be between 100 and 599.");
        }
    }
    if (!options.cors_request.has_value()) {
        return true;
    }
    const auto& context = *options.cors_request;
    if (context.origin.size() > 2U * 1'024U || context.headers.size() > 64U) {
        return invalid_message("The supplied CORS context exceeds its size limits.");
    }
    if (context.method.has_value() && context.method->size() > 64U) {
        return invalid_message("The supplied CORS method exceeds its size limit.");
    }
    for (const auto& header : context.headers) {
        if (header.size() > 256U) {
            return invalid_message("A supplied CORS header name exceeds its size limit.");
        }
    }
    return true;
}

} // namespace

OperationResult<HttpResponseDiagnoserReport>
diagnose_http_response(const HttpResponseDiagnoserInput& input, const HttpResponseDiagnoserOptions& options,
                       std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
    }
    const auto valid_options = validate_options(options);
    if (const auto* error = std::get_if<OperationError>(&valid_options)) {
        return *error;
    }
    if (input.response_message.empty() && !input.external_failure.has_value()) {
        return invalid_message("Supply HTTP response text or a structured TLS/transport failure.");
    }

    HttpResponseDiagnoserReport report;
    report.network_access_performed = false;
    std::optional<ParsedMessage> request;
    if (input.request_message.has_value()) {
        auto parsed_request = parse_message(*input.request_message, false, report, cancellation);
        if (const auto* error = std::get_if<OperationError>(&parsed_request)) {
            return *error;
        }
        request = std::get<ParsedMessage>(std::move(parsed_request));
    }

    if (!input.response_message.empty()) {
        auto parsed_response = parse_message(input.response_message, true, report, cancellation);
        if (const auto* error = std::get_if<OperationError>(&parsed_response)) {
            return *error;
        }
        auto response = std::get<ParsedMessage>(std::move(parsed_response));
        report.response_header_count = response.header_line_count;
        report.response_body_bytes = response.body.size();
        const auto response_headers = collect_headers(response);
        const auto request_headers = request.has_value() ? collect_headers(*request)
                                                         : std::map<std::string, std::vector<std::string>>{};
        inspect_duplicates(response_headers, report, true);
        if (request.has_value()) {
            inspect_duplicates(request_headers, report, false);
            inspect_request_requirements(*request, request_headers, report);
            inspect_content_length(*request, request_headers, report);
            inspect_transfer_encoding(*request, request_headers, report);
        }
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
        }

        if (!options.expected_statuses.empty() &&
            std::find(options.expected_statuses.begin(), options.expected_statuses.end(), *response.status) ==
                options.expected_statuses.end()) {
            add_finding(report, HttpResponseFindingKind::unexpected_status, HttpResponseFindingSeverity::warning,
                        "The response status is outside the configured expected-status set.");
        }
        inspect_content_type(response, response_headers, report);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
        }
        inspect_content_encoding(response, response_headers, report);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
        }
        inspect_redirect(response, response_headers, report);
        const auto status = response.status.value_or(0);
        const bool length_forbidden = (status >= 100 && status < 200) || status == 204;
        const bool head_response = request.has_value() && request->method == "HEAD";
        inspect_content_length(response, response_headers, report,
                               !head_response && status != 304, length_forbidden);
        const bool transfer_forbidden = (status >= 100 && status < 200) || status == 204;
        inspect_transfer_encoding(response, response_headers, report,
                                  !head_response && status != 304, transfer_forbidden);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HTTP response diagnosis was cancelled."};
        }
        inspect_cors(request.has_value() ? &*request : nullptr, request_headers, response_headers,
                     options, report);

        const bool body_forbidden_by_status = (status >= 100 && status < 200) || status == 204 || status == 304;
        const bool body_forbidden_by_head = request.has_value() && request->method == "HEAD";
        if ((body_forbidden_by_status || body_forbidden_by_head) && !response.body.empty()) {
            add_finding(report, HttpResponseFindingKind::response_body_forbidden,
                        HttpResponseFindingSeverity::warning,
                        "A response body was supplied for a status or request method that forbids one.");
        }
    }

    if (input.external_failure.has_value()) {
        const auto failure = *input.external_failure;
        const bool tls = failure == HttpResponseExternalFailure::tls_certificate ||
                         failure == HttpResponseExternalFailure::tls_protocol;
        add_finding(report, tls ? HttpResponseFindingKind::tls_failure : HttpResponseFindingKind::transport_failure,
                    tls ? HttpResponseFindingSeverity::error : HttpResponseFindingSeverity::warning,
                    "A structured external observation reports a " + std::string(to_string(failure)) +
                        " failure. This operation did not perform the request.");
    }
    return report;
}

std::string_view to_string(HttpResponseFindingKind kind) noexcept {
    switch (kind) {
    case HttpResponseFindingKind::unexpected_status: return "unexpected_status";
    case HttpResponseFindingKind::malformed_header: return "malformed_header";
    case HttpResponseFindingKind::duplicate_header: return "duplicate_header";
    case HttpResponseFindingKind::inconsistent_header: return "inconsistent_header";
    case HttpResponseFindingKind::content_type_body_mismatch: return "content_type_body_mismatch";
    case HttpResponseFindingKind::content_encoding_inconsistent: return "content_encoding_inconsistent";
    case HttpResponseFindingKind::redirect_missing_location: return "redirect_missing_location";
    case HttpResponseFindingKind::location_without_redirect: return "location_without_redirect";
    case HttpResponseFindingKind::redirect_target: return "redirect_target";
    case HttpResponseFindingKind::invalid_location: return "invalid_location";
    case HttpResponseFindingKind::cors_origin_missing: return "cors_origin_missing";
    case HttpResponseFindingKind::cors_origin_mismatch: return "cors_origin_mismatch";
    case HttpResponseFindingKind::cors_credentials_wildcard: return "cors_credentials_wildcard";
    case HttpResponseFindingKind::cors_method_mismatch: return "cors_method_mismatch";
    case HttpResponseFindingKind::cors_header_mismatch: return "cors_header_mismatch";
    case HttpResponseFindingKind::cors_cache_variance_missing: return "cors_cache_variance_missing";
    case HttpResponseFindingKind::content_length_mismatch: return "content_length_mismatch";
    case HttpResponseFindingKind::payload_truncated: return "payload_truncated";
    case HttpResponseFindingKind::malformed_transfer_encoding: return "malformed_transfer_encoding";
    case HttpResponseFindingKind::response_body_forbidden: return "response_body_forbidden";
    case HttpResponseFindingKind::tls_failure: return "tls_failure";
    case HttpResponseFindingKind::transport_failure: return "transport_failure";
    }
    return "unknown";
}

std::string_view to_string(HttpResponseFindingSeverity severity) noexcept {
    switch (severity) {
    case HttpResponseFindingSeverity::information: return "information";
    case HttpResponseFindingSeverity::warning: return "warning";
    case HttpResponseFindingSeverity::error: return "error";
    }
    return "unknown";
}

std::string_view to_string(HttpResponseExternalFailure failure) noexcept {
    switch (failure) {
    case HttpResponseExternalFailure::tls_certificate: return "TLS certificate";
    case HttpResponseExternalFailure::tls_protocol: return "TLS protocol";
    case HttpResponseExternalFailure::dns_resolution: return "DNS resolution";
    case HttpResponseExternalFailure::timeout: return "timeout";
    case HttpResponseExternalFailure::connection_refused: return "connection refusal";
    case HttpResponseExternalFailure::connection_reset: return "connection reset";
    case HttpResponseExternalFailure::proxy: return "proxy";
    case HttpResponseExternalFailure::other_transport: return "transport";
    }
    return "unknown";
}

std::string serialize_http_response_diagnoser_report_json(
    const HttpResponseDiagnoserReport& report, bool include_redirect_hostnames) {
    using nlohmann::json;
    json findings = json::array();
    for (const auto& finding : report.findings) {
        json safe_location = nullptr;
        if (finding.safe_location) {
            const auto& location = *finding.safe_location;
            safe_location = {{"absolute", location.absolute},
                             {"scheme", location.scheme ? json(*location.scheme) : json(nullptr)},
                             {"host", include_redirect_hostnames && location.host
                                          ? json(*location.host) : json(nullptr)},
                             {"port", location.port ? json(*location.port) : json(nullptr)},
                             {"path_segment_count", location.path_segment_count},
                             {"has_query", location.has_query},
                             {"has_fragment", location.has_fragment}};
        }
        findings.push_back({{"kind", to_string(finding.kind)},
                            {"severity", to_string(finding.severity)},
                            {"header_name", finding.header_name ? json(*finding.header_name) : json(nullptr)},
                            {"status_code", finding.status_code ? json(*finding.status_code) : json(nullptr)},
                            {"expected_bytes", finding.expected_bytes ? json(*finding.expected_bytes) : json(nullptr)},
                            {"observed_bytes", finding.observed_bytes ? json(*finding.observed_bytes) : json(nullptr)},
                            {"safe_location", std::move(safe_location)},
                            {"detail", finding.detail}});
    }
    return json{{"network_access_performed", report.network_access_performed},
                {"request_method", report.request_method ? json(*report.request_method) : json(nullptr)},
                {"response_status", report.response_status ? json(*report.response_status) : json(nullptr)},
                {"response_version", report.response_version ? json(*report.response_version) : json(nullptr)},
                {"response_header_count", report.response_header_count},
                {"response_body_bytes", report.response_body_bytes},
                {"finding_count", report.finding_count},
                {"findings_truncated", report.findings_truncated},
                {"redirect_hostnames_included", include_redirect_hostnames},
                {"findings", std::move(findings)}}.dump(2);
}

} // namespace nudglet::diagnostics
