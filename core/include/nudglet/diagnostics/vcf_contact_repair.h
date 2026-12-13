// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kVcfContactRepairHardMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kVcfContactRepairHardMaximumContacts = 100'000U;
inline constexpr std::size_t kVcfContactRepairHardMaximumPropertiesPerContact = 4'096U;
inline constexpr std::size_t kVcfContactRepairHardMaximumPhysicalLineBytes = 256U << 10U;
inline constexpr std::size_t kVcfContactRepairHardMaximumLines = 250'000U;
inline constexpr std::size_t kVcfContactRepairHardMaximumFindings = 20'000U;
inline constexpr std::size_t kVcfContactRepairHardMaximumComparisons = 1'000'000U;
inline constexpr std::size_t kVcfContactRepairHardMaximumPreviewBytes = 32U << 20U;

enum class VcfFindingSeverity { information, warning, error };
enum class VcfFindingKind {
    encoding_detected,
    unsupported_encoding,
    invalid_utf8,
    malformed_line,
    folded_line,
    unmatched_card_boundary,
    unsupported_version,
    missing_version,
    missing_formatted_name,
    missing_structured_name,
    duplicate_property,
    invalid_quoted_printable,
    unsupported_binary_encoding,
    email_normalized,
    phone_normalized,
    duplicate_contact,
    conflicting_merge_fields,
    input_truncated_by_limit
};

struct VcfContactRepairOptions {
    std::size_t maximum_input_bytes{8U << 20U};
    std::size_t maximum_contacts{50'000U};
    std::size_t maximum_properties_per_contact{2'048U};
    std::size_t maximum_physical_line_bytes{64U << 10U};
    std::size_t maximum_lines{100'000U};
    std::size_t maximum_findings{10'000U};
    std::size_t maximum_duplicate_comparisons{250'000U};
    std::size_t maximum_preview_bytes{16U << 20U};
    bool normalize_email_addresses{true};
    bool normalize_phone_numbers{true};
};

struct VcfContactProperty {
    // Property names and parameter names are ASCII uppercase. Values are decoded UTF-8.
    std::string group;
    std::string name;
    std::vector<std::pair<std::string, std::string>> parameters;
    std::string value;
    bool value_is_binary{};
};

struct VcfContactReview {
    std::size_t index{};
    std::string version;
    std::string formatted_name;
    std::string uid;
    std::vector<VcfContactProperty> properties;
    bool structurally_valid{true};
};

struct VcfRepairFinding {
    VcfFindingKind kind{VcfFindingKind::malformed_line};
    VcfFindingSeverity severity{VcfFindingSeverity::warning};
    std::size_t contact_index{}; // zero when the issue is outside a complete card
    std::size_t property_index{};
    std::string property_name; // Never includes the field value.
    std::string explanation;   // Intentionally value-free to avoid leaking contact data.
};

struct VcfMergeSuggestion {
    // Contact indexes are one-based in source order. The earliest contact is the stable survivor.
    std::size_t survivor_contact_index{};
    std::vector<std::size_t> duplicate_contact_indexes;
    std::vector<std::string> fields_to_copy;
    std::vector<std::string> conflicting_fields;
    // A review-only merged vCard. Conflicting fields are excluded and listed above.
    std::string merged_preview;
};

struct VcfContactRepairReport {
    std::uint32_t schema_version{1U};
    std::string detected_encoding;
    bool input_was_converted{};
    std::vector<VcfContactReview> contacts;
    std::vector<VcfRepairFinding> findings;
    std::vector<VcfMergeSuggestion> merge_suggestions;
    // Review-only, canonical UTF-8 preview. Never written or applied by this API.
    std::string normalized_preview;
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t duplicate_comparisons{};
    std::size_t findings_omitted{};
    std::size_t contacts_omitted{};
    bool preview_available{true};
    bool findings_truncated{};
    bool duplicate_scan_truncated{};
};

// Parses bounded vCard 2.1, 3.0, and 4.0 data. UTF-8 and UTF-8 BOM input are supported,
// along with UTF-16LE/BE BOM input and common explicitly declared property charsets. vCard 2.1
// quoted-printable text is decoded when valid. Unsupported or malformed content is reported and
// excluded from unsafe candidate output. The original input is never changed or written.
//
// The returned contact model and previews intentionally contain contact data for review. Finding
// explanations are value-free. No file paths, network access, or external services are used.
[[nodiscard]] OperationResult<VcfContactRepairReport>
repair_vcf_contacts(std::string_view input, const VcfContactRepairOptions& options = {},
                    std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(VcfFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(VcfFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
