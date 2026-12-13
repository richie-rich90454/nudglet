// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace nudglet::diagnostics {

inline constexpr std::size_t kStructuredDataMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kStructuredDataMaximumOutputBytes = 8U << 20U;
inline constexpr std::size_t kStructuredDataMaximumNodes = 100'000;
inline constexpr std::size_t kStructuredDataMaximumDepth = 256;

enum class StructuredDataFormat { json, yaml, toml, xml, ini };

struct StructuredDataErrorLocation {
    // Zero-based UTF-8 byte offset; line and column are one-based Unicode code-point positions.
    std::size_t byte_offset{};
    std::size_t line{1};
    std::size_t column{1};
};

struct StructuredDataError {
    StructuredDataErrorLocation location;
    // Parser diagnostics intentionally do not echo source fragments or scalar values.
    std::string message;
};

struct StructuredDataWorkbenchReport {
    StructuredDataFormat format{StructuredDataFormat::json};
    bool valid{};
    std::string canonical_text;
    std::size_t input_bytes{};
    std::size_t canonical_bytes{};
    std::optional<StructuredDataError> error;

    bool comparison_requested{};
    std::size_t comparison_input_bytes{};
    std::optional<bool> semantically_equal;
    std::optional<StructuredDataError> comparison_error;
};

// Inspects and canonically formats one bounded UTF-8 document. When comparison_text is supplied,
// the report also includes structural semantic equality; object/mapping/section member order is
// ignored, while array/sequence/XML child order remains significant. XML declarations and the
// distinction between CDATA and equivalent character data are ignored for comparison. No input is
// modified; canonical output may normalize syntax and omit comments or other source-only syntax.
// INI uses a documented, conservative profile: case-sensitive names, blank lines, full-line '#'
// and ';' comments, [section] headers, and key=value assignments. Duplicate keys are invalid;
// values are literal (no interpolation, escape processing, or inline-comment stripping).
// Malformed documents are returned as reports with source locations (zero-based UTF-8 byte offsets,
// one-based lines, and one-based Unicode code-point columns). Invalid UTF-8, NUL bytes, and byte
// limits on the primary input are operation errors; comparison-input syntax, encoding, and size
// failures use comparison_error. Resource-limit violations and cancellation are operation errors.
[[nodiscard]] OperationResult<StructuredDataWorkbenchReport>
inspect_structured_data(std::string_view input, StructuredDataFormat format,
                        std::optional<std::string_view> comparison_text = std::nullopt,
                        std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(StructuredDataFormat format) noexcept;

} // namespace nudglet::diagnostics
