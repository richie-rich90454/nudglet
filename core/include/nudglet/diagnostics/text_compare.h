// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTextCompareMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kTextCompareMaximumTokens = 100'000;
inline constexpr std::size_t kTextCompareMaximumChanges = 10'000;

enum class TextCompareGranularity { word, sentence, paragraph };
enum class TextChangeKind { insertion, deletion, replacement };

struct TextCompareOptions {
    TextCompareGranularity granularity{TextCompareGranularity::word};
    std::size_t grouping_gap_tokens{3};
    std::stop_token cancellation;
};

struct TextChange {
    std::size_t id{};
    std::size_t group_id{};
    TextChangeKind kind{TextChangeKind::replacement};
    std::size_t original_offset{};
    std::size_t original_length{};
    std::size_t revision_offset{};
    std::size_t revision_length{};
    std::string original_text;
    std::string revision_text;
};

struct TextCompareReport {
    std::size_t original_bytes{};
    std::size_t revision_bytes{};
    std::size_t group_count{};
    TextCompareGranularity granularity{TextCompareGranularity::word};
    std::vector<TextChange> changes;
};

struct TextMergePreview {
    std::string merged_text;
    std::size_t accepted_change_count{};
    std::size_t rejected_change_count{};
};

struct TextMergeConflict {
    std::size_t original_offset{};
    std::size_t original_length{};
    std::size_t local_change_id{};
    std::size_t incoming_change_id{};
    std::string original_text;
    std::string local_text;
    std::string incoming_text;
};

struct TextThreeWayMergeReport {
    std::string merged_preview;
    std::size_t applied_local_change_count{};
    std::size_t applied_incoming_change_count{};
    std::vector<TextMergeConflict> conflicts;
};

[[nodiscard]] OperationResult<TextCompareReport>
compare_text_revisions(std::string_view original, std::string_view revision,
                       const TextCompareOptions& options = {});

[[nodiscard]] OperationResult<TextMergePreview>
preview_text_merge(std::string_view original, std::string_view revision, const TextCompareReport& report,
                   std::span<const std::size_t> accepted_change_ids,
                   std::span<const std::size_t> accepted_group_ids = {});

[[nodiscard]] OperationResult<TextThreeWayMergeReport>
merge_text_revisions(std::string_view base, std::string_view local, std::string_view incoming,
                     const TextCompareOptions& options = {});

[[nodiscard]] std::string_view to_string(TextCompareGranularity granularity) noexcept;
[[nodiscard]] std::string_view to_string(TextChangeKind kind) noexcept;

} // namespace nudglet::diagnostics
