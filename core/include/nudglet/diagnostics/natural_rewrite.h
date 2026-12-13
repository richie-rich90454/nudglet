// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kNaturalRewriteMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kNaturalRewriteMaximumWords = 200'000;
inline constexpr std::size_t kNaturalRewriteMaximumSentences = 100'000;
inline constexpr std::size_t kNaturalRewriteMaximumFindings = 10'000;

enum class NaturalRewriteFindingKind {
    repeated_word,
    repeated_sentence,
    awkward_phrase,
    long_sentence,
    sentence_length_variation,
    style_consistency
};

struct NaturalRewriteFinding {
    NaturalRewriteFindingKind kind{};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string original_text;
    std::string suggested_text;
    std::string explanation;
    bool safe_to_apply{};
};

struct NaturalRewriteReport {
    std::string rewritten_text;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t word_count{};
    std::size_t sentence_count{};
    double average_sentence_words{};
    double sentence_length_standard_deviation{};
    std::optional<double> flesch_reading_ease;
    std::optional<double> flesch_kincaid_grade;
    std::size_t applied_suggestion_count{};
    bool findings_truncated{};
    std::vector<NaturalRewriteFinding> findings;
};

[[nodiscard]] OperationResult<NaturalRewriteReport> analyze_natural_rewrite(std::string_view text);
[[nodiscard]] std::string_view to_string(NaturalRewriteFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
