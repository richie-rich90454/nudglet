// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <string>
#include <vector>

namespace nudglet::platform {

[[nodiscard]] OperationResult<std::vector<std::string>> utf8_command_line_arguments(int argc, char** argv);

} // namespace nudglet::platform
