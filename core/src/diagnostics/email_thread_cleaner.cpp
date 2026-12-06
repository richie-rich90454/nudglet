// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_thread_cleaner.h"

#include <unicode/utf8.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Line {
    std::string_view text;
    std::string_view ending;
    std::size_t original_number{};
};

[[nodiscard]] bool ascii_space(char value) noexcept { return value == ' ' || value == '\t'; }

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && ascii_space(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && ascii_space(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string lowered;
    lowered.reserve(value.size());
    for (const auto character : value) {
        const auto byte = static_cast<unsigned char>(character);
        lowered.push_back(static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte));
    }
    return lowered;
}

[[nodiscard]] bool contains(std::string_view value, std::string_view needle) noexcept {
    return value.find(needle) != std::string_view::npos;
}

[[nodiscard]] bool is_quoted_line(std::string_view line) noexcept {
    line = trim(line);
    if (line.empty() || line.front() != '>') {
        return false;
    }
    while (!line.empty() && line.front() == '>') {
        line.remove_prefix(1);
        line = trim(line);
    }
    return true;
}

[[nodiscard]] bool is_reply_header(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    if (lowered.size() >= 8U && lowered.starts_with("on ") && lowered.ends_with("wrote:")) {
        return true;
    }
    return lowered.starts_with("-----original message-----") || lowered == "original message";
}

[[nodiscard]] bool is_forwarded_marker(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    return lowered == "begin forwarded message:" || lowered == "forwarded message" ||
           lowered == "---------- forwarded message ---------" || lowered == "----- forwarded message -----";
}

[[nodiscard]] bool is_forward_header(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::string_view headers[]{
        "from:", "sent:", "date:", "to:", "cc:", "bcc:", "subject:", "reply-to:", "attachments:"};
    return std::any_of(std::begin(headers), std::end(headers),
                       [lowered](std::string_view header) { return lowered.starts_with(header); });
}

[[nodiscard]] bool is_signature_marker(std::string_view line) noexcept { return trim(line) == "--"; }

[[nodiscard]] bool is_mobile_signature(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::string_view signatures[]{"sent from my iphone",  "sent from my ipad",
                                            "sent from my android", "sent from my samsung device",
                                            "get outlook for ios",  "sent from yahoo mail"};
    return std::any_of(std::begin(signatures), std::end(signatures),
                       [lowered](std::string_view signature) { return lowered == signature; });
}

[[nodiscard]] bool is_mailing_list_footer(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::string_view phrases[]{"you are receiving this email because you are subscribed",
                                         "you received this message because you are subscribed",
                                         "to unsubscribe from this mailing list",
                                         "to unsubscribe from this list",
                                         "manage your subscription",
                                         "update your email preferences",
                                         "view this email in your browser",
                                         "unsubscribe from this mailing list",
                                         "unsubscribe from this list"};
    return std::any_of(std::begin(phrases), std::end(phrases),
                       [lowered](std::string_view phrase) { return contains(lowered, phrase); });
}

[[nodiscard]] bool is_duplicate_footer_candidate(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::string_view markers[]{"confidentiality notice", "this email is confidential",
                                         "this e-mail is confidential", "copyright ", "all rights reserved"};
    return lowered.size() >= 24U &&
           std::any_of(std::begin(markers), std::end(markers),
                       [lowered](std::string_view marker) { return contains(lowered, marker); });
}

[[nodiscard]] bool is_blank(const Line& line) noexcept { return trim(line.text).empty(); }

void add_removal(std::vector<EmailThreadRemoval>& removals, EmailThreadRemovalKind kind,
                 const std::vector<Line>& lines, std::size_t start, std::size_t end) {
    if (start >= end || end > lines.size()) {
        return;
    }
    const auto first = lines[start].original_number;
    const auto last = lines[end - 1U].original_number;
    if (!removals.empty() && removals.back().kind == kind && removals.back().last_line + 1U == first) {
        removals.back().last_line = last;
        removals.back().removed_lines += end - start;
        return;
    }
    removals.push_back(EmailThreadRemoval{kind, first, last, end - start});
}

void erase_lines(std::vector<Line>& lines, std::vector<EmailThreadRemoval>& removals,
                 EmailThreadRemovalKind kind, std::size_t start, std::size_t end) {
    if (start >= end || end > lines.size()) {
        return;
    }
    add_removal(removals, kind, lines, start, end);
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(start),
                lines.begin() + static_cast<std::ptrdiff_t>(end));
}

[[nodiscard]] bool remove_quoted_history(std::vector<Line>& lines, std::vector<EmailThreadRemoval>& removals,
                                         std::stop_token stop_token) {
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) {
            return false;
        }
        if (is_reply_header(lines[index].text)) {
            erase_lines(lines, removals, EmailThreadRemovalKind::quoted_history, index, lines.size());
            return true;
        }
    }

    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) {
            return false;
        }
        --tail;
    }
    auto quote_start = tail;
    while (quote_start > 0U && is_quoted_line(lines[quote_start - 1U].text)) {
        if (stop_token.stop_requested()) {
            return false;
        }
        --quote_start;
    }
    if (tail - quote_start >= 2U && quote_start > 1U && is_blank(lines[quote_start - 1U])) {
        erase_lines(lines, removals, EmailThreadRemovalKind::quoted_history, quote_start, lines.size());
    }
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_forwarding_headers(std::vector<Line>& lines,
                                             std::vector<EmailThreadRemoval>& removals,
                                             std::stop_token stop_token) {
    std::vector<Line> retained;
    retained.reserve(lines.size());
    std::size_t index = 0;
    while (index < lines.size()) {
        if (stop_token.stop_requested()) {
            return false;
        }
        if (!is_forwarded_marker(lines[index].text)) {
            retained.push_back(lines[index]);
            ++index;
            continue;
        }
        const auto start = index;
        ++index;
        auto header_end = index;
        while (header_end < lines.size() && is_forward_header(lines[header_end].text)) {
            if (stop_token.stop_requested()) {
                return false;
            }
            ++header_end;
        }
        if (header_end == index) {
            // A separator without a recognizable forwarded header is ambiguous; keep it.
            retained.push_back(lines[start]);
            index = start + 1U;
            continue;
        }
        add_removal(removals, EmailThreadRemovalKind::forwarding_headers, lines, start, header_end);
        index = header_end;
    }
    lines = std::move(retained);
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_tail_from_first_match(std::vector<Line>& lines,
                                                std::vector<EmailThreadRemoval>& removals,
                                                EmailThreadRemovalKind kind, bool enabled,
                                                bool (*predicate)(std::string_view),
                                                std::stop_token stop_token) {
    if (!enabled) {
        return true;
    }
    const auto search_start = lines.size() > 40U ? lines.size() - 40U : 0U;
    for (std::size_t index = search_start; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) {
            return false;
        }
        if (predicate(lines[index].text)) {
            erase_lines(lines, removals, kind, index, lines.size());
            return true;
        }
    }
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_signatures(std::vector<Line>& lines, std::vector<EmailThreadRemoval>& removals,
                                     std::stop_token stop_token) {
    const auto search_start = lines.size() > 40U ? lines.size() - 40U : 0U;
    for (std::size_t index = search_start; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) {
            return false;
        }
        if (is_signature_marker(lines[index].text)) {
            erase_lines(lines, removals, EmailThreadRemovalKind::signature, index, lines.size());
            return true;
        }
    }
    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) {
            return false;
        }
        --tail;
    }
    if (tail > 0U && is_mobile_signature(lines[tail - 1U].text)) {
        erase_lines(lines, removals, EmailThreadRemovalKind::signature, tail - 1U, lines.size());
    }
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_duplicate_footers(std::vector<Line>& lines,
                                            std::vector<EmailThreadRemoval>& removals,
                                            std::stop_token stop_token) {
    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) {
            return false;
        }
        --tail;
    }
    if (tail < 2U || !is_duplicate_footer_candidate(lines[tail - 1U].text)) {
        return !stop_token.stop_requested();
    }
    auto footer_start = tail;
    while (footer_start > 0U && (is_blank(lines[footer_start - 1U]) ||
                                 is_duplicate_footer_candidate(lines[footer_start - 1U].text))) {
        if (stop_token.stop_requested()) {
            return false;
        }
        --footer_start;
    }

    std::unordered_set<std::string_view> seen;
    seen.reserve(tail - footer_start);
    std::vector<Line> retained;
    retained.reserve(lines.size());
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) {
            return false;
        }
        if (index >= footer_start && index < tail && is_duplicate_footer_candidate(lines[index].text) &&
            !seen.insert(trim(lines[index].text)).second) {
            add_removal(removals, EmailThreadRemovalKind::duplicate_footer, lines, index, index + 1U);
            continue;
        }
        retained.push_back(lines[index]);
    }
    lines = std::move(retained);
    return !stop_token.stop_requested();
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Email Thread Cleaner was cancelled."};
}

} // namespace

std::string_view to_string(EmailThreadRemovalKind kind) noexcept {
    switch (kind) {
    case EmailThreadRemovalKind::quoted_history:
        return "quoted_history";
    case EmailThreadRemovalKind::signature:
        return "signature";
    case EmailThreadRemovalKind::forwarding_headers:
        return "forwarding_headers";
    case EmailThreadRemovalKind::duplicate_footer:
        return "duplicate_footer";
    case EmailThreadRemovalKind::mailing_list_boilerplate:
        return "mailing_list_boilerplate";
    }
    return "unknown";
}

OperationResult<EmailThreadCleanerReport> clean_email_thread(std::string_view text,
                                                             const EmailThreadCleanerOptions& options,
                                                             std::stop_token stop_token) {
    if (text.size() > kEmailThreadCleanerMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Email Thread Cleaner accepts up to 1 MiB of UTF-8 text per operation."};
    }
    if (stop_token.stop_requested()) {
        return cancelled_error();
    }

    const auto byte_length = static_cast<int32_t>(text.size());
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    for (int32_t offset = 0; offset < byte_length;) {
        if ((offset & 0x0FFF) == 0 && stop_token.stop_requested()) {
            return cancelled_error();
        }
        const auto byte_offset = offset;
        UChar32 code_point = 0;
        U8_NEXT(bytes, offset, byte_length, code_point);
        if (code_point < 0) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Email Thread Cleaner requires valid UTF-8 text; an invalid sequence starts at byte " +
                    std::to_string(byte_offset) + "."};
        }
    }

    std::vector<Line> lines;
    std::size_t line_start = 0;
    std::size_t line_number = 1;
    for (std::size_t index = 0; index < text.size();) {
        if (stop_token.stop_requested()) {
            return cancelled_error();
        }
        if (text[index] != '\r' && text[index] != '\n') {
            ++index;
            continue;
        }
        if (lines.size() >= kEmailThreadCleanerMaximumLines) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Email Thread Cleaner accepts up to 100,000 lines per operation."};
        }
        const auto ending_start = index;
        if (text[index] == '\r' && index + 1U < text.size() && text[index + 1U] == '\n') {
            index += 2U;
        } else {
            ++index;
        }
        lines.push_back(Line{text.substr(line_start, ending_start - line_start),
                             text.substr(ending_start, index - ending_start), line_number++});
        line_start = index;
    }
    if (line_start < text.size() || lines.empty()) {
        if (lines.size() >= kEmailThreadCleanerMaximumLines) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Email Thread Cleaner accepts up to 100,000 lines per operation."};
        }
        lines.push_back(Line{text.substr(line_start), {}, line_number});
    }

    std::vector<EmailThreadRemoval> removals;
    if (options.remove_quoted_history && !remove_quoted_history(lines, removals, stop_token)) {
        return cancelled_error();
    }
    if (options.remove_forwarding_headers && !remove_forwarding_headers(lines, removals, stop_token)) {
        return cancelled_error();
    }
    if (options.remove_signatures && !remove_signatures(lines, removals, stop_token)) {
        return cancelled_error();
    }
    if (!remove_tail_from_first_match(lines, removals, EmailThreadRemovalKind::mailing_list_boilerplate,
                                      options.remove_mailing_list_boilerplate, is_mailing_list_footer,
                                      stop_token)) {
        return cancelled_error();
    }
    if (options.remove_duplicate_footers && !remove_duplicate_footers(lines, removals, stop_token)) {
        return cancelled_error();
    }
    std::stable_sort(removals.begin(), removals.end(),
                     [](const auto& left, const auto& right) { return left.first_line < right.first_line; });

    std::string cleaned;
    cleaned.reserve(text.size());
    std::size_t removed_lines = 0;
    for (const auto& line : lines) {
        if (stop_token.stop_requested()) {
            return cancelled_error();
        }
        cleaned.append(line.text);
        cleaned.append(line.ending);
    }
    for (const auto& removal : removals) {
        removed_lines += removal.removed_lines;
    }
    const auto output_bytes = cleaned.size();
    return EmailThreadCleanerReport{std::move(cleaned), text.size(), output_bytes, removed_lines,
                                    std::move(removals)};
}

} // namespace nudglet::diagnostics
