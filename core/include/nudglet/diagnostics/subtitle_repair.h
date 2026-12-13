// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSubtitleRepairMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kSubtitleRepairMaximumOutputBytes = 32U << 20U;
inline constexpr std::size_t kSubtitleRepairMaximumCues = 100'000U;
inline constexpr std::size_t kSubtitleRepairMaximumLineBytes = 1U << 20U;

enum class SubtitleFormat { automatic, srt, vtt, ass };
enum class SubtitleEncoding { automatic, utf8, utf16_little_endian, utf16_big_endian, windows_1252, iso_8859_1 };
enum class SubtitleFindingSeverity { warning, error };

struct SubtitleRepairOptions {
    SubtitleFormat format{SubtitleFormat::automatic};
    SubtitleEncoding source_encoding{SubtitleEncoding::automatic};
    std::size_t maximum_input_bytes{4U << 20U};
    std::size_t maximum_output_bytes{8U << 20U};
    std::size_t maximum_cues{25'000U};
    std::size_t maximum_line_bytes{256U << 10U};
    std::size_t maximum_findings{10'000U};
    bool renumber_srt_cues{true};
};

struct SubtitleFinding {
    std::string code;
    std::string message;
    SubtitleFindingSeverity severity{SubtitleFindingSeverity::warning};
    std::size_t line{};
    std::size_t cue_index{};
};

struct SubtitleRepairReport {
    SubtitleFormat format{SubtitleFormat::srt};
    SubtitleEncoding detected_encoding{SubtitleEncoding::utf8};
    std::size_t cue_count{};
    std::size_t repaired_cue_count{};
    std::size_t findings_truncated{};
    bool output_changed{};
    bool contains_errors{};
    std::string output_utf8;
    std::vector<SubtitleFinding> findings;
};

// Decodes the explicitly supplied subtitle bytes, diagnoses structural/timing issues, and returns
// a UTF-8 repair preview. It never writes files. SRT/VTT timestamps and SRT numbering are repaired
// conservatively; ambiguous or malformed cues remain visible with findings.
[[nodiscard]] OperationResult<SubtitleRepairReport>
repair_subtitle(std::string_view input_bytes, const SubtitleRepairOptions& options = {},
                std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SubtitleFormat format) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleEncoding encoding) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
