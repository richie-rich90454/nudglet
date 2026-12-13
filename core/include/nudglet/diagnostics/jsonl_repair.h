// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kJsonlRepairMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kJsonlRepairMaximumLineBytes = 256U << 10U;
inline constexpr std::size_t kJsonlRepairMaximumRecords = 100'000U;
inline constexpr std::size_t kJsonlRepairMaximumFindings = 20'000U;
inline constexpr std::size_t kJsonlRepairMaximumCandidates = 10'000U;
inline constexpr std::size_t kJsonlRepairMaximumCandidateBytes = 1U << 20U;
inline constexpr std::size_t kJsonlRepairMaximumJsonDepth = 256U;

enum class JsonlFindingKind {
    utf8_bom,
    unsupported_encoding,
    invalid_utf8,
    nesting_limit,
    invalid_json,
    truncated_record,
    extra_delimiter,
    missing_record,
    inconsistent_schema
};

enum class JsonlFindingSeverity { information, warning, error };

enum class JsonlRecordState { valid, empty, invalid_encoding, invalid_json, truncated, resource_limit };

struct JsonlFinding {
    JsonlFindingKind kind{JsonlFindingKind::invalid_json};
    JsonlFindingSeverity severity{JsonlFindingSeverity::warning};
    std::size_t line_number{};
    // Absolute byte offset in the original input. The range end is exclusive.
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string explanation;
};

struct JsonlRecordPreview {
    std::size_t line_number{};
    std::size_t byte_offset{};
    std::size_t content_byte_length{};
    std::size_t byte_length{};
    JsonlRecordState state{JsonlRecordState::invalid_json};
    // Exact source bytes for this physical line, including its original CR/LF ending.
    std::string original_text;
    // Review-only candidate text with the exact original line ending. Never applied to source.
    std::optional<std::string> candidate_text;
    std::string candidate_reason;
    // Set only after strict JSON parsing succeeds. Schema comparison is limited to top-level
    // type and object key sets; it does not infer nested or domain-specific schemas.
    std::string top_level_type;
    std::vector<std::string> object_keys;
};

struct JsonlRepairReport {
    // Byte-for-byte source copy. Candidate previews never alter this field or caller input.
    std::string source_preview;
    std::vector<JsonlRecordPreview> records;
    std::vector<JsonlFinding> findings;
    std::size_t input_bytes{};
    std::size_t valid_record_count{};
    std::size_t invalid_record_count{};
    std::size_t candidate_count{};
    std::size_t candidate_preview_bytes{};
    bool parsing_skipped{};
    bool findings_truncated{};
    bool candidates_truncated{};
};

// Inspects UTF-8 JSON Lines / NDJSON without changing or writing the input. Each physical line is
// parsed independently, so one malformed line does not prevent later records from being checked.
// Only unambiguous single-delimiter removals that produce strict JSON are suggested; no record or
// field values are synthesized. A blank line is reported as a possible missing record because
// the intended record contents cannot be inferred.
[[nodiscard]] OperationResult<JsonlRepairReport> repair_jsonl(std::string_view input,
                                                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(JsonlFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(JsonlFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(JsonlRecordState state) noexcept;

} // namespace nudglet::diagnostics
