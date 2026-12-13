// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace nudglet::workers {

inline constexpr std::uint32_t kNetworkWorkerProtocolVersion = 1U;
// One hop accepts the same 8 KiB URL bound as the existing public HTTP hop operation.
inline constexpr std::size_t kNetworkWorkerMaximumUrlBytes = 8U * 1'024U;
inline constexpr std::size_t kNetworkWorkerMaximumLocationBytes = 8U * 1'024U;
// The request is one bounded URL plus a small envelope; the response is a status and at most one
// sanitized redirect location. Both stay far below the 1 MiB framed JSON limit.
inline constexpr std::size_t kNetworkWorkerMaximumRequestBytes = 16U * 1'024U;
inline constexpr std::size_t kNetworkWorkerMaximumReportBytes = 16U * 1'024U;
// The single hop inherits the existing operation's 15-second total time limit.
inline constexpr std::uint32_t kNetworkWorkerHopTimeoutMilliseconds = 15'000U;

struct NetworkWorkerHopRequest {
    // Absolute HTTP or HTTPS URL. Scheme, port, credential, host-name, and connected-address
    // policy is revalidated by the bounded core hop inside the worker before any socket opens.
    std::string url;
};

struct NetworkWorkerHop {
    // Final HTTP status of the single hop, or 0 when the server returned no status.
    int status_code{};
    // Redirect target with user information, query, and fragment removed. Absent when the
    // response carried no usable Location header.
    std::optional<std::string> location;
};

// True only for a URL that is nonempty, within the 8 KiB bound, and free of NUL bytes. The
// remaining URL policy belongs to the bounded core hop.
[[nodiscard]] inline bool network_hop_url_within_bounds(std::string_view url) noexcept {
    return !url.empty() && url.size() <= kNetworkWorkerMaximumUrlBytes &&
           url.find('\0') == std::string_view::npos;
}

// Decodes one bounded hop request. The object must contain exactly protocol_version, operation,
// url, and network_consent. Consent must be the JSON boolean true: an absent, non-boolean, or
// false value is rejected and is never implied. Operation must be "public_http_hop".
[[nodiscard]] OperationResult<NetworkWorkerHopRequest>
decode_network_worker_hop_request(std::string_view payload_json);

// Decodes one bounded hop response. Status must be 0 or a valid HTTP status, and the optional
// location must be a bounded, nonempty string without control bytes.
[[nodiscard]] OperationResult<NetworkWorkerHop> decode_network_worker_hop(std::string_view payload_json);

} // namespace nudglet::workers
