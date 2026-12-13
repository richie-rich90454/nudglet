// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <map>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kHarPrivacySanitizerMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumOutputBytes = 64U << 20U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumEntries = 50'000U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumArrayItems = 50'000U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumDepth = 128U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumStringBytes = 1U << 20U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumNodes = 300'000U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumFindings = 100'000U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumFindingPathBytes = 512U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumTotalFindingPathBytes = 8U << 20U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumEmbeddedJsonBodies = 10'000U;
inline constexpr std::size_t kHarPrivacySanitizerMaximumCustomQueryNames = 256U;

enum class HarPrivacyCategory {
    cookie,
    authorization,
    sensitive_query,
    sensitive_field,
    token_like,
    email_address,
    telephone_number
};

struct HarPrivacySanitizerOptions {
    // Names are matched case-insensitively after removing '-', '_' and spaces. Built-in
    // credential names are always sensitive; these names add to that set.
    std::vector<std::string> sensitive_query_names;
    bool redact_email_addresses{true};
    bool redact_telephone_numbers{true};
};

struct HarPrivacyFinding {
    // Structural path to the changed value. No matched secret or personal data is retained.
    std::string source_path;
    HarPrivacyCategory category{HarPrivacyCategory::token_like};

    friend bool operator==(const HarPrivacyFinding&, const HarPrivacyFinding&) = default;
};

struct HarPrivacySanitizerReport {
    // Compact JSON with the original HAR shape and deterministic [REDACTED] markers.
    std::string sanitized_har_json;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t entries_scanned{};
    std::size_t redaction_count{};
    std::map<HarPrivacyCategory, std::size_t> redactions_by_category;
    std::vector<HarPrivacyFinding> findings;
};

// Sanitizes a bounded HAR JSON document in memory. It preserves useful request/response
// metadata, timing, status, and the HAR object/array structure while removing credentials,
// likely tokens, configured sensitive query values, email addresses, and formatted phone
// numbers from HTTP message data. It performs no network access and writes no files.
// Malformed HAR/JSON and resource-limit violations are returned as OperationError.
[[nodiscard]] OperationResult<HarPrivacySanitizerReport>
sanitize_har_privacy(std::string_view har_json, const HarPrivacySanitizerOptions& options = {},
                     std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(HarPrivacyCategory category) noexcept;

} // namespace nudglet::diagnostics
