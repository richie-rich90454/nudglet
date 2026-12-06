// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/terminology_auditor.h"

#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct FoldedIndex {
    std::string value;
    std::vector<std::size_t> source_offsets{0U};
    std::vector<bool> source_boundaries{true};
};

struct TermMatch {
    std::size_t start{};
    std::size_t end{};
    std::size_t form_index{};
};

struct AcronymMatch {
    std::size_t start{};
    std::size_t end{};
};

[[nodiscard]] std::string fold_case(std::string_view text) {
    auto value =
        icu::UnicodeString::fromUTF8(icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
    value.foldCase();
    std::string folded;
    value.toUTF8String(folded);
    return folded;
}

[[nodiscard]] bool same_unicode_character_count(std::string_view left, std::string_view right) {
    const auto left_text =
        icu::UnicodeString::fromUTF8(icu::StringPiece(left.data(), static_cast<int32_t>(left.size())));
    const auto right_text =
        icu::UnicodeString::fromUTF8(icu::StringPiece(right.data(), static_cast<int32_t>(right.size())));
    return left_text.countChar32() == right_text.countChar32();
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

[[nodiscard]] bool is_valid_glossary_form(std::string_view form) {
    if (form.empty() || form.size() > 128U || !is_valid_utf8(form)) {
        return false;
    }
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(form.data());
    auto cursor = int32_t{0};
    const auto length = static_cast<int32_t>(form.size());
    UChar32 first_code_point = 0;
    UChar32 last_code_point = 0;
    bool has_code_point = false;
    while (cursor < length) {
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, length, code_point);
        if (u_iscntrl(code_point) || code_point == U'\u2028' || code_point == U'\u2029') {
            return false;
        }
        if (!has_code_point) {
            first_code_point = code_point;
            has_code_point = true;
        }
        last_code_point = code_point;
    }
    return has_code_point && !u_isUWhiteSpace(first_code_point) && !u_isUWhiteSpace(last_code_point);
}

[[nodiscard]] bool is_valid_abbreviation(std::string_view abbreviation) noexcept {
    if (abbreviation.size() < 2U || abbreviation.size() > 12U) {
        return false;
    }
    bool has_letter = false;
    for (const char character : abbreviation) {
        if (character >= 'A' && character <= 'Z') {
            has_letter = true;
        } else if (character < '0' || character > '9') {
            return false;
        }
    }
    return has_letter;
}

[[nodiscard]] FoldedIndex fold_with_source_offsets(std::string_view text) {
    FoldedIndex result;
    result.value.reserve(text.size());
    result.source_offsets.reserve(text.size() + 1U);
    result.source_boundaries.reserve(text.size() + 1U);
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    auto cursor = int32_t{0};
    const auto length = static_cast<int32_t>(text.size());
    while (cursor < length) {
        const auto source_start = static_cast<std::size_t>(cursor);
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, length, code_point);
        icu::UnicodeString folded_code_point;
        folded_code_point.append(code_point);
        folded_code_point.foldCase();
        std::string encoded;
        folded_code_point.toUTF8String(encoded);
        for (std::size_t byte_index = 0; byte_index < encoded.size(); ++byte_index) {
            result.value.push_back(encoded[byte_index]);
            const bool at_source_boundary = byte_index + 1U == encoded.size();
            result.source_offsets.push_back(at_source_boundary ? static_cast<std::size_t>(cursor)
                                                               : source_start);
            result.source_boundaries.push_back(at_source_boundary);
        }
    }
    return result;
}

[[nodiscard]] char32_t code_point_before(const std::uint8_t* utf8, std::size_t offset) noexcept {
    if (offset == 0U) {
        return 0;
    }
    auto cursor = static_cast<int32_t>(offset);
    UChar32 code_point = 0;
    U8_PREV(utf8, 0, cursor, code_point);
    return code_point < 0 ? 0 : static_cast<char32_t>(code_point);
}

[[nodiscard]] char32_t code_point_at(const std::uint8_t* utf8, std::size_t offset,
                                     std::size_t length) noexcept {
    if (offset >= length) {
        return 0;
    }
    auto cursor = static_cast<int32_t>(offset);
    UChar32 code_point = 0;
    U8_NEXT(utf8, cursor, static_cast<int32_t>(length), code_point);
    return code_point < 0 ? 0 : static_cast<char32_t>(code_point);
}

[[nodiscard]] bool is_word_character(char32_t code_point) noexcept {
    const auto value = static_cast<UChar32>(code_point);
    const auto category = u_charType(value);
    return u_isalnum(value) || code_point == U'_' || category == U_NON_SPACING_MARK ||
           category == U_COMBINING_SPACING_MARK || category == U_ENCLOSING_MARK;
}

[[nodiscard]] bool has_term_boundaries(const std::uint8_t* utf8, std::size_t text_size, std::size_t start,
                                       std::size_t end) noexcept {
    const auto before = code_point_before(utf8, start);
    const auto after = code_point_at(utf8, end, text_size);
    if (is_word_character(before) || is_word_character(after)) {
        return false;
    }
    const auto last = code_point_before(utf8, end);
    if (after == U'+' || after == U'#') {
        return false;
    }
    return !(before == U'+' || before == U'#') || !is_word_character(last);
}

void append_finding(std::vector<TerminologyFinding>& findings, bool& truncated, TerminologyFinding finding) {
    if (findings.size() >= kTerminologyMaximumFindings) {
        truncated = true;
        return;
    }
    findings.push_back(std::move(finding));
}

[[nodiscard]] bool is_ascii_space(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\r' || character == '\n' ||
           character == '\f' || character == '\v';
}

struct ExpansionInitials {
    std::string all_words;
    std::string without_stop_words;
};

[[nodiscard]] ExpansionInitials expansion_initials(std::string_view expansion) {
    static const std::unordered_set<std::string> stop_words{"a",  "an", "and", "as", "at",  "by", "for",
                                                            "in", "of", "on",  "or", "the", "to", "with"};
    std::vector<std::string> words;
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(expansion.data());
    auto cursor = int32_t{0};
    const auto length = static_cast<int32_t>(expansion.size());
    while (cursor < length) {
        UChar32 code_point = 0;
        U8_NEXT(utf8, cursor, length, code_point);
        if (!u_isalpha(code_point) && !u_isdigit(code_point)) {
            continue;
        }
        const auto word_start = cursor;
        auto first_code_point = code_point;
        while (cursor < length) {
            const auto before_next = cursor;
            U8_NEXT(utf8, cursor, length, code_point);
            if (!u_isalpha(code_point) && !u_isdigit(code_point)) {
                cursor = before_next;
                break;
            }
        }
        const auto word = fold_case(
            expansion.substr(static_cast<std::size_t>(word_start - U8_LENGTH(first_code_point)),
                             static_cast<std::size_t>(cursor - word_start + U8_LENGTH(first_code_point))));
        words.push_back(word);
    }

    ExpansionInitials initials;
    initials.all_words.reserve(words.size());
    initials.without_stop_words.reserve(words.size());
    for (const auto& word : words) {
        if (!word.empty()) {
            auto initial = word.substr(0U, 1U);
            for (auto& character : initial) {
                if (character >= 'a' && character <= 'z') {
                    character = static_cast<char>(character - 'a' + 'A');
                }
            }
            initials.all_words.append(initial);
            if (!stop_words.contains(word)) {
                initials.without_stop_words.append(initial);
            }
        }
    }
    return initials;
}

[[nodiscard]] bool initials_match(std::string_view expansion, std::string_view abbreviation) {
    const auto initials = expansion_initials(expansion);
    // A suffix match allows leading context, such as "modern" in
    // "modern application programming interface" for the abbreviation API.
    return initials.all_words.ends_with(abbreviation) || initials.without_stop_words.ends_with(abbreviation);
}

[[nodiscard]] bool is_inline_definition(std::string_view text, std::size_t start, std::size_t end,
                                        std::string_view abbreviation) {
    auto before = start;
    while (before > 0U && is_ascii_space(text[before - 1U])) {
        --before;
    }
    auto after = end;
    while (after < text.size() && is_ascii_space(text[after])) {
        ++after;
    }

    if (before > 0U && text[before - 1U] == '(' && after < text.size() && text[after] == ')') {
        const auto minimum_clause_start = before > 513U ? before - 513U : 0U;
        auto clause_start = before - 1U;
        while (clause_start > minimum_clause_start && text[clause_start - 1U] != '.' &&
               text[clause_start - 1U] != '?' && text[clause_start - 1U] != '!' &&
               text[clause_start - 1U] != ';' && text[clause_start - 1U] != '\n') {
            --clause_start;
        }
        const auto prefix = text.substr(clause_start, before - clause_start - 1U);
        const auto last_space = prefix.find_last_not_of(" \t\r\n");
        if (last_space != std::string_view::npos) {
            // Match the suffix of this clause so leading context does not hide the expansion.
            if (initials_match(prefix.substr(0U, last_space + 1U), abbreviation)) {
                return true;
            }
        }
    }

    if (after < text.size() && text[after] == '(') {
        const auto lookahead_end = std::min(text.size(), after + 513U);
        const auto close = std::find(text.begin() + static_cast<std::ptrdiff_t>(after + 1U),
                                     text.begin() + static_cast<std::ptrdiff_t>(lookahead_end), ')');
        if (close != text.begin() + static_cast<std::ptrdiff_t>(lookahead_end)) {
            const auto close_offset = static_cast<std::size_t>(close - text.begin());
            return initials_match(text.substr(after + 1U, close_offset - after - 1U), abbreviation);
        }
    }
    return false;
}

[[nodiscard]] std::vector<AcronymMatch> find_ascii_abbreviations(std::string_view text) {
    std::vector<AcronymMatch> matches;
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    for (std::size_t start = 0; start < text.size();) {
        const auto current = static_cast<unsigned char>(text[start]);
        if (current < 'A' || current > 'Z' || is_word_character(code_point_before(utf8, start))) {
            ++start;
            continue;
        }
        auto end = start;
        while (end < text.size()) {
            const auto character = static_cast<unsigned char>(text[end]);
            if ((character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9')) {
                ++end;
            } else {
                break;
            }
        }
        auto acronym_end = end;
        if (acronym_end < text.size() && text[acronym_end] == 's' &&
            !is_word_character(code_point_at(utf8, acronym_end + 1U, text.size()))) {
            ++acronym_end;
        }
        if (end - start >= 2U && end - start <= 12U &&
            !is_word_character(code_point_at(utf8, acronym_end, text.size()))) {
            matches.push_back(AcronymMatch{start, end});
        }
        start = std::max(end, start + 1U);
    }
    return matches;
}

[[nodiscard]] bool is_common_uppercase_word(std::string_view value) {
    static const std::unordered_set<std::string_view> common_words{
        "ALL",   "AND",   "ANY",  "ARE",  "AS",     "AT",   "BE",   "BEEN",  "BEING", "BUT",  "BY",   "CAN",
        "COULD", "DID",   "DO",   "DOES", "DONE",   "FOR",  "FROM", "GET",   "GOT",   "HAD",  "HAS",  "HAVE",
        "HE",    "HER",   "HERE", "HIM",  "HIS",    "HOW",  "IF",   "IN",    "IS",    "IT",   "ITS",  "LET",
        "MAY",   "ME",    "MORE", "MOST", "MUST",   "MY",   "NEW",  "NO",    "NOT",   "NOW",  "OF",   "OFF",
        "OK",    "OLD",   "ON",   "ONE",  "OR",     "OUR",  "OUT",  "OWN",   "PER",   "PUT",  "RUN",  "SAY",
        "SAYS",  "SEE",   "SET",  "SHE",  "SHOULD", "SO",   "SOME", "SUCH",  "THAN",  "THAT", "THE",  "THEM",
        "THEN",  "THESE", "THEY", "THIS", "THOSE",  "TO",   "TOO",  "TWO",   "UP",    "USE",  "VERY", "WAS",
        "WAY",   "WE",    "WELL", "WENT", "WERE",   "WHAT", "WHEN", "WHERE", "WHICH", "WHO",  "WHY",  "WILL",
        "WITH",  "WOULD", "YES",  "YET",  "YOU",    "YOUR"};
    return common_words.contains(value);
}

} // namespace

std::string_view to_string(TerminologyFindingKind kind) noexcept {
    switch (kind) {
    case TerminologyFindingKind::inconsistent_term:
        return "inconsistent_term";
    case TerminologyFindingKind::conflicting_term:
        return "conflicting_term";
    case TerminologyFindingKind::capitalization:
        return "capitalization";
    case TerminologyFindingKind::undefined_abbreviation:
        return "undefined_abbreviation";
    }
    return "unknown";
}

OperationResult<TerminologyAuditReport> audit_terminology(std::string_view text,
                                                          const TerminologyGlossary& glossary) {
    if (text.size() > kTerminologyMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Terminology Auditor accepts up to 1 MiB of UTF-8 text per operation."};
    }
    if (!is_valid_utf8(text)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Terminology Auditor requires valid UTF-8 text."};
    }
    if (glossary.terms.size() > kTerminologyMaximumEntries ||
        glossary.abbreviations.size() > kTerminologyMaximumEntries ||
        glossary.known_abbreviations.size() > kTerminologyMaximumEntries) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The terminology glossary exceeds the 256-entry limit."};
    }

    std::size_t form_count = 0;
    std::size_t glossary_bytes = 0;
    std::unordered_map<std::string, std::string> term_owners;
    std::unordered_set<std::string> known_abbreviations;
    term_owners.reserve(glossary.terms.size() * 2U);
    known_abbreviations.reserve(glossary.abbreviations.size() + glossary.known_abbreviations.size() +
                                glossary.terms.size());

    for (const auto& entry : glossary.terms) {
        ++form_count;
        if (form_count > kTerminologyMaximumForms) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The terminology glossary exceeds its 256-form limit."};
        }
        glossary_bytes += entry.preferred_term.size();
        if (!is_valid_glossary_form(entry.preferred_term)) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Every preferred term must be valid UTF-8, nonempty, and at most 128 bytes."};
        }
        const auto preferred_folded = fold_case(entry.preferred_term);
        const auto [owner, inserted] = term_owners.emplace(preferred_folded, entry.preferred_term);
        if (!inserted) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The glossary has duplicate or conflicting preferred terms: " +
                                      owner->second + " and " + entry.preferred_term + "."};
        }
        if (is_valid_abbreviation(entry.preferred_term)) {
            known_abbreviations.insert(entry.preferred_term);
        }
        for (const auto& variant : entry.variants) {
            ++form_count;
            if (form_count > kTerminologyMaximumForms) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "The terminology glossary exceeds its 256-form limit."};
            }
            glossary_bytes += variant.size();
            if (!is_valid_glossary_form(variant)) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Every terminology variant must be valid UTF-8, nonempty, and at most "
                                      "128 bytes."};
            }
            const auto variant_folded = fold_case(variant);
            if (variant_folded == preferred_folded) {
                return OperationError{
                    OperationErrorCode::invalid_input,
                    "A terminology variant duplicates its preferred term ignoring case: " + variant + "."};
            }
            const auto [variant_owner, variant_inserted] =
                term_owners.emplace(variant_folded, entry.preferred_term);
            if (!variant_inserted) {
                const auto conflict =
                    variant_owner->second == entry.preferred_term
                        ? "The glossary repeats a term variant: "
                        : "The glossary assigns the same term to conflicting preferred forms: ";
                return OperationError{OperationErrorCode::invalid_input,
                                      std::string(conflict) + variant + "."};
            }
            if (is_valid_abbreviation(variant)) {
                known_abbreviations.insert(variant);
            }
        }
    }
    if (glossary_bytes > kTerminologyMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The terminology glossary exceeds its 1 MiB limit."};
    }

    std::unordered_set<std::string> declared_abbreviations;
    declared_abbreviations.reserve(glossary.abbreviations.size() + glossary.known_abbreviations.size());
    for (const auto& abbreviation : glossary.abbreviations) {
        glossary_bytes += abbreviation.abbreviation.size() + abbreviation.definition.size();
        if (!is_valid_abbreviation(abbreviation.abbreviation) || abbreviation.definition.empty() ||
            abbreviation.definition.size() > 128U || !is_valid_utf8(abbreviation.definition)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Glossary abbreviations need a 2-12 character uppercase name and a UTF-8 "
                                  "definition of at most 128 bytes."};
        }
        if (!declared_abbreviations.insert(abbreviation.abbreviation).second) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "The glossary contains a duplicate abbreviation: " + abbreviation.abbreviation + "."};
        }
        known_abbreviations.insert(abbreviation.abbreviation);
    }
    for (const auto& abbreviation : glossary.known_abbreviations) {
        glossary_bytes += abbreviation.size();
        if (!is_valid_abbreviation(abbreviation)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Known abbreviations must use 2-12 uppercase letters or digits."};
        }
        if (!declared_abbreviations.insert(abbreviation).second) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The glossary contains a duplicate known abbreviation: " + abbreviation +
                                      "."};
        }
        known_abbreviations.insert(abbreviation);
    }
    if (glossary_bytes > kTerminologyMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The terminology glossary exceeds the 1 MiB limit."};
    }

    const auto folded_text = fold_with_source_offsets(text);
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    TerminologyAuditReport report;
    report.input_bytes = text.size();
    report.glossary_entry_count = glossary.terms.size();
    report.abbreviation_count = glossary.abbreviations.size() + glossary.known_abbreviations.size();
    std::vector<std::pair<std::size_t, std::size_t>> glossary_occurrences;

    for (const auto& entry : glossary.terms) {
        std::vector<std::string_view> forms;
        forms.reserve(entry.variants.size() + 1U);
        forms.push_back(entry.preferred_term);
        for (const auto& variant : entry.variants) {
            forms.push_back(variant);
        }
        std::vector<TermMatch> candidates;
        for (std::size_t form_index = 0; form_index < forms.size(); ++form_index) {
            const auto folded_form = fold_case(forms[form_index]);
            if (folded_form.empty()) {
                continue;
            }
            std::size_t search_offset = 0;
            while (search_offset <= folded_text.value.size()) {
                const auto match_start = folded_text.value.find(folded_form, search_offset);
                if (match_start == std::string::npos) {
                    break;
                }
                const auto match_end = match_start + folded_form.size();
                if (match_end <= folded_text.value.size() && folded_text.source_boundaries[match_start] &&
                    folded_text.source_boundaries[match_end]) {
                    const auto source_start = folded_text.source_offsets[match_start];
                    const auto source_end = folded_text.source_offsets[match_end];
                    if (has_term_boundaries(utf8, text.size(), source_start, source_end)) {
                        candidates.push_back(TermMatch{source_start, source_end, form_index});
                    }
                }
                search_offset = match_start + std::max<std::size_t>(folded_form.size(), 1U);
            }
        }
        std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
            if (left.start != right.start) {
                return left.start < right.start;
            }
            return left.end > right.end;
        });
        std::vector<TermMatch> matches;
        std::set<std::size_t> forms_present;
        std::size_t occupied_until = 0;
        for (const auto& candidate : candidates) {
            if (!matches.empty() && candidate.start < occupied_until) {
                continue;
            }
            matches.push_back(candidate);
            forms_present.insert(candidate.form_index);
            occupied_until = candidate.end;
        }
        const bool conflicting_forms = forms_present.size() > 1U;
        for (const auto& match : matches) {
            glossary_occurrences.emplace_back(match.start, match.end - match.start);
            const auto found = text.substr(match.start, match.end - match.start);
            if (!conflicting_forms && match.form_index == 0U &&
                (!entry.enforce_capitalization || found == entry.preferred_term)) {
                continue;
            }
            auto kind = TerminologyFindingKind::inconsistent_term;
            std::string explanation = "Use the preferred term from the glossary.";
            if (conflicting_forms) {
                kind = TerminologyFindingKind::conflicting_term;
                explanation = "This document uses multiple forms for the same glossary term.";
            } else if (match.form_index == 0U && same_unicode_character_count(found, entry.preferred_term)) {
                kind = TerminologyFindingKind::capitalization;
                explanation = "Use the capitalization specified by the preferred glossary term.";
            }
            append_finding(report.findings, report.findings_truncated,
                           TerminologyFinding{kind, match.start, match.end - match.start, std::string(found),
                                              entry.preferred_term, std::move(explanation)});
        }
    }
    std::sort(glossary_occurrences.begin(), glossary_occurrences.end());
    glossary_occurrences.erase(std::unique(glossary_occurrences.begin(), glossary_occurrences.end()),
                               glossary_occurrences.end());

    std::map<std::string, std::vector<AcronymMatch>> abbreviation_matches;
    for (const auto& match : find_ascii_abbreviations(text)) {
        const auto abbreviation = std::string(text.substr(match.start, match.end - match.start));
        if (known_abbreviations.contains(abbreviation) || is_common_uppercase_word(abbreviation)) {
            continue;
        }
        const bool is_glossary_term =
            std::binary_search(glossary_occurrences.begin(), glossary_occurrences.end(),
                               std::pair{match.start, match.end - match.start});
        if (is_glossary_term) {
            continue;
        }
        abbreviation_matches[abbreviation].push_back(match);
    }
    for (const auto& [abbreviation, matches] : abbreviation_matches) {
        auto first_definition = std::string_view::npos;
        for (const auto& match : matches) {
            if (is_inline_definition(text, match.start, match.end, abbreviation)) {
                first_definition = match.start;
                break;
            }
        }
        const auto* first_undefined = static_cast<const AcronymMatch*>(nullptr);
        for (const auto& match : matches) {
            if (first_definition == std::string_view::npos || match.start < first_definition) {
                first_undefined = &match;
                break;
            }
        }
        if (first_undefined == nullptr) {
            continue;
        }
        append_finding(
            report.findings, report.findings_truncated,
            TerminologyFinding{TerminologyFindingKind::undefined_abbreviation,
                               first_undefined->start,
                               first_undefined->end - first_undefined->start,
                               abbreviation,
                               {},
                               first_definition == std::string_view::npos
                                   ? "This abbreviation is not defined in the document or glossary."
                                   : "This abbreviation appears before its definition."});
    }

    std::stable_sort(report.findings.begin(), report.findings.end(), [](const auto& left, const auto& right) {
        if (left.byte_offset != right.byte_offset) {
            return left.byte_offset < right.byte_offset;
        }
        return left.byte_length > right.byte_length;
    });
    return report;
}

} // namespace nudglet::diagnostics
