// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workers/network_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>

namespace nudglet::workers {

struct NetworkWorkerClientOptions {
    // The helper path is explicit or resolved only as an installed sibling of the application.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::size_t maximum_url_bytes{kNetworkWorkerMaximumUrlBytes};
};

// Performs one consent-gated public HTTP hop through a separately installed libcurl worker.
// The worker follows no redirects, writes no files, and returns only a status and a sanitized
// redirect location. The URL, credentials, query values, and response bodies are never logged.
class NetworkWorkerClient final {
  public:
    explicit NetworkWorkerClient(NetworkWorkerClientOptions options);

    [[nodiscard]] OperationResult<NetworkWorkerHop>
    hop(std::string_view url, bool user_confirmed_network_access, std::string request_id,
        std::stop_token cancellation = {}) const;

  private:
    NetworkWorkerClientOptions options_;
};

} // namespace nudglet::workers
