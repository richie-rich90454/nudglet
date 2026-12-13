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

inline constexpr std::size_t kJsonSchemaMaximumDocumentBytes = 1U << 20U;
inline constexpr std::size_t kJsonSchemaMaximumSampleBytes = 4U << 20U;
inline constexpr std::size_t kJsonSchemaMaximumSamples = 1'000U;
inline constexpr std::size_t kJsonSchemaMaximumOutputBytes = 8U << 20U;
inline constexpr std::size_t kJsonSchemaMaximumNodes = 100'000U;
inline constexpr std::size_t kJsonSchemaMaximumDepth = 256U;
inline constexpr std::size_t kJsonSchemaMaximumIssues = 1'000U;
inline constexpr std::size_t kJsonSchemaMaximumPatternBytes = 4'096U;
inline constexpr std::size_t kJsonSchemaMaximumPatterns = 256U;
inline constexpr std::size_t kJsonSchemaMaximumPatternEvaluations = 2'000U;

struct JsonSchemaInferenceOptions {
    // Zero disables string enumerations. Values above 64 are rejected to keep generated schemas small.
    std::size_t maximum_enum_values{8U};
    bool infer_enumerations{true};
    bool infer_numeric_bounds{true};
    bool infer_string_patterns{true};
};

struct JsonSchemaInferenceReport {
    // Draft 2020-12 schema text with deterministic indentation and key ordering.
    std::string schema_json;
    std::size_t sample_count{};
    std::vector<std::string> warnings;
};

struct JsonSchemaValidationIssue {
    // RFC 6901 JSON Pointers. The empty string identifies the document root.
    std::string instance_pointer;
    std::string schema_pointer;
    std::string keyword;
    // Does not include instance values or source fragments.
    std::string message;
};

struct JsonSchemaValidationReport {
    bool valid{};
    std::size_t evaluated_nodes{};
    std::size_t pattern_evaluations{};
    std::vector<JsonSchemaValidationIssue> issues;
    bool issues_truncated{};
};

// Infers a conservative Draft 2020-12 candidate from one or more UTF-8 JSON samples. Required
// object fields are those present in every observed object at that location. Numeric bounds and
// string patterns describe observed data and can overfit; warnings call out those inferences.
[[nodiscard]] OperationResult<JsonSchemaInferenceReport>
infer_json_schema(std::span<const std::string_view> sample_json,
                  const JsonSchemaInferenceOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] OperationResult<JsonSchemaInferenceReport>
infer_json_schema(std::string_view sample_json, const JsonSchemaInferenceOptions& options = {},
                  std::stop_token cancellation = {});

// Validates one JSON instance against the supported Draft 2020-12 assertion subset: boolean
// schemas; type/enum/const; object properties, required, property counts and additionalProperties;
// array items, item counts, uniqueness, and contains bounds; numeric bounds/multipleOf; string
// lengths/pattern; and allOf/anyOf/oneOf/not. `$ref` is supported only for local JSON Pointers.
// `format` is annotation only. Unknown assertion keywords and external references are rejected
// rather than ignored. Invalid JSON or an invalid/unsupported schema returns `OperationError`.
[[nodiscard]] OperationResult<JsonSchemaValidationReport>
validate_json_schema(std::string_view instance_json, std::string_view schema_json,
                     std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
