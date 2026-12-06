// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/text_compare.h"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/utext.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

inline constexpr std::size_t kMaximumGroupingGapTokens = 100'000;
inline constexpr std::int32_t kMaximumEditDistance = 2'048;
inline constexpr std::size_t kMaximumDiffWork = 20'000'000;
inline constexpr std::size_t kMaximumMergeConflictCount = 10'000;
inline constexpr std::size_t kMaximumMergeConflictPayloadBytes = 8U << 20U;

struct Token {
    std::size_t start{};
    std::size_t end{};
    std::string_view text;
};

struct CodePoint {
    UChar32 value{};
    std::size_t start{};
    std::size_t end{};
};

enum class EditOperation { equal, erase, insert };

struct TokenHunk {
    TextChange change;
    std::size_t original_token_end{};
    std::size_t revision_token_end{};
};

struct MergeCandidate {
    std::size_t original_offset{};
    std::size_t original_length{};
    std::string_view replacement;
};

[[nodiscard]] CodePoint decode_at(std::string_view text, std::size_t offset) noexcept {
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    auto cursor = static_cast<int32_t>(offset);
    UChar32 code_point = 0;
    U8_NEXT(utf8, cursor, static_cast<int32_t>(text.size()), code_point);
    return CodePoint{code_point, offset, static_cast<std::size_t>(cursor)};
}

[[nodiscard]] bool is_word_code_point(UChar32 code_point) noexcept {
    const auto category = u_charType(code_point);
    return u_isalnum(code_point) || code_point == U'_' || category == U_NON_SPACING_MARK ||
           category == U_COMBINING_SPACING_MARK || category == U_ENCLOSING_MARK;
}

[[nodiscard]] std::size_t previous_code_point_start(std::string_view text, std::size_t offset) noexcept {
    auto start = offset - 1U;
    while (start > 0U && (static_cast<std::uint8_t>(text[start]) & 0xc0U) == 0x80U) {
        --start;
    }
    return start;
}

[[nodiscard]] bool ascii_equal_case_insensitive(std::string_view text, std::string_view expected) noexcept {
    if (text.size() != expected.size()) {
        return false;
    }
    for (std::size_t index = 0; index < text.size(); ++index) {
        auto character = text[index];
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character + ('a' - 'A'));
        }
        if (character != expected[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_abbreviation_boundary(std::string_view text, std::size_t segment_end) noexcept {
    auto terminal_start = segment_end;
    while (terminal_start > 0U) {
        const auto previous_start = previous_code_point_start(text, terminal_start);
        if (!u_isUWhiteSpace(decode_at(text, previous_start).value)) {
            break;
        }
        terminal_start = previous_start;
    }
    if (terminal_start == 0U || text[terminal_start - 1U] != '.') {
        return false;
    }

    const auto period_start = terminal_start - 1U;
    auto word_start = period_start;
    while (word_start > 0U) {
        const auto character = text[word_start - 1U];
        if (!((character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
              character == '.')) {
            break;
        }
        --word_start;
    }
    const auto abbreviation = text.substr(word_start, terminal_start - word_start);
    constexpr std::array<std::string_view, 16> common_abbreviations{
        "mr.", "mrs.", "ms.",  "dr.",  "prof.", "rev.", "hon.", "sr.",
        "jr.", "st.",  "gen.", "sen.", "rep.",  "gov.", "lt.",  "col."};
    const bool common_abbreviation = std::any_of(
        common_abbreviations.begin(), common_abbreviations.end(),
        [&](std::string_view candidate) { return ascii_equal_case_insensitive(abbreviation, candidate); });
    const bool initial = abbreviation.size() == 2U && abbreviation[1] == '.' &&
                         ((abbreviation[0] >= 'A' && abbreviation[0] <= 'Z') ||
                          (abbreviation[0] >= 'a' && abbreviation[0] <= 'z'));
    if (!common_abbreviation && !initial) {
        return false;
    }

    auto next_start = segment_end;
    while (next_start < text.size()) {
        const auto next = decode_at(text, next_start);
        if (!u_isUWhiteSpace(next.value)) {
            return u_isupper(next.value);
        }
        next_start = next.end;
    }
    return false;
}

[[nodiscard]] bool is_line_break(UChar32 code_point) noexcept {
    return code_point == U'\n' || code_point == U'\r' || code_point == 0x2028 || code_point == 0x2029;
}

[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept {
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    auto cursor = int32_t{0};
    const auto length = static_cast<int32_t>(text.size());
    while (cursor < length) {
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, length, code_point);
        if (code_point < 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<OperationError> validate_input(std::string_view text, std::string_view name) {
    if (text.size() > kTextCompareMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              std::string(name) + " exceeds the 1 MiB text comparison limit."};
    }
    if (!is_valid_utf8(text)) {
        return OperationError{OperationErrorCode::invalid_input,
                              std::string(name) + " must contain valid UTF-8 text."};
    }
    return std::nullopt;
}

[[nodiscard]] bool add_token(std::vector<Token>& tokens, std::string_view text, std::size_t start,
                             std::size_t end) {
    if (start == end) {
        return true;
    }
    if (tokens.size() >= kTextCompareMaximumTokens) {
        return false;
    }
    tokens.push_back(Token{start, end, text.substr(start, end - start)});
    return true;
}

[[nodiscard]] OperationResult<std::vector<Token>> tokenize_words(std::string_view text,
                                                                 std::stop_token cancellation) {
    std::vector<Token> tokens;
    std::size_t cursor = 0;
    std::size_t scanned = 0;
    while (cursor < text.size()) {
        if ((scanned++ & 1023U) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        const auto first = decode_at(text, cursor);
        const auto category = is_word_code_point(first.value) ? 0 : (u_isUWhiteSpace(first.value) ? 1 : 2);
        auto end = first.end;
        while (end < text.size()) {
            if ((scanned++ & 1023U) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
            }
            const auto next = decode_at(text, end);
            const auto next_category =
                is_word_code_point(next.value) ? 0 : (u_isUWhiteSpace(next.value) ? 1 : 2);
            if (next_category != category) {
                break;
            }
            end = next.end;
        }
        if (!add_token(tokens, text, cursor, end)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Word-level comparison exceeds the 100,000-token limit."};
        }
        cursor = end;
    }
    return tokens;
}

[[nodiscard]] OperationResult<std::vector<Token>> tokenize_sentences(std::string_view text,
                                                                     std::stop_token cancellation) {
    std::vector<Token> tokens;
    UErrorCode status = U_ZERO_ERROR;
    auto* iterator = ubrk_open(UBRK_SENTENCE, "en", nullptr, 0, &status);
    if (U_FAILURE(status) || iterator == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize sentence boundary detection."};
    }
    const auto* text_data = text.empty() ? "" : text.data();
    auto* utf8 = utext_openUTF8(nullptr, text_data, static_cast<int64_t>(text.size()), &status);
    if (U_FAILURE(status) || utf8 == nullptr) {
        ubrk_close(iterator);
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not read UTF-8 text for sentence boundary detection."};
    }
    ubrk_setUText(iterator, utf8, &status);
    if (U_FAILURE(status)) {
        utext_close(utf8);
        ubrk_close(iterator);
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not set the sentence boundary text."};
    }

    auto segment_start = ubrk_first(iterator);
    for (auto segment_end = ubrk_next(iterator); segment_end != UBRK_DONE;
         segment_end = ubrk_next(iterator)) {
        if (cancellation.stop_requested()) {
            utext_close(utf8);
            ubrk_close(iterator);
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        if (is_abbreviation_boundary(text, static_cast<std::size_t>(segment_end))) {
            continue;
        }
        if (!add_token(tokens, text, static_cast<std::size_t>(segment_start),
                       static_cast<std::size_t>(segment_end))) {
            utext_close(utf8);
            ubrk_close(iterator);
            return OperationError{OperationErrorCode::invalid_input,
                                  "Sentence-level comparison exceeds the 100,000-token limit."};
        }
        segment_start = segment_end;
    }
    utext_close(utf8);
    ubrk_close(iterator);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not complete sentence boundary detection."};
    }
    return tokens;
}

[[nodiscard]] OperationResult<std::vector<Token>> tokenize_paragraphs(std::string_view text,
                                                                      std::stop_token cancellation) {
    std::vector<Token> tokens;
    std::size_t paragraph_start = 0;
    std::size_t cursor = 0;
    std::size_t consecutive_line_breaks = 0;
    std::size_t scanned = 0;
    while (cursor < text.size()) {
        if ((scanned++ & 1023U) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        const auto current = decode_at(text, cursor);
        if (is_line_break(current.value)) {
            cursor = current.end;
            if (current.value == U'\r' && cursor < text.size() && decode_at(text, cursor).value == U'\n') {
                cursor = decode_at(text, cursor).end;
            }
            ++consecutive_line_breaks;
            if (consecutive_line_breaks >= 2U) {
                if (!add_token(tokens, text, paragraph_start, cursor)) {
                    return OperationError{OperationErrorCode::invalid_input,
                                          "Paragraph-level comparison exceeds the 100,000-token limit."};
                }
                paragraph_start = cursor;
                consecutive_line_breaks = 0U;
            }
            continue;
        }

        if (consecutive_line_breaks > 0U && u_isUWhiteSpace(current.value)) {
            cursor = current.end;
            continue;
        }
        consecutive_line_breaks = 0U;
        cursor = current.end;
    }
    if (!add_token(tokens, text, paragraph_start, text.size())) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Paragraph-level comparison exceeds the 100,000-token limit."};
    }
    return tokens;
}

[[nodiscard]] OperationResult<std::vector<Token>>
tokenize(std::string_view text, TextCompareGranularity granularity, std::stop_token cancellation) {
    switch (granularity) {
    case TextCompareGranularity::word:
        return tokenize_words(text, cancellation);
    case TextCompareGranularity::sentence:
        return tokenize_sentences(text, cancellation);
    case TextCompareGranularity::paragraph:
        return tokenize_paragraphs(text, cancellation);
    }
    return OperationError{OperationErrorCode::invalid_input,
                          "The requested comparison granularity is invalid."};
}

[[nodiscard]] bool token_equal(const Token& left, const Token& right) noexcept {
    return left.text == right.text;
}

[[nodiscard]] OperationResult<std::vector<EditOperation>>
create_edit_script(const std::vector<Token>& original, const std::vector<Token>& revision,
                   std::stop_token cancellation) {
    const auto original_count = static_cast<std::int32_t>(original.size());
    const auto revision_count = static_cast<std::int32_t>(revision.size());
    const auto maximum_distance = std::min(original_count + revision_count, kMaximumEditDistance);
    std::vector<std::vector<std::int32_t>> trace;
    trace.reserve(static_cast<std::size_t>(maximum_distance) + 1U);
    std::size_t work = 0;
    std::int32_t found_distance = -1;

    for (std::int32_t distance = 0; distance <= maximum_distance; ++distance) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        std::vector<std::int32_t> current(static_cast<std::size_t>(2 * distance + 1), -1);
        for (std::int32_t diagonal = -distance; diagonal <= distance; diagonal += 2) {
            if (++work > kMaximumDiffWork) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Text comparison exceeds the 20-million-step safety limit."};
            }
            if ((work & 255U) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
            }
            std::int32_t x = 0;
            if (distance > 0) {
                const auto& previous = trace.back();
                if (diagonal == -distance) {
                    x = previous[static_cast<std::size_t>(diagonal + distance)];
                } else if (diagonal == distance) {
                    x = previous[static_cast<std::size_t>(diagonal + distance - 2)] + 1;
                } else {
                    const auto deletion_x = previous[static_cast<std::size_t>(diagonal + distance - 2)];
                    const auto insertion_x = previous[static_cast<std::size_t>(diagonal + distance)];
                    x = deletion_x < insertion_x ? insertion_x : deletion_x + 1;
                }
            }
            auto y = x - diagonal;
            if (x < 0 || y < 0 || x > original_count || y > revision_count) {
                continue;
            }
            while (
                x < original_count && y < revision_count &&
                token_equal(original[static_cast<std::size_t>(x)], revision[static_cast<std::size_t>(y)])) {
                ++x;
                ++y;
                if (++work > kMaximumDiffWork) {
                    return OperationError{OperationErrorCode::invalid_input,
                                          "Text comparison exceeds the 20-million-step safety limit."};
                }
                if ((work & 255U) == 0U && cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
                }
            }
            current[static_cast<std::size_t>(diagonal + distance)] = x;
            if (x == original_count && y == revision_count) {
                found_distance = distance;
                break;
            }
        }
        trace.push_back(std::move(current));
        if (found_distance >= 0) {
            break;
        }
    }

    if (found_distance < 0) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Text revisions differ by more than the 2,048-edit safety limit."};
    }

    std::vector<EditOperation> reversed;
    auto x = original_count;
    auto y = revision_count;
    for (std::int32_t distance = found_distance; distance > 0; --distance) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        const auto diagonal = x - y;
        const auto& previous = trace[static_cast<std::size_t>(distance - 1)];
        std::int32_t previous_diagonal = 0;
        if (diagonal == -distance ||
            (diagonal != distance && previous[static_cast<std::size_t>(diagonal + distance - 2)] <
                                         previous[static_cast<std::size_t>(diagonal + distance)])) {
            previous_diagonal = diagonal + 1;
        } else {
            previous_diagonal = diagonal - 1;
        }
        const auto previous_x = previous[static_cast<std::size_t>(previous_diagonal + distance - 1)];
        const auto previous_y = previous_x - previous_diagonal;
        while (x > previous_x && y > previous_y) {
            reversed.push_back(EditOperation::equal);
            --x;
            --y;
        }
        if (x == previous_x) {
            reversed.push_back(EditOperation::insert);
        } else {
            reversed.push_back(EditOperation::erase);
        }
        x = previous_x;
        y = previous_y;
    }
    while (x > 0 && y > 0) {
        reversed.push_back(EditOperation::equal);
        --x;
        --y;
    }
    std::reverse(reversed.begin(), reversed.end());
    return reversed;
}

[[nodiscard]] std::size_t byte_boundary(const std::vector<Token>& tokens, std::size_t token_index,
                                        std::size_t text_length) noexcept {
    return token_index >= tokens.size() ? text_length : tokens[token_index].start;
}

[[nodiscard]] OperationResult<std::vector<TextChange>>
build_hunks(std::string_view original, std::string_view revision, const std::vector<Token>& original_tokens,
            const std::vector<Token>& revision_tokens, const std::vector<EditOperation>& script,
            const TextCompareOptions& options, std::size_t& group_count) {
    std::vector<TokenHunk> hunks;
    std::size_t original_token = 0;
    std::size_t revision_token = 0;
    std::size_t next_group = 0;
    std::size_t previous_original_end = 0;
    std::size_t previous_revision_end = 0;
    bool have_previous = false;

    for (std::size_t operation_index = 0; operation_index < script.size();) {
        if ((operation_index & 255U) == 0U && options.cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
        }
        if (script[operation_index] == EditOperation::equal) {
            ++original_token;
            ++revision_token;
            ++operation_index;
            continue;
        }
        const auto original_token_start = original_token;
        const auto revision_token_start = revision_token;
        while (operation_index < script.size() && script[operation_index] != EditOperation::equal) {
            if (script[operation_index] == EditOperation::erase) {
                ++original_token;
            } else {
                ++revision_token;
            }
            ++operation_index;
        }

        const auto original_start = byte_boundary(original_tokens, original_token_start, original.size());
        const auto original_end = byte_boundary(original_tokens, original_token, original.size());
        const auto revision_start = byte_boundary(revision_tokens, revision_token_start, revision.size());
        const auto revision_end = byte_boundary(revision_tokens, revision_token, revision.size());
        const auto original_length = original_end - original_start;
        const auto revision_length = revision_end - revision_start;
        auto group_gap = std::numeric_limits<std::size_t>::max();
        if (have_previous) {
            group_gap = std::max(original_token_start - previous_original_end,
                                 revision_token_start - previous_revision_end);
        }
        if (!have_previous || group_gap > options.grouping_gap_tokens) {
            ++next_group;
        }
        auto kind = TextChangeKind::replacement;
        if (original_length == 0U) {
            kind = TextChangeKind::insertion;
        } else if (revision_length == 0U) {
            kind = TextChangeKind::deletion;
        }
        TextChange change{hunks.size() + 1U,
                          next_group,
                          kind,
                          original_start,
                          original_length,
                          revision_start,
                          revision_length,
                          std::string(original.substr(original_start, original_length)),
                          std::string(revision.substr(revision_start, revision_length))};
        hunks.push_back(TokenHunk{std::move(change), original_token, revision_token});
        previous_original_end = original_token;
        previous_revision_end = revision_token;
        have_previous = true;
    }
    group_count = next_group;
    std::vector<TextChange> changes;
    changes.reserve(hunks.size());
    for (auto& hunk : hunks) {
        changes.push_back(std::move(hunk.change));
    }
    return changes;
}

[[nodiscard]] std::optional<OperationError>
validate_report(std::string_view original, std::string_view revision, const TextCompareReport& report) {
    if (report.changes.size() > kTextCompareMaximumChanges || report.group_count > report.changes.size()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The comparison report exceeds the 10,000-change safety limit."};
    }
    if (report.original_bytes != original.size() || report.revision_bytes != revision.size()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The comparison report does not match these source text lengths."};
    }
    std::unordered_set<std::size_t> ids;
    ids.reserve(report.changes.size());
    std::string reconstructed;
    reconstructed.reserve(original.size());
    std::size_t original_cursor = 0;
    std::size_t revision_cursor = 0;
    for (const auto& change : report.changes) {
        if (change.id == 0U || !ids.insert(change.id).second || change.group_id == 0U ||
            change.group_id > report.group_count || change.original_offset < original_cursor ||
            change.revision_offset < revision_cursor || change.original_offset > original.size() ||
            change.original_length > original.size() - change.original_offset ||
            change.revision_offset > revision.size() ||
            change.revision_length > revision.size() - change.revision_offset ||
            original.substr(change.original_offset, change.original_length) != change.original_text ||
            revision.substr(change.revision_offset, change.revision_length) != change.revision_text) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The comparison report contains stale or invalid change spans."};
        }
        reconstructed.append(original.substr(original_cursor, change.original_offset - original_cursor));
        reconstructed.append(change.revision_text);
        original_cursor = change.original_offset + change.original_length;
        revision_cursor = change.revision_offset + change.revision_length;
    }
    reconstructed.append(original.substr(original_cursor));
    if (reconstructed != revision) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The comparison report does not reconstruct the supplied revision."};
    }
    return std::nullopt;
}

[[nodiscard]] bool changes_are_identical(const TextChange& left, const TextChange& right) noexcept {
    return left.original_offset == right.original_offset && left.original_length == right.original_length &&
           left.revision_text == right.revision_text;
}

[[nodiscard]] bool changes_overlap(const TextChange& left, const TextChange& right) noexcept {
    const auto left_end = left.original_offset + left.original_length;
    const auto right_end = right.original_offset + right.original_length;
    if (left.original_length == 0U && right.original_length == 0U) {
        return left.original_offset == right.original_offset;
    }
    if (left.original_length == 0U) {
        return left.original_offset >= right.original_offset && left.original_offset <= right_end;
    }
    if (right.original_length == 0U) {
        return right.original_offset >= left.original_offset && right.original_offset <= left_end;
    }
    return left.original_offset < right_end && right.original_offset < left_end;
}

[[nodiscard]] std::string conflict_side_text(std::string_view base, const TextChange& change,
                                             std::size_t conflict_start, std::size_t conflict_end) {
    const auto change_end = change.original_offset + change.original_length;
    std::string text;
    text.reserve(conflict_end - conflict_start - change.original_length + change.revision_length);
    text.append(base.substr(conflict_start, change.original_offset - conflict_start));
    text.append(change.revision_text);
    text.append(base.substr(change_end, conflict_end - change_end));
    return text;
}

} // namespace

std::string_view to_string(TextCompareGranularity granularity) noexcept {
    switch (granularity) {
    case TextCompareGranularity::word:
        return "word";
    case TextCompareGranularity::sentence:
        return "sentence";
    case TextCompareGranularity::paragraph:
        return "paragraph";
    }
    return "unknown";
}

std::string_view to_string(TextChangeKind kind) noexcept {
    switch (kind) {
    case TextChangeKind::insertion:
        return "insertion";
    case TextChangeKind::deletion:
        return "deletion";
    case TextChangeKind::replacement:
        return "replacement";
    }
    return "unknown";
}

OperationResult<TextCompareReport> compare_text_revisions(std::string_view original,
                                                          std::string_view revision,
                                                          const TextCompareOptions& options) {
    if (options.cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
    }
    if (const auto error = validate_input(original, "The original revision"); error.has_value()) {
        return *error;
    }
    if (const auto error = validate_input(revision, "The comparison revision"); error.has_value()) {
        return *error;
    }
    if (options.grouping_gap_tokens > kMaximumGroupingGapTokens) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The change grouping gap exceeds the 100,000-token limit."};
    }
    auto original_tokens_result = tokenize(original, options.granularity, options.cancellation);
    if (const auto* error = std::get_if<OperationError>(&original_tokens_result)) {
        return *error;
    }
    auto revision_tokens_result = tokenize(revision, options.granularity, options.cancellation);
    if (const auto* error = std::get_if<OperationError>(&revision_tokens_result)) {
        return *error;
    }
    const auto& original_tokens = std::get<std::vector<Token>>(original_tokens_result);
    const auto& revision_tokens = std::get<std::vector<Token>>(revision_tokens_result);
    auto script_result = create_edit_script(original_tokens, revision_tokens, options.cancellation);
    if (const auto* error = std::get_if<OperationError>(&script_result)) {
        return *error;
    }
    TextCompareReport report;
    report.original_bytes = original.size();
    report.revision_bytes = revision.size();
    report.granularity = options.granularity;
    auto hunks_result =
        build_hunks(original, revision, original_tokens, revision_tokens,
                    std::get<std::vector<EditOperation>>(script_result), options, report.group_count);
    if (const auto* error = std::get_if<OperationError>(&hunks_result)) {
        return *error;
    }
    report.changes = std::get<std::vector<TextChange>>(std::move(hunks_result));
    return report;
}

OperationResult<TextMergePreview> preview_text_merge(std::string_view original, std::string_view revision,
                                                     const TextCompareReport& report,
                                                     std::span<const std::size_t> accepted_change_ids,
                                                     std::span<const std::size_t> accepted_group_ids) {
    if (const auto error = validate_input(original, "The original revision"); error.has_value()) {
        return *error;
    }
    if (const auto error = validate_input(revision, "The comparison revision"); error.has_value()) {
        return *error;
    }
    if (const auto error = validate_report(original, revision, report); error.has_value()) {
        return *error;
    }
    if (accepted_change_ids.size() > report.changes.size() ||
        accepted_group_ids.size() > report.group_count) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selection contains more identifiers than the comparison report."};
    }
    std::unordered_set<std::size_t> accepted_ids(accepted_change_ids.begin(), accepted_change_ids.end());
    std::unordered_set<std::size_t> accepted_groups(accepted_group_ids.begin(), accepted_group_ids.end());
    std::unordered_set<std::size_t> valid_ids;
    std::unordered_set<std::size_t> valid_groups;
    for (const auto& change : report.changes) {
        valid_ids.insert(change.id);
        valid_groups.insert(change.group_id);
    }
    if (std::any_of(accepted_ids.begin(), accepted_ids.end(),
                    [&](std::size_t id) { return !valid_ids.contains(id); }) ||
        std::any_of(accepted_groups.begin(), accepted_groups.end(),
                    [&](std::size_t id) { return !valid_groups.contains(id); })) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The requested change or group identifier is not present in the report."};
    }

    TextMergePreview preview;
    preview.merged_text.reserve(std::max(original.size(), revision.size()));
    std::size_t original_cursor = 0;
    for (const auto& change : report.changes) {
        const bool accepted = accepted_ids.contains(change.id) || accepted_groups.contains(change.group_id);
        preview.merged_text.append(
            original.substr(original_cursor, change.original_offset - original_cursor));
        preview.merged_text.append(accepted ? change.revision_text : change.original_text);
        original_cursor = change.original_offset + change.original_length;
        if (accepted) {
            ++preview.accepted_change_count;
        } else {
            ++preview.rejected_change_count;
        }
    }
    preview.merged_text.append(original.substr(original_cursor));
    return preview;
}

OperationResult<TextThreeWayMergeReport> merge_text_revisions(std::string_view base, std::string_view local,
                                                              std::string_view incoming,
                                                              const TextCompareOptions& options) {
    const auto local_comparison = compare_text_revisions(base, local, options);
    if (const auto* error = std::get_if<OperationError>(&local_comparison)) {
        return *error;
    }
    const auto incoming_comparison = compare_text_revisions(base, incoming, options);
    if (const auto* error = std::get_if<OperationError>(&incoming_comparison)) {
        return *error;
    }
    const auto& local_report = std::get<TextCompareReport>(local_comparison);
    const auto& incoming_report = std::get<TextCompareReport>(incoming_comparison);

    std::vector<bool> local_conflicts(local_report.changes.size(), false);
    std::vector<bool> incoming_conflicts(incoming_report.changes.size(), false);
    std::vector<bool> incoming_duplicates(incoming_report.changes.size(), false);
    TextThreeWayMergeReport report;
    std::size_t first_candidate = 0;
    std::size_t overlap_checks = 0;
    std::size_t conflict_payload_bytes = 0;
    for (std::size_t local_index = 0; local_index < local_report.changes.size(); ++local_index) {
        const auto& local_change = local_report.changes[local_index];
        const auto local_end = local_change.original_offset + local_change.original_length;
        while (first_candidate < incoming_report.changes.size()) {
            const auto& incoming_change = incoming_report.changes[first_candidate];
            const auto incoming_end = incoming_change.original_offset + incoming_change.original_length;
            if (incoming_end >= local_change.original_offset) {
                break;
            }
            ++first_candidate;
        }
        for (auto incoming_index = first_candidate; incoming_index < incoming_report.changes.size();
             ++incoming_index) {
            const auto& incoming_change = incoming_report.changes[incoming_index];
            if (++overlap_checks > kMaximumDiffWork) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Three-way merge exceeds the 20-million-pair safety limit."};
            }
            if ((overlap_checks & 255U) == 0U && options.cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Text comparison was canceled."};
            }
            if (incoming_change.original_offset > local_end) {
                break;
            }
            if (changes_are_identical(local_change, incoming_change)) {
                incoming_duplicates[incoming_index] = true;
                continue;
            }
            if (!changes_overlap(local_change, incoming_change)) {
                continue;
            }
            local_conflicts[local_index] = true;
            incoming_conflicts[incoming_index] = true;
            const auto conflict_start =
                std::min(local_change.original_offset, incoming_change.original_offset);
            const auto conflict_end =
                std::max(local_change.original_offset + local_change.original_length,
                         incoming_change.original_offset + incoming_change.original_length);
            const auto conflict_length = conflict_end - conflict_start;
            const auto local_text_length =
                conflict_length - local_change.original_length + local_change.revision_length;
            const auto incoming_text_length =
                conflict_length - incoming_change.original_length + incoming_change.revision_length;
            const auto conflict_payload_length = conflict_length + local_text_length + incoming_text_length;
            if (report.conflicts.size() >= kMaximumMergeConflictCount ||
                conflict_payload_length > kMaximumMergeConflictPayloadBytes - conflict_payload_bytes) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Three-way merge conflict details exceed the 10,000-conflict or 8 MiB "
                                      "output limit."};
            }
            conflict_payload_bytes += conflict_payload_length;
            report.conflicts.push_back(
                TextMergeConflict{conflict_start, conflict_length, local_change.id, incoming_change.id,
                                  std::string(base.substr(conflict_start, conflict_length)),
                                  conflict_side_text(base, local_change, conflict_start, conflict_end),
                                  conflict_side_text(base, incoming_change, conflict_start, conflict_end)});
        }
    }

    std::vector<MergeCandidate> candidates;
    for (std::size_t index = 0; index < local_report.changes.size(); ++index) {
        if (local_conflicts[index]) {
            continue;
        }
        const auto& change = local_report.changes[index];
        candidates.push_back(
            MergeCandidate{change.original_offset, change.original_length, change.revision_text});
        ++report.applied_local_change_count;
    }
    for (std::size_t index = 0; index < incoming_report.changes.size(); ++index) {
        if (incoming_conflicts[index]) {
            continue;
        }
        ++report.applied_incoming_change_count;
        if (incoming_duplicates[index]) {
            continue;
        }
        const auto& change = incoming_report.changes[index];
        candidates.push_back(
            MergeCandidate{change.original_offset, change.original_length, change.revision_text});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
        return left.original_offset < right.original_offset;
    });
    report.merged_preview.reserve(base.size());
    std::size_t original_cursor = 0;
    for (const auto& candidate : candidates) {
        if (candidate.original_offset < original_cursor) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The merge produced overlapping changes after conflict resolution."};
        }
        report.merged_preview.append(
            base.substr(original_cursor, candidate.original_offset - original_cursor));
        report.merged_preview.append(candidate.replacement);
        original_cursor = candidate.original_offset + candidate.original_length;
    }
    report.merged_preview.append(base.substr(original_cursor));
    std::stable_sort(report.conflicts.begin(), report.conflicts.end(),
                     [](const auto& left, const auto& right) {
                         if (left.original_offset != right.original_offset) {
                             return left.original_offset < right.original_offset;
                         }
                         if (left.local_change_id != right.local_change_id) {
                             return left.local_change_id < right.local_change_id;
                         }
                         return left.incoming_change_id < right.incoming_change_id;
                     });
    return report;
}

} // namespace nudglet::diagnostics
