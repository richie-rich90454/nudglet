// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kMarkdownRepairMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kMarkdownRepairMaximumOutputBytes = 4U << 20U;
inline constexpr std::size_t kMarkdownRepairMaximumLines = 100'000;
inline constexpr std::size_t kMarkdownRepairMaximumFindings = 10'000;

enum class MarkdownFindingKind {
    broken_code_fence,
    malformed_table,
    invalid_front_matter,
    heading_inconsistency,
    list_indentation,
    escaping,
    formatting_artifact
};

struct MarkdownFinding {
    MarkdownFindingKind kind{MarkdownFindingKind::formatting_artifact};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::size_t line{};
    bool repaired{};
    std::string explanation;
};

struct MarkdownRepairOptions {
    // Repairs are returned as a preview. This flag controls whether safe edits are applied to that preview.
    bool apply_repairs{true};
};

struct MarkdownRepairReport {
    std::string repaired_text;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t repair_count{};
    bool findings_truncated{};
    std::vector<MarkdownFinding> findings;
};

[[nodiscard]] OperationResult<MarkdownRepairReport> repair_markdown(std::string_view text,
                                                                    const MarkdownRepairOptions& options = {},
                                                                    std::stop_token cancellation = {});
[[nodiscard]] std::string_view to_string(MarkdownFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
