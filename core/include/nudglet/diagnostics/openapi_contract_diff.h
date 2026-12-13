// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kOpenApiDiffMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kOpenApiDiffMaximumNodes = 100'000U;
inline constexpr std::size_t kOpenApiDiffMaximumDepth = 128U;
inline constexpr std::size_t kOpenApiDiffMaximumFindings = 10'000U;
inline constexpr std::size_t kOpenApiDiffMaximumResultBytes = 8U << 20U;

enum class OpenApiChangeKind {
    endpoint_added,
    endpoint_removed,
    parameter_changed,
    breaking_schema_change,
    response_type_changed,
    new_required_field,
    authentication_changed,
    operation_deprecated,
    specification_version_changed
};

enum class OpenApiChangeSeverity { breaking, non_breaking, informational };

struct OpenApiContractChange {
    OpenApiChangeKind kind{OpenApiChangeKind::breaking_schema_change};
    OpenApiChangeSeverity severity{OpenApiChangeSeverity::breaking};
    std::string location;
    // Messages describe contract impact and do not include schema values or credentials.
    std::string message;
};

struct OpenApiContractDiffReport {
    std::string previous_format;
    std::string current_format;
    std::string previous_version;
    std::string current_version;
    std::size_t previous_endpoint_count{};
    std::size_t current_endpoint_count{};
    std::size_t breaking_change_count{};
    std::size_t non_breaking_change_count{};
    std::size_t informational_change_count{};
    std::size_t result_bytes{};
    std::vector<OpenApiContractChange> changes;
    bool changes_truncated{};
};

// Compares bounded OpenAPI 3.x JSON or YAML documents. The report detects removed/added paths,
// parameter contract changes, breaking schema changes, changed response types, new required
// request fields, authentication changes, and deprecated operations. It performs a structural
// contract comparison; it does not contact servers or dereference external references.
[[nodiscard]] OperationResult<OpenApiContractDiffReport>
diff_openapi_contracts(std::string_view previous_document, std::string_view current_document,
                       std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(OpenApiChangeKind kind) noexcept;
[[nodiscard]] std::string_view to_string(OpenApiChangeSeverity severity) noexcept;

} // namespace nudglet::diagnostics
