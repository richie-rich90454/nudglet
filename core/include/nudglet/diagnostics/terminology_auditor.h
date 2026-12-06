// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTerminologyMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kTerminologyMaximumEntries = 256;
inline constexpr std::size_t kTerminologyMaximumForms = 256;
inline constexpr std::size_t kTerminologyMaximumFindings = 10'000;

struct TerminologyEntry {
    std::string preferred_term;
    std::vector<std::string> variants;
    bool enforce_capitalization{true};
};

struct TerminologyAbbreviation {
    std::string abbreviation;
    std::string definition;
};

struct TerminologyGlossary {
    std::vector<TerminologyEntry> terms;
    std::vector<TerminologyAbbreviation> abbreviations;
    std::vector<std::string> known_abbreviations;
};

enum class TerminologyFindingKind {
    inconsistent_term,
    conflicting_term,
    capitalization,
    undefined_abbreviation
};

struct TerminologyFinding {
    TerminologyFindingKind kind{};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string found_text;
    std::string preferred_term;
    std::string explanation;
};

struct TerminologyAuditReport {
    std::size_t input_bytes{};
    std::size_t glossary_entry_count{};
    std::size_t abbreviation_count{};
    bool findings_truncated{};
    std::vector<TerminologyFinding> findings;
};

[[nodiscard]] OperationResult<TerminologyAuditReport> audit_terminology(std::string_view text,
                                                                        const TerminologyGlossary& glossary);
[[nodiscard]] std::string_view to_string(TerminologyFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
