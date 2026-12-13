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

inline constexpr std::size_t kEncodingDoctorMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kEncodingDoctorMaximumFindings = 4096U;

enum class TextEncoding {
    automatic,
    utf8,
    utf16_le,
    utf16_be,
    utf32_le,
    utf32_be,
    windows_1252,
    iso_8859_1,
    shift_jis,
    gb18030,
    big5,
    windows_1250,
    windows_1251,
    iso_8859_2
};

enum class LineEndingStyle { preserve, lf, crlf, cr };

enum class EncodingFindingKind {
    byte_order_mark,
    encoding_detected,
    unsupported_encoding,
    invalid_byte_sequence,
    mixed_line_endings,
    line_ending_style,
    possible_mojibake,
    replacement_character,
    low_confidence_detection,
    findings_truncated
};

struct EncodingFinding {
    EncodingFindingKind kind{EncodingFindingKind::encoding_detected};
    std::string severity;
    std::optional<std::size_t> byte_offset;
    std::string explanation;
};

struct EncodingCandidate {
    TextEncoding encoding{TextEncoding::utf8};
    std::string name;
    int confidence{};
};

struct EncodingLineEndingOptions {
    TextEncoding source_encoding{TextEncoding::automatic};
    LineEndingStyle target_line_endings{LineEndingStyle::preserve};
    bool replace_invalid_sequences{};
    bool preserve_byte_order_mark{};
    bool offer_mojibake_repair{true};
    int minimum_detection_confidence{80};
};

struct EncodingLineEndingReport {
    // The caller's bytes are copied exactly and are never modified.
    std::string source_preview;
    std::optional<std::string> utf8_preview;
    std::optional<std::string> mojibake_repair_preview;
    std::optional<TextEncoding> detected_encoding;
    std::string detected_encoding_name;
    std::string detection_method;
    int detection_confidence{};
    std::optional<std::size_t> invalid_byte_offset;
    bool has_byte_order_mark{};
    bool byte_order_mark_removed{};
    bool converted_invalid_sequences{};
    bool likely_mojibake{};
    std::size_t crlf_count{};
    std::size_t lf_count{};
    std::size_t cr_count{};
    std::size_t line_count{};
    bool mixed_line_endings{};
    std::vector<EncodingCandidate> encoding_candidates;
    std::vector<EncodingFinding> findings;
    bool findings_truncated{};
    std::size_t input_bytes{};
};

// Diagnoses encoding, mojibake, and newline conventions. Any conversion or repair is returned as
// an explicit preview; the original bytes are never changed. Automatic legacy-encoding conversion
// is offered only when ICU's detector meets the caller's confidence threshold.
[[nodiscard]] OperationResult<EncodingLineEndingReport>
diagnose_encoding_and_line_endings(std::string_view input, const EncodingLineEndingOptions& options = {},
                                   std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(TextEncoding encoding) noexcept;
[[nodiscard]] std::string_view to_string(LineEndingStyle style) noexcept;
[[nodiscard]] std::string_view to_string(EncodingFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
