// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/natural_rewrite.h"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <unicode/utext.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <unicode/stringpiece.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct WordToken {
    std::size_t start{};
    std::size_t end{};
    std::string folded;
};

struct SentenceSpan {
    std::size_t first_word{};
    std::size_t last_word{};
    std::size_t start{};
    std::size_t end{};
};

struct PhraseRule {
    std::string_view original;
    std::string_view replacement;
    std::string_view explanation;
    bool safe_to_apply{true};
};

struct UTextGuard {
    UText* text{};
    ~UTextGuard() {
        if (text != nullptr) {
            utext_close(text);
        }
    }
};

constexpr std::array<PhraseRule, 9> kPhraseRules{{
    {"due to the fact that", "because", "Use the shorter equivalent phrase."},
    {"at this point in time", "now", "Replace the wordy time phrase with a direct adverb."},
    {"in the event that", "if", "Use the shorter conditional phrase."},
    {"in order to", "to", "Remove the unnecessary words before the infinitive."},
    {"for the purpose of", "for", "Use the shorter preposition when it keeps the same meaning."},
    {"a large number of", "many", "Replace the wordy quantity phrase with a concise equivalent.", false},
    {"has the ability to", "can", "Replace the wordy ability phrase with a direct verb."},
    {"make a decision", "decide", "Replace the nominal phrase with its direct verb."},
    {"in close proximity to", "near", "Replace the wordy location phrase with a direct preposition."},
}};

[[nodiscard]] std::string fold_case(std::string_view text) {
    auto unicode_text =
        icu::UnicodeString::fromUTF8(icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
    unicode_text.foldCase();
    std::string folded;
    unicode_text.toUTF8String(folded);
    return folded;
}

[[nodiscard]] std::size_t estimate_ascii_syllables(std::string_view word) noexcept {
    const auto is_vowel = [](char character) {
        return character == 'a' || character == 'e' || character == 'i' || character == 'o' ||
               character == 'u' || character == 'y';
    };
    std::size_t syllables = 0;
    bool previous_was_vowel = false;
    for (const char character : word) {
        const bool vowel = is_vowel(character);
        if (vowel && !previous_was_vowel) {
            ++syllables;
        }
        previous_was_vowel = vowel;
    }
    if (word.size() > 2 && word.back() == 'e' && syllables > 1 &&
        !(word.ends_with("le") && word.size() > 2 && !is_vowel(word[word.size() - 3]))) {
        --syllables;
    }
    return std::max<std::size_t>(syllables, 1);
}

[[nodiscard]] std::string ascii_lower_copy(std::string_view text) {
    std::string result(text);
    for (auto& character : result) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return result;
}

[[nodiscard]] char32_t code_point_before(const std::uint8_t* utf8, std::size_t byte_offset) noexcept {
    if (byte_offset == 0) {
        return 0;
    }
    int32_t cursor = static_cast<int32_t>(byte_offset);
    UChar32 code_point = 0;
    U8_PREV(utf8, 0, cursor, code_point);
    return code_point < 0 ? 0 : static_cast<char32_t>(code_point);
}

[[nodiscard]] char32_t code_point_at(const std::uint8_t* utf8, std::size_t byte_offset,
                                     std::size_t byte_length) noexcept {
    if (byte_offset >= byte_length) {
        return 0;
    }
    int32_t cursor = static_cast<int32_t>(byte_offset);
    UChar32 code_point = 0;
    U8_NEXT(utf8, cursor, static_cast<int32_t>(byte_length), code_point);
    return code_point < 0 ? 0 : static_cast<char32_t>(code_point);
}

[[nodiscard]] bool is_ascii_space(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\n' || character == '\r' ||
           character == '\f' || character == '\v';
}

[[nodiscard]] bool is_ascii_lower_letter(char character) noexcept {
    return character >= 'a' && character <= 'z';
}

[[nodiscard]] bool is_common_abbreviation_before_period(std::string_view text, std::size_t period_offset) {
    auto token_start = period_offset;
    while (token_start > 0 && !is_ascii_space(text[token_start - 1U])) {
        --token_start;
    }
    auto token = ascii_lower_copy(text.substr(token_start, period_offset - token_start));
    static constexpr std::array<std::string_view, 18> abbreviations{
        "e.g", "i.e", "mr",  "mrs", "ms", "dr",  "prof", "sr",   "jr",
        "st",  "vs",  "etc", "fig", "no", "inc", "ltd",  "dept", "approx"};
    if (token.size() == 1U && token[0] >= 'a' && token[0] <= 'z') {
        return true;
    }
    return std::find(abbreviations.begin(), abbreviations.end(), token) != abbreviations.end();
}

[[nodiscard]] std::vector<std::size_t> supplemental_lowercase_sentence_starts(std::string_view text) {
    std::vector<std::size_t> starts;
    for (std::size_t offset = 0; offset < text.size(); ++offset) {
        if (text[offset] != '.' && text[offset] != '?' && text[offset] != '!') {
            continue;
        }
        if (text[offset] == '.' && is_common_abbreviation_before_period(text, offset)) {
            continue;
        }
        if (text[offset] == '.' && offset > 0U && offset + 1U < text.size() && text[offset - 1U] >= '0' &&
            text[offset - 1U] <= '9' && text[offset + 1U] >= '0' && text[offset + 1U] <= '9') {
            continue;
        }

        auto next = offset + 1U;
        while (next < text.size() && is_ascii_space(text[next])) {
            ++next;
        }
        if (next == offset + 1U || next >= text.size()) {
            continue;
        }
        while (next < text.size() &&
               (text[next] == '\"' || text[next] == '\'' || text[next] == '(' || text[next] == '[')) {
            ++next;
        }
        if (next < text.size()) {
            auto cursor = static_cast<int32_t>(next);
            UChar32 code_point = 0;
            U8_NEXT(reinterpret_cast<const std::uint8_t*>(text.data()), cursor,
                    static_cast<int32_t>(text.size()), code_point);
            if (code_point >= 0 && u_islower(code_point)) starts.push_back(next);
        }
    }
    return starts;
}

[[nodiscard]] bool is_word_boundary_character(char32_t code_point) noexcept {
    const auto value = static_cast<UChar32>(code_point);
    const auto category = u_charType(value);
    return u_isalnum(value) || code_point == U'_' || category == U_NON_SPACING_MARK ||
           category == U_COMBINING_SPACING_MARK || category == U_ENCLOSING_MARK;
}

[[nodiscard]] bool phrase_has_word_boundaries(std::string_view text, const std::uint8_t* utf8,
                                              std::size_t start, std::size_t end) noexcept {
    const auto before = code_point_before(utf8, start);
    const auto after = code_point_at(utf8, end, text.size());
    return !is_word_boundary_character(before) && !is_word_boundary_character(after);
}

[[nodiscard]] bool only_unicode_whitespace(std::string_view text, std::size_t start,
                                           std::size_t end) noexcept {
    if (start >= end) {
        return false;
    }
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    auto cursor = static_cast<int32_t>(start);
    const auto byte_length = static_cast<int32_t>(text.size());
    while (cursor < static_cast<int32_t>(end)) {
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, byte_length, code_point);
        if (code_point < 0 || !u_isUWhiteSpace(code_point)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string apply_phrase_case(std::string_view source, std::string_view replacement) {
    bool has_letter = false;
    bool all_upper = true;
    for (const char character : source) {
        if (character >= 'A' && character <= 'Z') {
            has_letter = true;
        } else if (character >= 'a' && character <= 'z') {
            has_letter = true;
            all_upper = false;
        }
    }
    std::string result(replacement);
    if (has_letter && all_upper) {
        for (auto& character : result) {
            if (character >= 'a' && character <= 'z') {
                character = static_cast<char>(character - 'a' + 'A');
            }
        }
        return result;
    }
    if (!source.empty() && source.front() >= 'A' && source.front() <= 'Z' && !result.empty()) {
        if (result.front() >= 'a' && result.front() <= 'z') {
            result.front() = static_cast<char>(result.front() - 'a' + 'A');
        }
    }
    return result;
}

void append_finding(std::vector<NaturalRewriteFinding>& findings, bool& findings_truncated,
                    NaturalRewriteFinding finding) {
    if (findings.size() >= kNaturalRewriteMaximumFindings) {
        findings_truncated = true;
        return;
    }
    findings.push_back(std::move(finding));
}

[[nodiscard]] std::string finding_excerpt(std::string_view text, std::size_t start, std::size_t end) {
    return std::string(text.substr(start, end - start));
}

} // namespace

std::string_view to_string(NaturalRewriteFindingKind kind) noexcept {
    switch (kind) {
    case NaturalRewriteFindingKind::repeated_word:
        return "repeated_word";
    case NaturalRewriteFindingKind::repeated_sentence:
        return "repeated_sentence";
    case NaturalRewriteFindingKind::awkward_phrase:
        return "awkward_phrase";
    case NaturalRewriteFindingKind::long_sentence:
        return "long_sentence";
    case NaturalRewriteFindingKind::sentence_length_variation:
        return "sentence_length_variation";
    case NaturalRewriteFindingKind::style_consistency:
        return "style_consistency";
    }
    return "unknown";
}

OperationResult<NaturalRewriteReport> analyze_natural_rewrite(std::string_view text) {
    if (text.size() > kNaturalRewriteMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Natural Rewrite accepts up to 1 MiB of UTF-8 text per operation."};
    }

    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    const auto byte_length = static_cast<int32_t>(text.size());
    int32_t validation_offset = 0;
    while (validation_offset < byte_length) {
        const auto sequence_start = validation_offset;
        UChar32 code_point = 0;
        U8_NEXT(utf8, validation_offset, byte_length, code_point);
        if (code_point < 0) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Natural Rewrite requires valid UTF-8 text; an invalid sequence starts at byte " +
                    std::to_string(sequence_start) + "."};
        }
    }

    UText unicode_text = UTEXT_INITIALIZER;
    UErrorCode status = U_ZERO_ERROR;
    const auto* text_data = text.empty() ? "" : text.data();
    utext_openUTF8(&unicode_text, text_data, byte_length, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "Could not initialize UTF-8 text analysis."};
    }
    UTextGuard unicode_text_guard{&unicode_text};

    status = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> word_iterator(
        ubrk_open(UBRK_WORD, "en_US", nullptr, 0, &status), &ubrk_close);
    if (U_FAILURE(status) || !word_iterator) {
        return OperationError{OperationErrorCode::internal_error,
                              "Could not initialize word boundary analysis."};
    }
    status = U_ZERO_ERROR;
    ubrk_setUText(word_iterator.get(), &unicode_text, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error, "Could not read UTF-8 word boundaries."};
    }

    std::vector<WordToken> words;
    words.reserve(std::min<std::size_t>(text.size() / 4U + 1U, kNaturalRewriteMaximumWords));
    std::size_t syllable_count = 0;
    bool english_readability_supported = true;
    bool has_ascii_letter = false;
    auto word_start = ubrk_first(word_iterator.get());
    for (auto word_end = ubrk_next(word_iterator.get()); word_end != UBRK_DONE;
         word_start = word_end, word_end = ubrk_next(word_iterator.get())) {
        if (ubrk_getRuleStatus(word_iterator.get()) < UBRK_WORD_NUMBER) {
            continue;
        }
        if (words.size() >= kNaturalRewriteMaximumWords) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Natural Rewrite accepts up to 200,000 words per operation."};
        }

        const auto token_start = static_cast<std::size_t>(word_start);
        const auto token_end = static_cast<std::size_t>(word_end);
        const auto token_text = text.substr(token_start, token_end - token_start);
        std::string ascii_letters;
        auto token_cursor = static_cast<int32_t>(token_start);
        const auto token_limit = static_cast<int32_t>(token_end);
        while (token_cursor < token_limit) {
            UChar32 code_point = 0;
            U8_NEXT(utf8, token_cursor, token_limit, code_point);
            if (u_isalpha(code_point)) {
                if (code_point > 0x7F) {
                    english_readability_supported = false;
                } else {
                    auto character = static_cast<char>(code_point);
                    if (character >= 'A' && character <= 'Z') {
                        character = static_cast<char>(character - 'A' + 'a');
                    }
                    ascii_letters.push_back(character);
                    has_ascii_letter = true;
                }
            } else if (code_point > 0x7F && u_getCombiningClass(code_point) != 0) {
                english_readability_supported = false;
            }
        }
        const auto syllables = estimate_ascii_syllables(ascii_letters);
        syllable_count += syllables;
        words.push_back(WordToken{token_start, token_end, fold_case(token_text)});
    }
    word_iterator.reset();

    status = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> sentence_iterator(
        ubrk_open(UBRK_SENTENCE, "en_US", nullptr, 0, &status), &ubrk_close);
    if (U_FAILURE(status) || !sentence_iterator) {
        return OperationError{OperationErrorCode::internal_error,
                              "Could not initialize sentence boundary analysis."};
    }
    status = U_ZERO_ERROR;
    ubrk_setUText(sentence_iterator.get(), &unicode_text, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "Could not read UTF-8 sentence boundaries."};
    }

    std::vector<std::size_t> sentence_boundaries;
    sentence_boundaries.push_back(static_cast<std::size_t>(ubrk_first(sentence_iterator.get())));
    for (auto boundary = ubrk_next(sentence_iterator.get()); boundary != UBRK_DONE;
         boundary = ubrk_next(sentence_iterator.get())) {
        sentence_boundaries.push_back(static_cast<std::size_t>(boundary));
    }
    for (const auto boundary : supplemental_lowercase_sentence_starts(text)) {
        if (std::find(sentence_boundaries.begin(), sentence_boundaries.end(), boundary) ==
            sentence_boundaries.end()) {
            sentence_boundaries.push_back(boundary);
        }
    }
    std::sort(sentence_boundaries.begin(), sentence_boundaries.end());
    sentence_boundaries.erase(std::unique(sentence_boundaries.begin(), sentence_boundaries.end()),
                              sentence_boundaries.end());

    std::vector<SentenceSpan> sentences;
    std::vector<std::size_t> sentence_lengths;
    sentences.reserve(std::min<std::size_t>(words.size(), 4096U));
    sentence_lengths.reserve(std::min<std::size_t>(words.size(), 4096U));
    std::size_t word_cursor = 0;
    for (std::size_t boundary_index = 1; boundary_index < sentence_boundaries.size(); ++boundary_index) {
        const auto sentence_start = sentence_boundaries[boundary_index - 1U];
        const auto sentence_end = sentence_boundaries[boundary_index];
        while (word_cursor < words.size() && words[word_cursor].start < sentence_start) {
            ++word_cursor;
        }
        const auto first_word = word_cursor;
        while (word_cursor < words.size() && words[word_cursor].start < sentence_end) {
            ++word_cursor;
        }
        if (first_word == word_cursor) {
            continue;
        }
        if (sentences.size() >= kNaturalRewriteMaximumSentences) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Natural Rewrite accepts up to 100,000 sentences per operation."};
        }
        const auto start = words[first_word].start;
        const auto end = words[word_cursor - 1].end;
        sentences.push_back(SentenceSpan{first_word, word_cursor, start, end});
        sentence_lengths.push_back(word_cursor - first_word);
    }

    NaturalRewriteReport report;
    report.input_bytes = text.size();
    report.word_count = words.size();
    report.sentence_count = sentences.size();
    if (!sentence_lengths.empty()) {
        const auto total_words =
            std::accumulate(sentence_lengths.begin(), sentence_lengths.end(), std::size_t{0});
        report.average_sentence_words =
            static_cast<double>(total_words) / static_cast<double>(sentence_lengths.size());
        double squared_deviation_sum = 0.0;
        for (const auto sentence_length : sentence_lengths) {
            const auto deviation = static_cast<double>(sentence_length) - report.average_sentence_words;
            squared_deviation_sum += deviation * deviation;
        }
        report.sentence_length_standard_deviation =
            std::sqrt(squared_deviation_sum / static_cast<double>(sentence_lengths.size()));
    }
    if (english_readability_supported && has_ascii_letter && report.word_count > 0 &&
        report.sentence_count > 0) {
        const auto words_per_sentence =
            static_cast<double>(report.word_count) / static_cast<double>(report.sentence_count);
        const auto syllables_per_word =
            static_cast<double>(syllable_count) / static_cast<double>(report.word_count);
        report.flesch_reading_ease = 206.835 - 1.015 * words_per_sentence - 84.6 * syllables_per_word;
        report.flesch_kincaid_grade = 0.39 * words_per_sentence + 11.8 * syllables_per_word - 15.59;
    }

    std::unordered_map<std::string, std::size_t> seen_sentences;
    seen_sentences.reserve(std::min<std::size_t>(sentences.size(), kNaturalRewriteMaximumFindings));
    for (const auto& sentence : sentences) {
        if (sentence.last_word - sentence.first_word > 30U) {
            append_finding(
                report.findings, report.findings_truncated,
                NaturalRewriteFinding{
                    NaturalRewriteFindingKind::long_sentence, sentence.start, sentence.end - sentence.start,
                    finding_excerpt(text, sentence.start, sentence.end), "Consider splitting this sentence.",
                    "This sentence has more than 30 words; shorter sentences may be easier to follow.",
                    false});
        }
        std::string normalized_sentence;
        for (auto word_index = sentence.first_word; word_index < sentence.last_word; ++word_index) {
            if (!normalized_sentence.empty()) {
                normalized_sentence.push_back(' ');
            }
            normalized_sentence.append(words[word_index].folded);
        }
        const auto inserted = seen_sentences.emplace(std::move(normalized_sentence), sentence.start).second;
        if (!inserted) {
            append_finding(
                report.findings, report.findings_truncated,
                NaturalRewriteFinding{
                    NaturalRewriteFindingKind::repeated_sentence,
                    sentence.start,
                    sentence.end - sentence.start,
                    finding_excerpt(text, sentence.start, sentence.end),
                    {},
                    "This sentence repeats an earlier sentence; keep both if the repetition is intentional.",
                    false});
        }
        for (auto word_index = sentence.first_word + 1; word_index < sentence.last_word; ++word_index) {
            const auto& previous = words[word_index - 1];
            const auto& current = words[word_index];
            if (previous.folded == current.folded &&
                only_unicode_whitespace(text, previous.end, current.start)) {
                const bool safe_duplicate =
                    current.folded == "a" || current.folded == "an" || current.folded == "the";
                append_finding(report.findings, report.findings_truncated,
                               NaturalRewriteFinding{
                                   NaturalRewriteFindingKind::repeated_word,
                                   previous.end,
                                   current.end - previous.end,
                                   finding_excerpt(text, previous.end, current.end),
                                   {},
                                   safe_duplicate ? "Remove the adjacent repeated article."
                                                  : "Review this adjacent repetition; some repeated words "
                                                    "are grammatically valid.",
                                   safe_duplicate});
            }
        }
    }

    // Sentence-start capitalization is useful as a style signal, but is not
    // safe to normalize automatically because proper names and deliberate
    // lowercase styles are common. Only report minority cases when there is a
    // clear majority across at least three cased sentence starts.
    std::vector<std::pair<std::size_t, bool>> sentence_start_cases;
    sentence_start_cases.reserve(sentences.size());
    std::size_t lowercase_sentence_starts = 0;
    std::size_t uppercase_sentence_starts = 0;
    for (const auto& sentence : sentences) {
        const auto& first_word = words[sentence.first_word];
        auto cursor = static_cast<int32_t>(first_word.start);
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, static_cast<int32_t>(first_word.end), code_point);
        if (code_point < 0) {
            continue;
        }
        if (u_islower(code_point)) {
            sentence_start_cases.emplace_back(sentence.first_word, true);
            ++lowercase_sentence_starts;
        } else if (u_isupper(code_point) || u_istitle(code_point)) {
            sentence_start_cases.emplace_back(sentence.first_word, false);
            ++uppercase_sentence_starts;
        }
    }
    if (sentence_start_cases.size() >= 3U && lowercase_sentence_starts != uppercase_sentence_starts) {
        const bool lowercase_is_majority = lowercase_sentence_starts > uppercase_sentence_starts;
        for (const auto& [word_index, is_lowercase] : sentence_start_cases) {
            if (is_lowercase == lowercase_is_majority) {
                continue;
            }
            const auto& word = words[word_index];
            append_finding(report.findings, report.findings_truncated,
                           NaturalRewriteFinding{
                               NaturalRewriteFindingKind::style_consistency,
                               word.start,
                               word.end - word.start,
                               finding_excerpt(text, word.start, word.end),
                               {},
                               "Sentence-start capitalization differs from the prevailing style; review "
                               "whether the variation is intentional.",
                               false});
        }
    }

    const auto lowercase_text = ascii_lower_copy(text);
    for (const auto& rule : kPhraseRules) {
        std::size_t search_offset = 0;
        while (search_offset < lowercase_text.size()) {
            const auto match_start = lowercase_text.find(rule.original, search_offset);
            if (match_start == std::string::npos) {
                break;
            }
            const auto match_end = match_start + rule.original.size();
            search_offset = match_end;
            if (!phrase_has_word_boundaries(text, utf8, match_start, match_end)) {
                continue;
            }
            const auto original = text.substr(match_start, rule.original.size());
            append_finding(report.findings, report.findings_truncated,
                           NaturalRewriteFinding{NaturalRewriteFindingKind::awkward_phrase, match_start,
                                                 rule.original.size(), std::string(original),
                                                 apply_phrase_case(original, rule.replacement),
                                                 std::string(rule.explanation), rule.safe_to_apply});
        }
    }

    if (sentences.size() >= 3U && report.average_sentence_words > 0.0 &&
        report.sentence_length_standard_deviation / report.average_sentence_words > 0.75) {
        append_finding(report.findings, report.findings_truncated,
                       NaturalRewriteFinding{NaturalRewriteFindingKind::sentence_length_variation,
                                             0,
                                             text.size(),
                                             std::string(text),
                                             {},
                                             "Sentence lengths vary considerably; review the rhythm and keep "
                                             "the variation if it is intentional.",
                                             false});
    }

    std::stable_sort(report.findings.begin(), report.findings.end(), [](const auto& left, const auto& right) {
        if (left.byte_offset != right.byte_offset) {
            return left.byte_offset < right.byte_offset;
        }
        return left.byte_length > right.byte_length;
    });
    const auto is_edit_finding = [](NaturalRewriteFindingKind kind) {
        return kind == NaturalRewriteFindingKind::repeated_word ||
               kind == NaturalRewriteFindingKind::awkward_phrase;
    };
    for (std::size_t left_index = 0; left_index < report.findings.size(); ++left_index) {
        auto& left = report.findings[left_index];
        if (!is_edit_finding(left.kind)) {
            continue;
        }
        const auto left_end = left.byte_offset + left.byte_length;
        for (std::size_t right_index = left_index + 1U; right_index < report.findings.size(); ++right_index) {
            auto& right = report.findings[right_index];
            if (right.byte_offset >= left_end) {
                break;
            }
            if (!is_edit_finding(right.kind) || right.byte_offset + right.byte_length <= left.byte_offset ||
                (!left.safe_to_apply && !right.safe_to_apply)) {
                continue;
            }
            left.safe_to_apply = false;
            right.safe_to_apply = false;
            left.explanation +=
                " This suggestion overlaps another suggestion, so the preview leaves it for review.";
            right.explanation +=
                " This suggestion overlaps another suggestion, so the preview leaves it for review.";
        }
    }
    std::size_t source_cursor = 0;
    std::string rewritten;
    rewritten.reserve(text.size());
    for (const auto& finding : report.findings) {
        if (!finding.safe_to_apply || finding.byte_offset < source_cursor || finding.byte_length == 0) {
            continue;
        }
        const auto replacement_end = finding.byte_offset + finding.byte_length;
        if (replacement_end > text.size()) {
            continue;
        }
        rewritten.append(text.substr(source_cursor, finding.byte_offset - source_cursor));
        rewritten.append(finding.suggested_text);
        source_cursor = replacement_end;
        ++report.applied_suggestion_count;
    }
    rewritten.append(text.substr(source_cursor));
    report.rewritten_text = std::move(rewritten);
    report.output_bytes = report.rewritten_text.size();
    return report;
}

} // namespace nudglet::diagnostics
