// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTextSecretScrubberMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kTextSecretScrubberMaximumCustomPatterns = 32U;
inline constexpr std::size_t kTextSecretScrubberMinimumPatternBytes = 1U;
inline constexpr std::size_t kTextSecretScrubberMaximumPatternBytes = 256U;
inline constexpr std::size_t kTextSecretScrubberMaximumTotalPatternBytes = 4U << 10U;
inline constexpr std::size_t kTextSecretScrubberMaximumMatches = 20'000U;

enum class SecretKind {
    api_key,
    access_token,
    credential,
    private_key,
    password,
    email_address,
    telephone_number,
    custom_pattern
};

// Custom patterns are exact, case-sensitive UTF-8 literals. Regex is deliberately
// not accepted so caller-provided patterns cannot trigger unbounded backtracking.
struct SecretScrubberPattern {
    std::string literal;
};

struct TextSecretScrubberOptions {
    std::vector<SecretScrubberPattern> custom_patterns;
};

struct SecretFinding {
    // Byte range in the original input; end_byte is exclusive. Matched text is
    // never copied into a finding.
    std::size_t start_byte{};
    std::size_t end_byte{};
    std::vector<SecretKind> kinds;

    friend bool operator==(const SecretFinding&, const SecretFinding&) = default;
};

struct TextSecretScrubberReport {
    // A review-only preview. The caller's input is never modified or retained.
    std::string redacted_preview;
    std::vector<SecretFinding> findings;
    std::size_t input_bytes{};
    std::size_t preview_bytes{};
};

// Audits UTF-8 text (not native document files) and returns a conservative
// redaction preview. It supports labeled credentials, common token prefixes,
// PEM private-key blocks, ASCII email addresses, formatted phone numbers, and
// caller-supplied literal identifiers. Ambiguous values may be left untouched.
[[nodiscard]] OperationResult<TextSecretScrubberReport>
scrub_text_secrets(std::string_view text, const TextSecretScrubberOptions& options = {},
                   std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SecretKind kind) noexcept;

} // namespace nudglet::diagnostics
