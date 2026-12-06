// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/command_line.h"

#include <cstddef>
#include <string>
#include <vector>

namespace nudglet::platform {

OperationResult<std::vector<std::string>> utf8_command_line_arguments(int argc, char** argv) {
    if (argc < 0 || (argc > 0 && argv == nullptr)) {
        return OperationError{OperationErrorCode::internal_error, "Could not read the process command line."};
    }
    std::vector<std::string> arguments;
    arguments.reserve(static_cast<std::size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        if (argv[index] == nullptr) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The process command line contains a missing argument."};
        }
        arguments.emplace_back(argv[index]);
    }
    return arguments;
}

} // namespace nudglet::platform
