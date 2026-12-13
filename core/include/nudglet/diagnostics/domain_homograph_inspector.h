// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kDomainHomographMaximumDomainBytes = 4U * 1'024U;
inline constexpr std::size_t kDomainHomographMaximumRetainedFindings = 256U;

enum class DomainHomographFindingKind {
    internationalized_label,
    punycode_input_label,
    mixed_scripts,
    confusable_character,
    ascii_skeleton_candidate,
    matching_reference_skeleton,
    default_ignorable_character
};

// Confidence describes confidence in the stated Unicode pattern, never confidence that a domain
// is malicious. A pattern can be useful for review without providing evidence about ownership,
// intent, or safety.
enum class DomainHomographConfidence { informational, low, medium, high };

struct DomainHomographFinding {
    DomainHomographFindingKind kind;
    DomainHomographConfidence confidence;
    std::optional<std::size_t> label_index;
    std::optional<std::uint32_t> code_point;
    // Offset in DomainHomographReport::unicode_domain, not in the original input.
    std::optional<std::size_t> unicode_domain_byte_offset;
    // Offset in DomainHomographReport::input_domain when the finding concerns source spelling.
    std::optional<std::size_t> input_byte_offset;
    std::string detail;
    std::string explanation;
};

struct DomainHomographLabel {
    std::size_t index{};
    std::string unicode_label;
    std::string ascii_label;
    // Unicode Script short names (ISO 15924), in deterministic order.
    std::vector<std::string> scripts;
    std::string visual_skeleton;
    bool contains_non_ascii{};
    bool was_punycode_in_input{};
    bool has_mixed_scripts{};
};

struct DomainHomographComparison {
    std::string reference_unicode_domain;
    std::string reference_ascii_domain;
    std::string reference_visual_skeleton;
    bool domains_identical{};
    bool skeletons_match{};
};

struct DomainHomographOptions {
    // Optional user-supplied reference for a direct visual-similarity comparison. This performs
    // no network lookup and does not imply that either domain is trusted or malicious.
    std::optional<std::string> comparison_domain;
};

struct DomainHomographReport {
    std::string input_domain;
    // UTS #46 non-transitional mappings, with ASCII-compatible dot separators. A trailing root
    // dot is retained in both normalized forms.
    std::string unicode_domain;
    std::string ascii_domain;
    // UTS #39 skeleton; useful as a comparison aid, not as a browser rendering prediction.
    std::string visual_skeleton;
    std::vector<DomainHomographLabel> labels;
    std::vector<DomainHomographFinding> findings;
    std::size_t finding_count{};
    bool findings_truncated{};
    bool contains_internationalized_labels{};
    bool input_contains_punycode{};
    bool visual_skeleton_is_ascii_domain_candidate{};
    std::optional<DomainHomographComparison> comparison;
};

// Inspects one bare DNS domain name. URLs, user-info, ports, paths, and IP literals are not
// accepted. Internationalized labels are validated using ICU UTS #46 with STD3, Bidi, ContextJ,
// ContextO, and non-transitional processing. Confusable and script-mixing results are heuristics;
// no reputation lookup or maliciousness determination is performed.
[[nodiscard]] OperationResult<DomainHomographReport>
inspect_domain_homograph(std::string_view domain, const DomainHomographOptions& options = {});

[[nodiscard]] std::string to_string(DomainHomographFindingKind kind);
[[nodiscard]] std::string to_string(DomainHomographConfidence confidence);

} // namespace nudglet::diagnostics
