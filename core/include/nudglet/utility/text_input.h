// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <istream>
#include <optional>
#include <string>
#include <string_view>

namespace nudglet::utility {

inline constexpr std::size_t kMaximumTextInputBytes = 1U << 20U;

struct TextInputRequest {
    std::optional<std::string> argument;
    std::optional<std::filesystem::path> file;
    bool read_stdin{};
};

[[nodiscard]] OperationResult<std::string> read_text_input(const TextInputRequest& request,
                                                           std::istream& standard_input,
                                                           std::string_view operation_name);

} // namespace nudglet::utility
