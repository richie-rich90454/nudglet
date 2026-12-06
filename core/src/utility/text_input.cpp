// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/utility/text_input.h"

#include <array>
#include <fstream>
#include <system_error>

namespace nudglet::utility {
namespace {

[[nodiscard]] OperationResult<std::string> read_bounded_text(std::istream& input,
                                                             std::string_view operation_name) {
    std::string text;
    std::array<char, 8192> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > kMaximumTextInputBytes - text.size()) {
            return OperationError{OperationErrorCode::invalid_input,
                                  std::string(operation_name) +
                                      " accepts up to 1 MiB of UTF-8 text per operation."};
        }
        text.append(buffer.data(), count);
    }
    if (input.bad()) {
        return OperationError{OperationErrorCode::io_error, "Could not read the complete UTF-8 text input."};
    }
    return text;
}

} // namespace

OperationResult<std::string> read_text_input(const TextInputRequest& request, std::istream& standard_input,
                                             std::string_view operation_name) {
    const auto source_count = static_cast<int>(request.argument.has_value()) +
                              static_cast<int>(request.file.has_value()) +
                              static_cast<int>(request.read_stdin);
    if (source_count != 1) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Provide exactly one input source: a text argument, --file, or --stdin."};
    }
    if (request.argument.has_value()) {
        if (request.argument->size() > kMaximumTextInputBytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  std::string(operation_name) +
                                      " accepts up to 1 MiB of UTF-8 text per operation."};
        }
        return *request.argument;
    }
    if (request.file.has_value()) {
        std::error_code filesystem_error;
        const auto file_status = std::filesystem::status(*request.file, filesystem_error);
        if (filesystem_error) {
            const auto code =
                filesystem_error == std::errc::no_such_file_or_directory ? OperationErrorCode::not_found
                : filesystem_error == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                                   : OperationErrorCode::io_error;
            return OperationError{code,
                                  "Could not inspect the UTF-8 text file: " + filesystem_error.message()};
        }
        if (!std::filesystem::exists(file_status)) {
            return OperationError{OperationErrorCode::not_found, "The UTF-8 text file does not exist."};
        }
        if (!std::filesystem::is_regular_file(file_status)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The UTF-8 text input path is not a regular file."};
        }
        std::ifstream input(*request.file, std::ios::binary);
        if (!input) {
            return OperationError{OperationErrorCode::io_error, "Could not open the UTF-8 text file."};
        }
        return read_bounded_text(input, operation_name);
    }
    return read_bounded_text(standard_input, operation_name);
}

} // namespace nudglet::utility
