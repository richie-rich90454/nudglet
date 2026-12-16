// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_thread_cleaner.h"

#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Line {
    std::string_view text;
    std::string_view ending;
    std::size_t original_number{};
    std::size_t original_byte_start{};
    std::size_t original_byte_end{};
};

struct ForwardHeaderBlock {
    std::size_t end{};
    std::size_t fields{};
    bool has_from{};
};

[[nodiscard]] bool ascii_space(char value) noexcept { return value == ' ' || value == '\t'; }

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && ascii_space(value.front())) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && ascii_space(value.back())) {
        value.remove_suffix(1U);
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

[[nodiscard]] std::string canonical_line(std::string_view value) {
    value = trim(value);
    std::string result;
    result.reserve(value.size());
    bool previous_space = false;
    for (const auto character : value) {
        if (ascii_space(character)) {
            if (!previous_space) result.push_back(' ');
            previous_space = true;
        } else {
            const auto byte = static_cast<unsigned char>(character);
            result.push_back(static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte));
            previous_space = false;
        }
    }
    return result;
}

[[nodiscard]] bool contains(std::string_view value, std::string_view needle) noexcept {
    return value.find(needle) != std::string_view::npos;
}

[[nodiscard]] bool is_blank(const Line& line) noexcept { return trim(line.text).empty(); }

[[nodiscard]] bool is_quoted_line(std::string_view line) noexcept {
    line = trim(line);
    if (line.empty() || line.front() != '>') return false;
    while (!line.empty() && line.front() == '>') {
        line.remove_prefix(1U);
        line = trim(line);
    }
    return true;
}

[[nodiscard]] bool is_reply_header(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    return lowered.size() >= 12U && lowered.starts_with("on ") && lowered.ends_with("wrote:");
}

[[nodiscard]] bool is_original_message_marker(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    return lowered == "-----original message-----" || lowered == "original message";
}

[[nodiscard]] std::string_view forwarded_marker_core(std::string_view line) noexcept {
    line = trim(line);
    if (line.empty()) return {};
    while (!line.empty() && (line.front() == '-' || line.front() == '_')) line.remove_prefix(1U);
    while (!line.empty() && (line.back() == '-' || line.back() == '_')) line.remove_suffix(1U);
    return trim(line);
}

[[nodiscard]] bool is_forwarded_marker(std::string_view line) {
    const auto lowered = lower_ascii(forwarded_marker_core(line));
    return lowered == "begin forwarded message:" || lowered == "forwarded message" ||
           lowered == "forwarded message:";
}

[[nodiscard]] bool forward_header_name(std::string_view line, bool& is_from) {
    line = trim(line);
    const auto colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0U) return false;
    const auto name = lower_ascii(trim(line.substr(0U, colon)));
    constexpr std::array<std::string_view, 13U> names{
        "from", "sent", "date", "to", "cc", "bcc", "subject", "reply-to", "attachments",
        "message-id", "return-path", "organization", "mime-version"};
    const bool recognized = std::find(names.begin(), names.end(), name) != names.end() ||
                            name.starts_with("x-");
    is_from = name == "from";
    return recognized;
}

[[nodiscard]] ForwardHeaderBlock parse_forward_header_block(const std::vector<Line>& lines,
                                                            std::size_t start) {
    ForwardHeaderBlock result{start, 0U, false};
    auto index = start;
    std::size_t leading_blanks = 0U;
    bool previous_was_header = false;
    while (index < lines.size()) {
        if (is_blank(lines[index])) {
            if (result.fields == 0U && leading_blanks < 2U) {
                ++leading_blanks;
                ++index;
                continue;
            }
            break;
        }
        const auto value = trim(lines[index].text);
        if (!value.empty() && ascii_space(lines[index].text.front()) && previous_was_header) {
            ++index;
            continue;
        }
        bool is_from = false;
        if (!forward_header_name(lines[index].text, is_from)) break;
        ++result.fields;
        result.has_from = result.has_from || is_from;
        previous_was_header = true;
        ++index;
    }
    result.end = index;
    return result;
}

[[nodiscard]] bool is_signature_marker(std::string_view line) noexcept { return trim(line) == "--"; }

[[nodiscard]] bool is_mobile_signature(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::array<std::string_view, 9U> signatures{
        "sent from my iphone", "sent from my ipad", "sent from my android", "sent from my samsung device",
        "sent from my mobile device", "sent from outlook for ios", "get outlook for ios", "sent from yahoo mail",
        "sent from my pixel"};
    return std::find(signatures.begin(), signatures.end(), lowered) != signatures.end();
}

[[nodiscard]] bool is_mailing_list_footer(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    constexpr std::array<std::string_view, 19U> phrases{
        "you are receiving this email because", "you are receiving this message because",
        "you're receiving this email because", "you received this email because",
        "you received this message because", "to unsubscribe from this mailing list",
        "to unsubscribe from this list", "to unsubscribe from the mailing list",
        "to unsubscribe from the list", "to unsubscribe, click", "to unsubscribe click", "unsubscribe:",
        "manage your subscription", "manage subscription", "manage your preferences",
        "update your email preferences", "view this email in your browser", "view in browser",
        "list-unsubscribe:"};
    return std::any_of(phrases.begin(), phrases.end(),
                       [&lowered](std::string_view phrase) { return lowered.starts_with(phrase); }) ||
           lowered.starts_with("list-id:") || lowered.starts_with("list-help:") ||
           lowered.starts_with("list-post:");
}

[[nodiscard]] bool is_mail_footer_continuation(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    if (lowered.empty() || is_mailing_list_footer(line)) return true;
    constexpr std::array<std::string_view, 12U> prefixes{
        "http://", "https://", "mailto:", "<http://", "<https://", "click here", "click to ",
        "unsubscribe", "manage preferences", "list-unsubscribe:", "list-id:", "list-help:"};
    return std::any_of(prefixes.begin(), prefixes.end(),
                       [&lowered](std::string_view prefix) { return lowered.starts_with(prefix); });
}

[[nodiscard]] bool is_duplicate_footer_candidate(std::string_view line) {
    // Case folding plus space/tab collapsing keeps repeated legal notices comparable.
    const auto lowered = canonical_line(line);
    constexpr std::array<std::string_view, 5U> markers{
        "confidentiality notice", "this email is confidential", "this e-mail is confidential", "copyright ",
        "all rights reserved"};
    return std::any_of(markers.begin(), markers.end(),
                       [&lowered](std::string_view marker) { return contains(lowered, marker); });
}

[[nodiscard]] bool is_footer_continuation(std::string_view line) {
    const auto lowered = lower_ascii(trim(line));
    if (lowered.empty() || is_duplicate_footer_candidate(line)) return true;
    constexpr std::array<std::string_view, 10U> phrases{
        "if you are not the intended recipient", "if you received this message in error",
        "please notify the sender", "please delete this message", "you may not disclose",
        "unauthorized use", "do not distribute", "intended recipient only", "privileged and confidential",
        "this message may contain"};
    return std::any_of(phrases.begin(), phrases.end(),
                       [&lowered](std::string_view phrase) { return lowered.starts_with(phrase); });
}

void add_removal(std::vector<EmailThreadRemoval>& removals, EmailThreadRemovalKind kind,
                 const std::vector<Line>& lines, std::size_t start, std::size_t end) {
    if (start >= end || end > lines.size()) return;
    const auto first = lines[start].original_number;
    const auto last = lines[end - 1U].original_number;
    const auto byte_start = lines[start].original_byte_start;
    const auto byte_end = lines[end - 1U].original_byte_end;
    if (!removals.empty() && removals.back().kind == kind && removals.back().last_line + 1U == first &&
        removals.back().original_byte_end == byte_start) {
        removals.back().last_line = last;
        removals.back().removed_lines += end - start;
        removals.back().original_byte_end = byte_end;
        for (auto index = start; index < end; ++index) {
            removals.back().original_text.append(lines[index].text);
            removals.back().original_text.append(lines[index].ending);
        }
        return;
    }
    EmailThreadRemoval removal{kind, first, last, end - start, byte_start, byte_end, {}};
    for (auto index = start; index < end; ++index) {
        removal.original_text.append(lines[index].text);
        removal.original_text.append(lines[index].ending);
    }
    removals.push_back(std::move(removal));
}

void erase_lines(std::vector<Line>& lines, std::vector<EmailThreadRemoval>& removals,
                 EmailThreadRemovalKind kind, std::size_t start, std::size_t end) {
    if (start >= end || end > lines.size()) return;
    add_removal(removals, kind, lines, start, end);
    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(start),
                lines.begin() + static_cast<std::ptrdiff_t>(end));
}

[[nodiscard]] std::size_t quoted_block_end(const std::vector<Line>& lines, std::size_t header_index,
                                           std::stop_token stop_token) {
    auto cursor = header_index + 1U;
    std::size_t quote_lines = 0U;
    std::size_t last_quote = header_index;
    std::size_t leading_blanks = 0U;
    while (cursor < lines.size()) {
        if (stop_token.stop_requested()) return header_index;
        if (is_blank(lines[cursor])) {
            if (quote_lines == 0U && leading_blanks >= 2U) break;
            ++leading_blanks;
            ++cursor;
            continue;
        }
        if (is_quoted_line(lines[cursor].text)) {
            ++quote_lines;
            last_quote = cursor;
            leading_blanks = 0U;
            ++cursor;
            continue;
        }
        if (is_reply_header(lines[cursor].text) && quote_lines > 0U) {
            ++cursor;
            continue;
        }
        break;
    }
    return quote_lines >= 2U ? last_quote + 1U : header_index;
}

[[nodiscard]] bool remove_quoted_history(std::vector<Line>& lines,
                                         std::vector<EmailThreadRemoval>& removals,
                                         std::stop_token stop_token) {
    std::vector<Line> retained;
    retained.reserve(lines.size());
    std::size_t index = 0U;
    while (index < lines.size()) {
        if (stop_token.stop_requested()) return false;
        if (is_reply_header(lines[index].text)) {
            const auto end = quoted_block_end(lines, index, stop_token);
            if (end > index) {
                add_removal(removals, EmailThreadRemovalKind::quoted_history, lines, index, end);
                index = end;
                // The removed block already separates the surrounding text; drop one
                // redundant blank line instead of leaving two adjacent blanks.
                if (!retained.empty() && is_blank(retained.back()) && index < lines.size() &&
                    is_blank(lines[index])) {
                    ++index;
                }
                continue;
            }
        } else if (is_original_message_marker(lines[index].text)) {
            auto header_start = index + 1U;
            std::size_t skipped_blanks = 0U;
            while (header_start < lines.size() && is_blank(lines[header_start]) && skipped_blanks < 2U) {
                ++header_start;
                ++skipped_blanks;
            }
            const auto headers = parse_forward_header_block(lines, header_start);
            if (headers.has_from && headers.fields >= 2U) {
                add_removal(removals, EmailThreadRemovalKind::quoted_history,
                            lines, index, lines.size());
                index = lines.size();
                break;
            }
        }
        retained.push_back(lines[index]);
        ++index;
    }
    lines = std::move(retained);

    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) return false;
        --tail;
    }
    auto quote_start = tail;
    while (quote_start > 0U && is_quoted_line(lines[quote_start - 1U].text)) {
        if (stop_token.stop_requested()) return false;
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
    std::size_t index = 0U;
    while (index < lines.size()) {
        if (stop_token.stop_requested()) return false;
        if (!is_forwarded_marker(lines[index].text)) {
            retained.push_back(lines[index]);
            ++index;
            continue;
        }
        const auto block = parse_forward_header_block(lines, index + 1U);
        if (!block.has_from || block.fields < 2U) {
            retained.push_back(lines[index]);
            ++index;
            continue;
        }
        add_removal(removals, EmailThreadRemovalKind::forwarding_headers, lines, index, block.end);
        index = block.end;
    }
    lines = std::move(retained);
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_signatures(std::vector<Line>& lines,
                                     std::vector<EmailThreadRemoval>& removals,
                                     std::stop_token stop_token) {
    const auto search_start = lines.size() > 40U ? lines.size() - 40U : 0U;
    for (std::size_t index = search_start; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) return false;
        if (!is_signature_marker(lines[index].text)) continue;
        std::size_t nonblank_lines = 0U;
        std::size_t bytes = 0U;
        for (auto tail = index + 1U; tail < lines.size(); ++tail) {
            if (stop_token.stop_requested()) return false;
            if (!is_blank(lines[tail])) ++nonblank_lines;
            bytes += lines[tail].text.size() + lines[tail].ending.size();
        }
        if (nonblank_lines > 0U && nonblank_lines <= 10U && bytes <= 2048U) {
            erase_lines(lines, removals, EmailThreadRemovalKind::signature, index, lines.size());
            return true;
        }
    }

    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) return false;
        --tail;
    }
    if (tail > 0U && is_mobile_signature(lines[tail - 1U].text)) {
        erase_lines(lines, removals, EmailThreadRemovalKind::signature, tail - 1U, lines.size());
    }
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_mailing_list_boilerplate(std::vector<Line>& lines,
                                                   std::vector<EmailThreadRemoval>& removals,
                                                   std::stop_token stop_token) {
    const auto search_start = lines.size() > 40U ? lines.size() - 40U : 0U;
    for (std::size_t start = search_start; start < lines.size(); ++start) {
        if (stop_token.stop_requested()) return false;
        if (!is_mailing_list_footer(lines[start].text)) continue;
        std::size_t nonblank_lines = 0U;
        std::size_t bytes = 0U;
        bool recognized_tail = true;
        for (auto index = start; index < lines.size(); ++index) {
            if (stop_token.stop_requested()) return false;
            if (is_blank(lines[index])) continue;
            ++nonblank_lines;
            bytes += lines[index].text.size() + lines[index].ending.size();
            if (!is_mail_footer_continuation(lines[index].text)) recognized_tail = false;
        }
        if (recognized_tail && nonblank_lines <= 10U && bytes <= 2048U) {
            erase_lines(lines, removals, EmailThreadRemovalKind::mailing_list_boilerplate,
                        start, lines.size());
            return true;
        }
    }
    return !stop_token.stop_requested();
}

[[nodiscard]] bool remove_duplicate_footers(std::vector<Line>& lines,
                                            std::vector<EmailThreadRemoval>& removals,
                                            std::stop_token stop_token) {
    auto tail = lines.size();
    while (tail > 0U && is_blank(lines[tail - 1U])) {
        if (stop_token.stop_requested()) return false;
        --tail;
    }
    if (tail == 0U || (!is_duplicate_footer_candidate(lines[tail - 1U].text) &&
                       !is_footer_continuation(lines[tail - 1U].text))) {
        return !stop_token.stop_requested();
    }
    const auto lower_bound = tail > 40U ? tail - 40U : 0U;
    auto footer_start = tail;
    bool has_footer_marker = false;
    while (footer_start > lower_bound) {
        if (stop_token.stop_requested()) return false;
        const auto& line = lines[footer_start - 1U];
        if (!is_blank(line) && !is_footer_continuation(line.text)) break;
        has_footer_marker = has_footer_marker || is_duplicate_footer_candidate(line.text);
        --footer_start;
    }
    if (!has_footer_marker) return !stop_token.stop_requested();

    std::unordered_set<std::string> seen;
    seen.reserve(tail - footer_start);
    std::vector<Line> retained;
    retained.reserve(lines.size());
    for (std::size_t index = 0U; index < lines.size(); ++index) {
        if (stop_token.stop_requested()) return false;
        const bool in_footer = index >= footer_start && index < tail;
        const auto canonical = in_footer && !is_blank(lines[index]) && is_footer_continuation(lines[index].text)
                                   ? canonical_line(lines[index].text)
                                   : std::string{};
        if (!canonical.empty() && !seen.insert(canonical).second) {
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
    if (stop_token.stop_requested()) return cancelled_error();

    const auto byte_length = static_cast<int32_t>(text.size());
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(text.data());
    for (int32_t offset = 0; offset < byte_length;) {
        if ((offset & 0x0FFF) == 0 && stop_token.stop_requested()) return cancelled_error();
        const auto byte_offset = offset;
        UChar32 code_point = 0;
        U8_NEXT(bytes, offset, byte_length, code_point);
        if (code_point < 0) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Email Thread Cleaner requires valid UTF-8 text; an invalid sequence starts at byte " +
                    std::to_string(byte_offset) + "."};
        }
        if (code_point == 0) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Email Thread Cleaner does not accept NUL bytes; one occurs at byte " +
                                      std::to_string(byte_offset) + "."};
        }
    }

    std::vector<Line> lines;
    std::size_t line_start = 0U;
    std::size_t line_number = 1U;
    for (std::size_t index = 0U; index < text.size();) {
        if (stop_token.stop_requested()) return cancelled_error();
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
                             text.substr(ending_start, index - ending_start), line_number++, line_start, index});
        line_start = index;
    }
    if (line_start < text.size() || lines.empty()) {
        if (lines.size() >= kEmailThreadCleanerMaximumLines) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Email Thread Cleaner accepts up to 100,000 lines per operation."};
        }
        lines.push_back(Line{text.substr(line_start), {}, line_number, line_start, text.size()});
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
    if (options.remove_mailing_list_boilerplate &&
        !remove_mailing_list_boilerplate(lines, removals, stop_token)) {
        return cancelled_error();
    }
    if (options.remove_duplicate_footers && !remove_duplicate_footers(lines, removals, stop_token)) {
        return cancelled_error();
    }
    std::stable_sort(removals.begin(), removals.end(),
                     [](const auto& left, const auto& right) { return left.first_line < right.first_line; });

    std::string cleaned;
    cleaned.reserve(text.size());
    std::size_t removed_lines = 0U;
    for (const auto& line : lines) {
        if (stop_token.stop_requested()) return cancelled_error();
        cleaned.append(line.text);
        cleaned.append(line.ending);
    }
    for (const auto& removal : removals) removed_lines += removal.removed_lines;
    const auto output_bytes = cleaned.size();
    return EmailThreadCleanerReport{std::move(cleaned), text.size(), output_bytes, removed_lines,
                                    std::move(removals)};
}

} // namespace nudglet::diagnostics
