// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace nudglet::diagnostics {

struct PublicHttpHopResponse {
    int status_code{};
    std::optional<std::string> location;
};

// Sends one HEAD request to a public HTTP(S) host with redirect following disabled. It validates
// every connected socket address, rejects credentials and nonstandard ports, verifies TLS, and
// bounds the request duration and response data. A small ranged GET is used only when the server
// explicitly rejects HEAD with 405 or 501.
[[nodiscard]] OperationResult<PublicHttpHopResponse>
perform_public_http_hop(std::string_view url,
                        bool user_confirmed_network_access,
                        std::chrono::milliseconds timeout = std::chrono::seconds{15},
                        std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
