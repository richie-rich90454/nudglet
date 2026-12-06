// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/command_line.h"

#include <Windows.h>
#include <shellapi.h>

#include <cwchar>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::platform {
namespace {

struct LocalArgvDeleter {
    void operator()(wchar_t** arguments) const noexcept {
        if (arguments != nullptr) {
            static_cast<void>(LocalFree(arguments));
        }
    }
};

using LocalArgv = std::unique_ptr<wchar_t*, LocalArgvDeleter>;

} // namespace

OperationResult<std::vector<std::string>> utf8_command_line_arguments(int, char**) {
    int argument_count = 0;
    const LocalArgv arguments(CommandLineToArgvW(GetCommandLineW(), &argument_count));
    if (arguments == nullptr) {
        return OperationError{OperationErrorCode::internal_error, "Could not read the Windows command line."};
    }

    std::vector<std::string> utf8_arguments;
    utf8_arguments.reserve(static_cast<std::size_t>(argument_count));
    for (int index = 0; index < argument_count; ++index) {
        const auto wide_length = static_cast<int>(std::wcslen(arguments.get()[index]));
        if (wide_length == 0) {
            utf8_arguments.emplace_back();
            continue;
        }
        const auto utf8_length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arguments.get()[index],
                                                     wide_length, nullptr, 0, nullptr, nullptr);
        if (utf8_length <= 0) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A command-line argument is not valid Unicode."};
        }

        std::string argument(static_cast<std::size_t>(utf8_length), '\0');
        const auto converted_length =
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, arguments.get()[index], wide_length,
                                argument.data(), utf8_length, nullptr, nullptr);
        if (converted_length != utf8_length) {
            return OperationError{OperationErrorCode::internal_error,
                                  "Could not convert a command-line argument to UTF-8."};
        }
        utf8_arguments.push_back(std::move(argument));
    }
    return utf8_arguments;
}

} // namespace nudglet::platform
