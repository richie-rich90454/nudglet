// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <istream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kUnicodeDetectiveMaximumInputBytes = 1U << 20U;

struct UnicodeInputRequest {
    std::optional<std::string> argument;
    std::optional<std::filesystem::path> file;
    bool read_stdin{};
};

enum class UnicodeFindingKind {
    zero_width_character,
    nonbreaking_space,
    confusable_candidate,
    bidirectional_control,
    unusual_whitespace,
    control_character,
    default_ignorable_character
};

struct UnicodeFinding {
    UnicodeFindingKind kind;
    std::size_t byte_offset;
    std::size_t byte_length;
    std::size_t character_index;
    std::uint32_t code_point;
    std::string unicode_name;
    std::string category;
    std::string explanation;
};

struct UnicodeReport {
    std::size_t byte_count;
    std::size_t character_count;
    bool is_nfc_normalized;
    bool is_nfkc_normalized;
    std::size_t finding_count;
    bool findings_truncated;
    std::vector<UnicodeFinding> findings;
};

[[nodiscard]] OperationResult<UnicodeReport> inspect_unicode_text(std::string_view text);

[[nodiscard]] OperationResult<std::string> read_unicode_input(const UnicodeInputRequest& request,
                                                              std::istream& standard_input);

[[nodiscard]] std::string to_string(UnicodeFindingKind kind);

} // namespace nudglet::diagnostics
