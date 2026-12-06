// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/citation_auditor.h"

#include <unicode/uchar.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Line {
    std::size_t start{};
    std::size_t end{};
    std::string_view text;
};

struct Reference {
    std::size_t start{};
    std::size_t length{};
    std::string text;
    std::optional<int> number;
    std::optional<std::string> author_year;
};

struct DoiOccurrence {
    std::size_t offset{};
    std::string_view value;
};

[[nodiscard]] char ascii_lower(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool equal_ascii_case_insensitive(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (ascii_lower(left[index]) != ascii_lower(right[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::size_t find_ascii_case_insensitive(std::string_view text, std::string_view needle,
                                                      std::size_t start) noexcept {
    if (needle.empty() || needle.size() > text.size()) {
        return std::string_view::npos;
    }
    for (auto index = start; index <= text.size() - needle.size(); ++index) {
        if (equal_ascii_case_insensitive(text.substr(index, needle.size()), needle)) {
            return index;
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    std::int32_t cursor = 0;
    const auto length = static_cast<std::int32_t>(text.size());
    while (cursor < length) {
        UChar32 code_point = 0;
        U8_NEXT(bytes, cursor, length, code_point);
        if (code_point < 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<Line> split_lines(std::string_view text) {
    std::vector<Line> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        auto content_end = end;
        if (content_end > start && text[content_end - 1U] == '\r') {
            --content_end;
        }
        lines.push_back(Line{start, end, text.substr(start, content_end - start)});
        start = end == text.size() ? end : end + 1U;
    }
    if (text.empty() || text.back() == '\n') {
        lines.push_back(Line{text.size(), text.size(), {}});
    }
    return lines;
}

[[nodiscard]] bool is_reference_heading(std::string_view line) noexcept {
    line = trim(line);
    while (!line.empty() && (line.back() == ':' || line.back() == '#')) {
        line.remove_suffix(1U);
        line = trim(line);
    }
    if (line.starts_with('#')) {
        const auto content_start = line.find_first_not_of('#');
        line =
            content_start == std::string_view::npos ? std::string_view{} : trim(line.substr(content_start));
    }
    return equal_ascii_case_insensitive(line, "references") ||
           equal_ascii_case_insensitive(line, "bibliography") ||
           equal_ascii_case_insensitive(line, "works cited") ||
           equal_ascii_case_insensitive(line, "literature cited") ||
           equal_ascii_case_insensitive(line, "references and notes");
}

[[nodiscard]] bool is_section_heading(std::string_view line) noexcept {
    line = trim(line);
    if (line.starts_with('#')) {
        const auto content_start = line.find_first_not_of('#');
        line =
            content_start == std::string_view::npos ? std::string_view{} : trim(line.substr(content_start));
    }
    if (line.empty() || line.size() > 80U || line.find_first_of(".?!") != std::string_view::npos) {
        return false;
    }
    const auto lowered = [&]() {
        std::string value(line);
        std::transform(value.begin(), value.end(), value.begin(), ascii_lower);
        return value;
    }();
    return lowered == "appendix" || lowered.starts_with("appendix ") || lowered == "supplementary material" ||
           lowered == "acknowledgments" || lowered == "acknowledgements" || lowered == "author note";
}

[[nodiscard]] std::optional<std::size_t> find_year(std::string_view text) noexcept {
    for (std::size_t index = 0; index + 3U < text.size(); ++index) {
        if (text[index] < '1' || text[index] > '2' ||
            !std::isdigit(static_cast<unsigned char>(text[index + 1U])) ||
            !std::isdigit(static_cast<unsigned char>(text[index + 2U])) ||
            !std::isdigit(static_cast<unsigned char>(text[index + 3U]))) {
            continue;
        }
        if (index > 0U && std::isdigit(static_cast<unsigned char>(text[index - 1U]))) {
            continue;
        }
        if (index >= 3U && text.substr(index - 3U, 3U) == "10.") {
            continue;
        }
        if (index + 4U < text.size() && std::isdigit(static_cast<unsigned char>(text[index + 4U]))) {
            continue;
        }
        return index;
    }
    return std::nullopt;
}

[[nodiscard]] std::string surname_key(std::string_view author) {
    author = trim(author);
    while (!author.empty() && (author.front() == '(' || author.front() == '[' || author.front() == '*')) {
        author.remove_prefix(1U);
        author = trim(author);
    }
    if (author.starts_with("et al.")) {
        return {};
    }
    const auto delimiter = author.find_first_of(",;& 	\r\n.");
    auto surname = author.substr(0, delimiter);
    if (surname.empty()) {
        return {};
    }
    std::string key;
    key.reserve(surname.size());
    for (const auto byte : surname) {
        if (std::isalnum(static_cast<unsigned char>(byte)) != 0 ||
            static_cast<unsigned char>(byte) >= 0x80U) {
            key.push_back(ascii_lower(byte));
        }
    }
    return key;
}

[[nodiscard]] std::optional<std::string> make_author_year_key(std::string_view text,
                                                              std::size_t year_position) {
    if (year_position + 4U > text.size()) {
        return std::nullopt;
    }
    const auto surname = surname_key(text.substr(0, year_position));
    if (surname.empty()) {
        return std::nullopt;
    }
    std::string year(text.substr(year_position, 4U));
    return surname + "|" + year;
}

[[nodiscard]] std::optional<std::string>
preceding_author_year_key(std::string_view text, std::size_t open_parenthesis, std::string_view year) {
    auto prefix = text.substr(0U, open_parenthesis);
    while (!prefix.empty() && std::isspace(static_cast<unsigned char>(prefix.back())) != 0) {
        prefix.remove_suffix(1U);
    }
    auto lowered = std::string(prefix);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), ascii_lower);
    if (lowered.ends_with("et al.")) {
        prefix = trim(prefix.substr(0U, prefix.size() - 6U));
        lowered = std::string(prefix);
        std::transform(lowered.begin(), lowered.end(), lowered.begin(), ascii_lower);
    }
    if (const auto by = lowered.rfind(" by "); by != std::string::npos) {
        prefix = trim(prefix.substr(by + 4U));
    } else if (lowered.starts_with("according to ")) {
        prefix = trim(prefix.substr(13U));
    } else {
        const auto sentence_boundary = prefix.find_last_of(".!?;([\r\n");
        if (sentence_boundary != std::string_view::npos) {
            prefix = trim(prefix.substr(sentence_boundary + 1U));
        }
        if (prefix.starts_with("by ") || prefix.starts_with("By ")) {
            prefix = trim(prefix.substr(3U));
        }
        const auto conjunction = prefix.find(" and ");
        const auto ampersand = prefix.find(" & ");
        const auto author_list = conjunction == std::string_view::npos ? ampersand
                                 : ampersand == std::string_view::npos ? conjunction
                                                                       : std::min(conjunction, ampersand);
        if (author_list != std::string_view::npos) {
            prefix = trim(prefix.substr(0U, author_list));
        }
    }
    const auto surname = surname_key(prefix);
    if (surname.empty() || year.size() != 4U) {
        return std::nullopt;
    }
    return surname + "|" + std::string(year);
}

[[nodiscard]] std::optional<int> leading_reference_number(std::string_view text) noexcept {
    text = trim(text);
    const bool bracketed = text.starts_with('[');
    std::size_t position = bracketed ? 1U : 0U;
    const auto first_digit = position;
    while (position < text.size() && std::isdigit(static_cast<unsigned char>(text[position])) != 0) {
        ++position;
    }
    if (first_digit == position || position >= text.size()) {
        return std::nullopt;
    }
    const auto digit_end = position;
    if (bracketed) {
        if (text[position] != ']') {
            return std::nullopt;
        }
        ++position;
    } else if (text[position] != '.' && text[position] != ')') {
        return std::nullopt;
    }
    int number = 0;
    for (std::size_t index = first_digit; index < digit_end; ++index) {
        const int digit = text[index] - '0';
        if (number > (std::numeric_limits<int>::max() - digit) / 10) {
            return std::nullopt;
        }
        number = number * 10 + digit;
    }
    return number > 0 ? std::optional<int>(number) : std::nullopt;
}

[[nodiscard]] std::string normalize_reference(std::string_view text) {
    std::string normalized;
    normalized.reserve(text.size());
    for (const auto byte : text) {
        if (std::isalnum(static_cast<unsigned char>(byte)) != 0 ||
            static_cast<unsigned char>(byte) >= 0x80U) {
            normalized.push_back(ascii_lower(byte));
        }
    }
    return normalized;
}

[[nodiscard]] std::string_view reference_content(const Reference& reference) noexcept {
    auto content = trim(reference.text);
    if (reference.number.has_value()) {
        const auto marker_end = content.find_first_of("].)");
        if (marker_end != std::string_view::npos) {
            content = trim(content.substr(marker_end + 1U));
        }
    }
    return content;
}

[[nodiscard]] std::string case_fold_utf8(std::string_view value) {
    auto ascii_fallback = [&]() {
        std::string result(value);
        std::transform(result.begin(), result.end(), result.begin(), ascii_lower);
        return result;
    };
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return ascii_fallback();
    }
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t utf16_length = 0;
    u_strFromUTF8(nullptr, 0, &utf16_length, value.data(), static_cast<std::int32_t>(value.size()), &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return ascii_fallback();
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    u_strFromUTF8(utf16.data(), static_cast<std::int32_t>(utf16.size()), nullptr, value.data(),
                  static_cast<std::int32_t>(value.size()), &status);
    if (U_FAILURE(status)) {
        return ascii_fallback();
    }
    status = U_ZERO_ERROR;
    const auto folded_length =
        u_strFoldCase(nullptr, 0, utf16.data(), utf16_length, U_FOLD_CASE_DEFAULT, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return ascii_fallback();
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> folded(static_cast<std::size_t>(folded_length) + 1U);
    u_strFoldCase(folded.data(), static_cast<std::int32_t>(folded.size()), utf16.data(), utf16_length,
                  U_FOLD_CASE_DEFAULT, &status);
    if (U_FAILURE(status)) {
        return ascii_fallback();
    }
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, folded.data(), folded_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return ascii_fallback();
    }
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    u_strToUTF8(result.data(), utf8_length, nullptr, folded.data(), folded_length, &status);
    return U_FAILURE(status) ? ascii_fallback() : result;
}

[[nodiscard]] std::string_view strip_doi_prefix(std::string_view doi) noexcept {
    doi = trim(doi);
    if (doi.size() >= 4U && equal_ascii_case_insensitive(doi.substr(0, 4U), "doi:")) {
        doi = trim(doi.substr(4U));
    }
    for (const auto prefix :
         {"https://doi.org/", "http://doi.org/", "https://dx.doi.org/", "http://dx.doi.org/"}) {
        const std::string_view prefix_view(prefix);
        if (doi.size() >= prefix_view.size() &&
            equal_ascii_case_insensitive(doi.substr(0, prefix_view.size()), prefix_view)) {
            doi.remove_prefix(prefix_view.size());
            break;
        }
    }
    return doi;
}

[[nodiscard]] std::string_view trim_prose_tail(std::string_view value,
                                               std::string_view terminal_punctuation) noexcept {
    auto count_char = [value](char character) {
        return static_cast<std::size_t>(std::count(value.begin(), value.end(), character));
    };
    auto open_parentheses = count_char('(');
    auto close_parentheses = count_char(')');
    auto open_brackets = count_char('[');
    auto close_brackets = count_char(']');
    auto open_braces = count_char('{');
    auto close_braces = count_char('}');
    while (!value.empty()) {
        if (terminal_punctuation.find(value.back()) != std::string_view::npos) {
            value.remove_suffix(1U);
        } else if (value.back() == ')' && close_parentheses > open_parentheses) {
            value.remove_suffix(1U);
            --close_parentheses;
        } else if (value.back() == ']' && close_brackets > open_brackets) {
            value.remove_suffix(1U);
            --close_brackets;
        } else if (value.back() == '}' && close_braces > open_braces) {
            value.remove_suffix(1U);
            --close_braces;
        } else {
            break;
        }
    }
    return value;
}

[[nodiscard]] std::vector<DoiOccurrence> find_dois(std::string_view text, std::size_t base_offset) {
    std::vector<DoiOccurrence> occurrences;
    std::size_t search = 0;
    while (search < text.size()) {
        const auto doi_label = find_ascii_case_insensitive(text, "doi:", search);
        const auto found = text.find("10.", search);
        const bool has_label =
            doi_label != std::string_view::npos && (found == std::string_view::npos || doi_label < found);
        if (found == std::string_view::npos && !has_label) {
            break;
        }
        if (has_label) {
            auto value_start = doi_label + 4U;
            while (value_start < text.size() &&
                   (std::isspace(static_cast<unsigned char>(text[value_start])) != 0 ||
                    text[value_start] == '<' || text[value_start] == '"')) {
                ++value_start;
            }
            auto end = value_start;
            while (end < text.size() && std::isspace(static_cast<unsigned char>(text[end])) == 0 &&
                   text[end] != '"' && text[end] != '<' && text[end] != '>') {
                ++end;
            }
            auto value = strip_doi_prefix(text.substr(value_start, end - value_start));
            value = trim_prose_tail(value, ".,;");
            occurrences.push_back(
                DoiOccurrence{base_offset + (value.empty() ? doi_label : value_start), value});
            search = std::max(end, doi_label + 4U);
            continue;
        }
        const bool left_boundary =
            found == 0U || !(std::isalnum(static_cast<unsigned char>(text[found - 1U])) != 0 ||
                             static_cast<unsigned char>(text[found - 1U]) >= 0x80U);
        if (!left_boundary) {
            search = found + 3U;
            continue;
        }
        auto end = found;
        while (end < text.size() && std::isspace(static_cast<unsigned char>(text[end])) == 0 &&
               text[end] != '"' && text[end] != '<' && text[end] != '>') {
            ++end;
        }
        auto value = strip_doi_prefix(text.substr(found, end - found));
        value = trim_prose_tail(value, ".,;");
        if (!value.empty()) {
            occurrences.push_back(DoiOccurrence{base_offset + found, value});
        }
        search = std::max(end, found + 3U);
    }
    return occurrences;
}

[[nodiscard]] std::vector<std::string> find_urls(std::string_view text) {
    std::vector<std::string> urls;
    std::size_t search = 0;
    while (search < text.size()) {
        const auto http = find_ascii_case_insensitive(text, "http://", search);
        const auto https = find_ascii_case_insensitive(text, "https://", search);
        const auto found = http == std::string_view::npos    ? https
                           : https == std::string_view::npos ? http
                                                             : std::min(http, https);
        if (found == std::string_view::npos) {
            break;
        }
        const bool left_boundary =
            found == 0U || !(std::isalnum(static_cast<unsigned char>(text[found - 1U])) != 0 ||
                             static_cast<unsigned char>(text[found - 1U]) >= 0x80U);
        if (!left_boundary) {
            search = found + 7U;
            continue;
        }
        auto end = found;
        while (end < text.size() && std::isspace(static_cast<unsigned char>(text[end])) == 0 &&
               text[end] != '"' && text[end] != '\'' && text[end] != '<' && text[end] != '>' &&
               text[end] != '{' && text[end] != '}') {
            ++end;
        }
        auto candidate = text.substr(found, end - found);
        candidate = trim_prose_tail(candidate, ".,;:!?");
        if (!candidate.empty()) {
            urls.emplace_back(candidate);
        }
        search = std::max(end, found + 7U);
    }
    return urls;
}

void append_finding(CitationAuditReport& report, CitationFindingKind kind, std::size_t offset,
                    std::size_t length, std::string found, std::string explanation) {
    if (report.findings.size() >= kCitationAuditMaximumFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(
        CitationFinding{kind, offset, length, std::move(found), std::move(explanation)});
}

[[nodiscard]] bool citation_number_list(std::string_view content, std::vector<int>& numbers) {
    std::size_t position = 0;
    bool has_number = false;
    while (position < content.size()) {
        while (position < content.size() &&
               (std::isspace(static_cast<unsigned char>(content[position])) != 0 ||
                content[position] == ',' || content[position] == ';')) {
            ++position;
        }
        if (position == content.size()) {
            break;
        }
        int first = 0;
        const auto start = position;
        while (position < content.size() &&
               std::isdigit(static_cast<unsigned char>(content[position])) != 0) {
            const int digit = content[position] - '0';
            if (first > (std::numeric_limits<int>::max() - digit) / 10) {
                return false;
            }
            first = first * 10 + digit;
            ++position;
        }
        if (position == start || first <= 0) {
            return false;
        }
        has_number = true;
        int last = first;
        if (position < content.size() && (content[position] == '-' || content[position] == '\xE2')) {
            if (content[position] == '\xE2' && position + 2U < content.size() &&
                static_cast<unsigned char>(content[position + 1U]) == 0x80U &&
                static_cast<unsigned char>(content[position + 2U]) == 0x93U) {
                position += 3U;
            } else if (content[position] == '-') {
                ++position;
            }
            const auto range_start = position;
            last = 0;
            while (position < content.size() &&
                   std::isdigit(static_cast<unsigned char>(content[position])) != 0) {
                const int digit = content[position] - '0';
                if (last > (std::numeric_limits<int>::max() - digit) / 10) {
                    return false;
                }
                last = last * 10 + digit;
                ++position;
            }
            if (position == range_start || last < first || last - first > 1000) {
                return false;
            }
        }
        for (int value = first; value <= last; ++value) {
            numbers.push_back(value);
        }
        while (position < content.size() &&
               std::isspace(static_cast<unsigned char>(content[position])) != 0) {
            ++position;
        }
        if (position < content.size() && content[position] != ',' && content[position] != ';') {
            return false;
        }
    }
    return has_number;
}

[[nodiscard]] bool ascii_author_start(std::string_view text) noexcept {
    text = trim(text);
    while (!text.empty() && (text.front() == '[' || text.front() == '(' || text.front() == '*')) {
        text.remove_prefix(1U);
        text = trim(text);
    }
    return !text.empty() && std::isalpha(static_cast<unsigned char>(text.front())) != 0;
}

} // namespace

bool is_valid_doi(std::string_view doi) noexcept {
    doi = strip_doi_prefix(doi);
    if (doi.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return false;
    }
    const auto slash = doi.find('/');
    if (slash == std::string_view::npos || slash < 4U || slash + 1U >= doi.size() ||
        !doi.starts_with("10.")) {
        return false;
    }
    if (slash == 3U) {
        return false;
    }
    for (std::size_t index = 3U; index < slash; ++index) {
        if (std::isdigit(static_cast<unsigned char>(doi[index])) == 0) {
            return false;
        }
    }
    if (!valid_utf8(doi)) {
        return false;
    }
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(doi.data());
    std::int32_t cursor = 0;
    const auto length = static_cast<std::int32_t>(doi.size());
    while (cursor < length) {
        UChar32 code_point = 0;
        U8_NEXT(bytes, cursor, length, code_point);
        if (code_point < 0 || u_iscntrl(code_point) || u_isUWhiteSpace(code_point) ||
            !u_isprint(code_point)) {
            return false;
        }
    }
    return true;
}

OperationResult<CitationAuditReport> audit_citations(std::string_view text, std::stop_token cancellation) {
    if (text.size() > kCitationAuditMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Citation Auditor accepts up to 1 MiB of UTF-8 text."};
    }
    if (!valid_utf8(text)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Citation Auditor requires valid UTF-8 text."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Citation auditing was cancelled."};
    }
    if (static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n')) >= kCitationAuditMaximumLines) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Citation Auditor accepts at most 100,000 text lines per operation."};
    }

    CitationAuditReport report;
    report.input_bytes = text.size();
    const auto lines = split_lines(text);
    std::optional<std::size_t> reference_heading_index;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (is_reference_heading(lines[index].text)) {
            reference_heading_index = index;
            break;
        }
    }

    std::vector<Reference> references;
    bool reference_limit_exceeded = false;
    std::size_t reference_begin = text.size();
    if (reference_heading_index.has_value()) {
        const auto heading = *reference_heading_index;
        reference_begin = heading + 1U < lines.size() ? lines[heading + 1U].start : text.size();
        auto end_line = lines.size();
        for (std::size_t index = heading + 1U; index < lines.size(); ++index) {
            if (is_section_heading(lines[index].text)) {
                end_line = index;
                break;
            }
        }
        std::size_t entry_start = 0;
        std::size_t entry_end = 0;
        std::string entry_text;
        const auto flush_entry = [&]() {
            if (entry_text.empty()) {
                return;
            }
            if (references.size() >= kCitationAuditMaximumReferences) {
                reference_limit_exceeded = true;
                entry_text.clear();
                return;
            }
            Reference reference{entry_start, entry_end - entry_start, std::move(entry_text), {}, {}};
            auto normalized_text = trim(reference.text);
            reference.number = leading_reference_number(normalized_text);
            if (reference.number.has_value()) {
                const auto number_end = normalized_text.find_first_of("].)");
                if (number_end != std::string_view::npos) {
                    normalized_text = trim(normalized_text.substr(number_end + 1U));
                }
            }
            if (const auto year = find_year(normalized_text);
                year.has_value() && ascii_author_start(normalized_text)) {
                reference.author_year = make_author_year_key(normalized_text, *year);
            }
            references.push_back(std::move(reference));
            entry_text.clear();
        };

        for (std::size_t index = heading + 1U; index < end_line; ++index) {
            if ((index & 0x3ffU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Citation auditing was cancelled."};
            }
            const auto content = trim(lines[index].text);
            if (content.empty()) {
                flush_entry();
                if (reference_limit_exceeded) {
                    return OperationError{OperationErrorCode::invalid_input,
                                          "Citation Auditor accepts at most 20,000 bibliography entries."};
                }
                continue;
            }
            const bool numbered = leading_reference_number(content).has_value();
            const bool likely_author_year =
                !numbered && find_year(content).has_value() && ascii_author_start(content);
            if (!entry_text.empty() && (numbered || likely_author_year)) {
                flush_entry();
                if (reference_limit_exceeded) {
                    return OperationError{OperationErrorCode::invalid_input,
                                          "Citation Auditor accepts at most 20,000 bibliography entries."};
                }
            }
            if (entry_text.empty()) {
                entry_start = lines[index].start;
                entry_end = lines[index].end;
            } else {
                entry_text.push_back(' ');
                entry_end = lines[index].end;
            }
            entry_text.append(content);
        }
        flush_entry();
        if (reference_limit_exceeded) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Citation Auditor accepts at most 20,000 bibliography entries."};
        }
    }

    report.reference_count = references.size();
    std::unordered_map<int, std::size_t> numbered_references;
    std::unordered_map<std::string, std::vector<std::size_t>> author_year_references;
    std::unordered_map<std::string, std::size_t> normalized_references;
    std::unordered_map<std::string, std::size_t> doi_references;
    std::unordered_set<int> cited_numbers;
    std::unordered_set<std::string> cited_author_year;
    std::unordered_set<std::string> unique_dois;

    for (std::size_t index = 0; index < references.size(); ++index) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Citation auditing was cancelled."};
        }
        const auto& reference = references[index];
        const auto normalized = normalize_reference(reference_content(reference));
        if (!normalized.empty()) {
            const auto [iterator, inserted] = normalized_references.emplace(normalized, index);
            if (!inserted) {
                append_finding(report, CitationFindingKind::duplicate_reference, reference.start,
                               reference.length, reference.text,
                               "This bibliography entry duplicates an earlier entry after punctuation and "
                               "spacing are ignored.");
            }
        }
        if (reference.number.has_value()) {
            const auto [iterator, inserted] = numbered_references.emplace(*reference.number, index);
            if (!inserted) {
                append_finding(report, CitationFindingKind::duplicate_reference, reference.start,
                               reference.length, reference.text,
                               "This numbered bibliography entry repeats reference number " +
                                   std::to_string(*reference.number) + ".");
            }
        }
        if (reference.author_year.has_value()) {
            author_year_references[*reference.author_year].push_back(index);
        }
        const auto dois = find_dois(reference.text, reference.start);
        report.doi_count += dois.size();
        for (const auto& doi : dois) {
            if (!is_valid_doi(doi.value)) {
                append_finding(report, CitationFindingKind::invalid_doi, doi.offset, doi.value.size(),
                               std::string(doi.value),
                               "The DOI does not have a valid 10.<registrant>/<suffix> structure.");
            } else {
                const auto identifier = case_fold_utf8(doi.value);
                if (unique_dois.insert(identifier).second) {
                    report.doi_identifiers.emplace_back(doi.value);
                }
                const auto key = case_fold_utf8(doi.value);
                const auto [iterator, inserted] = doi_references.emplace(key, index);
                if (!inserted && iterator->second != index) {
                    append_finding(report, CitationFindingKind::duplicate_reference, reference.start,
                                   reference.length, reference.text,
                                   "This entry repeats a DOI already used by another bibliography entry.");
                }
            }
        }
        const auto field_text = reference_content(reference);
        const auto year = find_year(field_text);
        if (!year.has_value()) {
            const bool explicit_no_date =
                find_ascii_case_insensitive(field_text, "n.d.", 0U) != std::string_view::npos ||
                find_ascii_case_insensitive(field_text, "in press", 0U) != std::string_view::npos;
            if (!explicit_no_date) {
                append_finding(report, CitationFindingKind::missing_field, reference.start, reference.length,
                               reference.text,
                               "No publication year was detected in this bibliography entry.");
            }
        } else {
            const auto after_year = field_text.substr(*year + 4U);
            const bool title_after_year = std::any_of(after_year.begin(), after_year.end(), [](char byte) {
                return std::isalpha(static_cast<unsigned char>(byte)) != 0 ||
                       static_cast<unsigned char>(byte) >= 0x80U;
            });
            const auto before_year = field_text.substr(0U, *year);
            const auto separators_before_year =
                static_cast<std::size_t>(std::count(before_year.begin(), before_year.end(), '.'));
            if (!title_after_year && separators_before_year < 2U) {
                append_finding(report, CitationFindingKind::missing_field, reference.start, reference.length,
                               reference.text,
                               "No title-like text was detected around the publication year.");
            }
            const auto author_text = trim(field_text.substr(0U, *year));
            if (author_text.empty() || !ascii_author_start(author_text)) {
                append_finding(report, CitationFindingKind::missing_field, reference.start, reference.length,
                               reference.text,
                               "An author or responsible organization could not be identified.");
            }
        }
    }

    std::size_t numbered_entry_count = 0;
    std::size_t unnumbered_entry_count = 0;
    int smallest_reference_number = std::numeric_limits<int>::max();
    int largest_reference_number = 0;
    for (const auto& reference : references) {
        if (reference.number.has_value()) {
            ++numbered_entry_count;
            smallest_reference_number = std::min(smallest_reference_number, *reference.number);
            largest_reference_number = std::max(largest_reference_number, *reference.number);
        } else {
            ++unnumbered_entry_count;
        }
    }
    if (numbered_entry_count != 0U && unnumbered_entry_count != 0U) {
        append_finding(report, CitationFindingKind::inconsistent_formatting, reference_begin, 0U, {},
                       "The bibliography mixes numbered and unnumbered entries.");
    }
    if (numbered_entry_count > 1U && static_cast<std::uint64_t>(largest_reference_number) -
                                             static_cast<std::uint64_t>(smallest_reference_number) + 1U >
                                         numbered_entry_count) {
        append_finding(report, CitationFindingKind::inconsistent_formatting, reference_begin, 0U, {},
                       "Numbered bibliography entries skip one or more reference numbers.");
    }

    const auto body_length = reference_heading_index.has_value() ? reference_begin : text.size();
    const auto body = text.substr(0, body_length);
    std::size_t numeric_citations = 0;
    std::size_t author_year_citations = 0;
    std::size_t citation_targets_checked = 0;
    constexpr auto kNoClosingDelimiter = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> next_square_close(body.size() + 1U, kNoClosingDelimiter);
    std::vector<std::uint32_t> next_parenthesis_close(body.size() + 1U, kNoClosingDelimiter);
    for (std::size_t position = body.size(); position > 0U; --position) {
        const auto index = position - 1U;
        if ((index & 0x3fffU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Citation auditing was cancelled."};
        }
        next_square_close[index] = next_square_close[index + 1U];
        next_parenthesis_close[index] = next_parenthesis_close[index + 1U];
        if (body[index] == ']') {
            next_square_close[index] = static_cast<std::uint32_t>(index);
        } else if (body[index] == ')') {
            next_parenthesis_close[index] = static_cast<std::uint32_t>(index);
        }
    }
    for (std::size_t index = 0; index < body.size(); ++index) {
        if ((index & 0x3fffU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Citation auditing was cancelled."};
        }
        if (body[index] == '[') {
            const auto close_index =
                index + 1U < body.size() ? next_square_close[index + 1U] : kNoClosingDelimiter;
            if (close_index != kNoClosingDelimiter && close_index - index <= 256U) {
                const auto close = static_cast<std::size_t>(close_index);
                std::vector<int> numbers;
                if (citation_number_list(body.substr(index + 1U, close - index - 1U), numbers)) {
                    if (numbers.size() > 1'000'000U - citation_targets_checked) {
                        return OperationError{
                            OperationErrorCode::invalid_input,
                            "Citation Auditor accepts at most one million numeric citation targets."};
                    }
                    citation_targets_checked += numbers.size();
                    ++report.citation_count;
                    ++numeric_citations;
                    for (const auto number : numbers) {
                        cited_numbers.insert(number);
                        if (numbered_references.find(number) == numbered_references.end()) {
                            append_finding(report, CitationFindingKind::missing_reference, index,
                                           close - index + 1U,
                                           std::string(body.substr(index, close - index + 1U)),
                                           "Citation number " + std::to_string(number) +
                                               " has no matching numbered bibliography entry.");
                        }
                    }
                    index = close;
                }
            }
        }
        if (body[index] == '(') {
            const auto close_index =
                index + 1U < body.size() ? next_parenthesis_close[index + 1U] : kNoClosingDelimiter;
            if (close_index != kNoClosingDelimiter && close_index - index <= 256U) {
                const auto close = static_cast<std::size_t>(close_index);
                const auto inside = body.substr(index + 1U, close - index - 1U);
                std::size_t group_start = 0;
                std::string group_surname;
                bool has_author_year = false;
                while (group_start <= inside.size()) {
                    const auto separator = inside.find(';', group_start);
                    const auto group_end = separator == std::string_view::npos ? inside.size() : separator;
                    const auto group = inside.substr(group_start, group_end - group_start);
                    std::size_t year_search = 0;
                    while (year_search < group.size()) {
                        const auto year = find_year(group.substr(year_search));
                        if (!year.has_value()) {
                            break;
                        }
                        const auto year_position = year_search + *year;
                        auto key = make_author_year_key(group, year_position);
                        if (!key.has_value() && !group_surname.empty()) {
                            key = group_surname + "|" + std::string(group.substr(year_position, 4U));
                        }
                        if (!key.has_value()) {
                            key = preceding_author_year_key(body, index, group.substr(year_position, 4U));
                        }
                        if (key.has_value()) {
                            has_author_year = true;
                            const auto delimiter = key->find('|');
                            if (delimiter != std::string::npos) {
                                group_surname = key->substr(0, delimiter);
                            }
                            ++report.citation_count;
                            ++author_year_citations;
                            cited_author_year.insert(*key);
                            if (author_year_references.find(*key) == author_year_references.end()) {
                                append_finding(
                                    report, CitationFindingKind::missing_reference, index, close - index + 1U,
                                    std::string(body.substr(index, close - index + 1U)),
                                    "This author-year citation has no matching first-author and year "
                                    "entry in the bibliography.");
                            }
                        }
                        year_search = year_position + 4U;
                    }
                    if (separator == std::string_view::npos) {
                        break;
                    }
                    group_start = separator + 1U;
                }
                if (has_author_year) {
                    index = close;
                }
            }
        }
    }

    if (numeric_citations > 0U && author_year_citations > 0U) {
        report.citation_style = CitationStyle::mixed;
        append_finding(report, CitationFindingKind::inconsistent_formatting, 0, 0, {},
                       "Both numeric and author-year citation styles appear in the document.");
    } else if (numeric_citations > 0U) {
        report.citation_style = CitationStyle::numeric;
    } else if (author_year_citations > 0U) {
        report.citation_style = CitationStyle::author_year;
    }

    if (report.citation_style == CitationStyle::numeric && numbered_entry_count == 0U &&
        unnumbered_entry_count != 0U) {
        append_finding(report, CitationFindingKind::inconsistent_formatting, reference_begin, 0U, {},
                       "Numeric in-text citations are paired with an unnumbered author-year bibliography.");
    } else if (report.citation_style == CitationStyle::author_year && numbered_entry_count != 0U &&
               unnumbered_entry_count == 0U) {
        append_finding(report, CitationFindingKind::inconsistent_formatting, reference_begin, 0U, {},
                       "Author-year in-text citations are paired with a numbered bibliography.");
    }

    for (const auto& reference : references) {
        bool uncited = false;
        switch (report.citation_style) {
        case CitationStyle::unknown:
            uncited = true;
            break;
        case CitationStyle::numeric:
            uncited =
                reference.number.has_value() && cited_numbers.find(*reference.number) == cited_numbers.end();
            break;
        case CitationStyle::author_year:
            uncited = reference.author_year.has_value() &&
                      cited_author_year.find(*reference.author_year) == cited_author_year.end();
            break;
        case CitationStyle::mixed:
            uncited = (reference.number.has_value() || reference.author_year.has_value()) &&
                      (!reference.number.has_value() ||
                       cited_numbers.find(*reference.number) == cited_numbers.end()) &&
                      (!reference.author_year.has_value() ||
                       cited_author_year.find(*reference.author_year) == cited_author_year.end());
            break;
        }
        if (uncited) {
            append_finding(report, CitationFindingKind::uncited_reference, reference.start, reference.length,
                           reference.text,
                           reference.number.has_value()
                               ? "This numbered bibliography entry is not cited in the document body."
                               : "This author-year bibliography entry is not cited in the document body.");
        }
    }

    const auto body_dois = find_dois(body, 0U);
    report.doi_count += body_dois.size();
    for (const auto& doi : body_dois) {
        if (!is_valid_doi(doi.value)) {
            append_finding(report, CitationFindingKind::invalid_doi, doi.offset, doi.value.size(),
                           std::string(doi.value),
                           "The DOI does not have a valid 10.<registrant>/<suffix> structure.");
        } else {
            const auto identifier = case_fold_utf8(doi.value);
            if (unique_dois.insert(identifier).second) {
                report.doi_identifiers.emplace_back(doi.value);
            }
        }
    }

    std::unordered_set<std::string> unique_urls;
    for (auto& url : find_urls(text)) {
        if (unique_urls.insert(url).second) {
            report.urls.push_back(std::move(url));
        }
    }

    return report;
}

std::string_view to_string(CitationStyle style) noexcept {
    switch (style) {
    case CitationStyle::unknown:
        return "unknown";
    case CitationStyle::numeric:
        return "numeric";
    case CitationStyle::author_year:
        return "author_year";
    case CitationStyle::mixed:
        return "mixed";
    }
    return "unknown";
}

std::string_view to_string(CitationFindingKind kind) noexcept {
    switch (kind) {
    case CitationFindingKind::missing_reference:
        return "missing_reference";
    case CitationFindingKind::uncited_reference:
        return "uncited_reference";
    case CitationFindingKind::duplicate_reference:
        return "duplicate_reference";
    case CitationFindingKind::invalid_doi:
        return "invalid_doi";
    case CitationFindingKind::missing_field:
        return "missing_field";
    case CitationFindingKind::inconsistent_formatting:
        return "inconsistent_formatting";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
