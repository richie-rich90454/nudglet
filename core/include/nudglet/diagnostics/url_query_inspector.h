// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kUrlQueryInspectorMaximumUrlBytes = 8U << 10U;
inline constexpr std::size_t kUrlQueryInspectorMaximumParameters = 1'000U;
inline constexpr std::size_t kUrlQueryInspectorMaximumEdits = 256U;
inline constexpr std::size_t kUrlQueryInspectorMaximumEditComponentBytes = 1U << 10U;

enum class UrlQueryEditAction { set, append, remove };

struct UrlQueryEdit {
    UrlQueryEditAction action{UrlQueryEditAction::set};
    std::string name;
    // Ignored for remove actions. Set and append actions encode this value as UTF-8.
    std::string value;
};

struct UrlQueryInspectionRequest {
    std::string_view url;
    std::optional<std::string_view> comparison_url;
    std::span<const UrlQueryEdit> edits;
};

struct UrlQueryInspectorOptions {
    // Query '+' is interpreted as a space, following application/x-www-form-urlencoded convention.
    bool plus_as_space{true};
    // Revealing credentials or personal values is an explicit opt-in. URLs remain redacted by default.
    bool reveal_sensitive_values{};
};

enum class UrlQuerySensitivity { none, credential, personal_information };
enum class UrlQueryChangeKind { unchanged, added, removed, changed };

struct UrlQueryParameterView {
    // Decoded UTF-8 name when available; otherwise its normalized percent-encoded representation.
    std::string name;
    // Null for a missing-value parameter and for a redacted sensitive value.
    std::optional<std::string> value;
    std::size_t position{};
    std::optional<std::size_t> duplicate_of_position;
    UrlQuerySensitivity sensitivity{UrlQuerySensitivity::none};
    bool has_equals{};
    bool value_redacted{};
    bool decoding_error{};
};

struct UrlQueryChange {
    std::string name;
    UrlQueryChangeKind kind{UrlQueryChangeKind::unchanged};
    std::size_t before_count{};
    std::size_t after_count{};
    bool sensitive{};
};

struct UrlQueryComparison {
    std::vector<UrlQueryChange> changes;
    std::size_t added_count{};
    std::size_t removed_count{};
    std::size_t changed_count{};
    std::size_t unchanged_count{};
};

struct UrlQueryReport {
    // The input URL and edited URL contain redaction markers by default, never hidden raw values.
    std::string normalized_url;
    std::optional<std::string> edited_url;
    std::vector<UrlQueryParameterView> parameters;
    std::vector<std::size_t> missing_value_positions;
    std::vector<std::pair<std::size_t, std::size_t>> duplicate_positions;
    std::optional<UrlQueryComparison> comparison;
    std::size_t parameter_count{};
    std::size_t missing_value_count{};
    std::size_t duplicate_parameter_count{};
    std::size_t sensitive_value_count{};
    bool sensitive_values_revealed{};
};

// Parses a normalized HTTP(S) URL, reports decoded parameters, duplicate names, missing values,
// optional semantic differences, and an optional edit preview. It performs no network access.
// Sensitive query values are omitted from parameter views and replaced in URL previews unless the
// caller explicitly sets reveal_sensitive_values.
[[nodiscard]] OperationResult<UrlQueryReport>
inspect_url_query(const UrlQueryInspectionRequest& request,
                  const UrlQueryInspectorOptions& options = {});

[[nodiscard]] std::string_view to_string(UrlQueryEditAction action) noexcept;
[[nodiscard]] std::string_view to_string(UrlQuerySensitivity sensitivity) noexcept;
[[nodiscard]] std::string_view to_string(UrlQueryChangeKind kind) noexcept;

} // namespace nudglet::diagnostics
