// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>
#include <variant>

namespace nudglet {

enum class OperationErrorCode {
    invalid_input,
    not_found,
    permission_denied,
    io_error,
    cancelled,
    unsupported,
    internal_error
};

struct OperationError {
    OperationErrorCode code;
    std::string message;
};

template <typename T> using OperationResult = std::variant<T, OperationError>;

[[nodiscard]] inline std::string to_string(OperationErrorCode code) {
    switch (code) {
    case OperationErrorCode::invalid_input:
        return "invalid_input";
    case OperationErrorCode::not_found:
        return "not_found";
    case OperationErrorCode::permission_denied:
        return "permission_denied";
    case OperationErrorCode::io_error:
        return "io_error";
    case OperationErrorCode::cancelled:
        return "cancelled";
    case OperationErrorCode::unsupported:
        return "unsupported";
    case OperationErrorCode::internal_error:
        return "internal_error";
    }
    return "unknown";
}

} // namespace nudglet
