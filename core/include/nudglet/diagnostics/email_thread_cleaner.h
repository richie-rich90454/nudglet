// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kEmailThreadCleanerMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kEmailThreadCleanerMaximumLines = 100'000;

enum class EmailThreadRemovalKind {
    quoted_history,
    signature,
    forwarding_headers,
    duplicate_footer,
    mailing_list_boilerplate
};

struct EmailThreadCleanerOptions {
    bool remove_quoted_history{true};
    bool remove_signatures{true};
    bool remove_forwarding_headers{true};
    bool remove_duplicate_footers{true};
    bool remove_mailing_list_boilerplate{true};
};

struct EmailThreadRemoval {
    EmailThreadRemovalKind kind{};
    // Original source line numbers are one-based and inclusive.
    std::size_t first_line{};
    std::size_t last_line{};
    std::size_t removed_lines{};
    // Original source byte offsets are zero-based and half-open.
    std::size_t original_byte_start{};
    std::size_t original_byte_end{};
    // Exact removed source bytes, including their original line endings.
    std::string original_text;
};

struct EmailThreadCleanerReport {
    std::string cleaned_text;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t removed_lines{};
    std::vector<EmailThreadRemoval> removals;
};

[[nodiscard]] std::string_view to_string(EmailThreadRemovalKind kind) noexcept;

[[nodiscard]] OperationResult<EmailThreadCleanerReport>
clean_email_thread(std::string_view text, const EmailThreadCleanerOptions& options = {},
                   std::stop_token stop_token = {});

} // namespace nudglet::diagnostics
