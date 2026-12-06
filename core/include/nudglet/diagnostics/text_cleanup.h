// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTextCleanupMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kTextCleanupMaximumLines = 100'000;

enum class QuoteStyle { preserve, straight };

struct TextCleanupOptions {
    QuoteStyle quote_style{QuoteStyle::straight};
    bool remove_copied_formatting_artifacts{true};
    bool join_wrapped_lines{true};
    bool remove_consecutive_duplicate_lines{true};
};

struct TextCleanupReport {
    std::string cleaned_text;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t changes{};
};

[[nodiscard]] OperationResult<TextCleanupReport> cleanup_text(std::string_view text,
                                                              const TextCleanupOptions& options = {});

} // namespace nudglet::diagnostics
