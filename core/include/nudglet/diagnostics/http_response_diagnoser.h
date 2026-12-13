// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kHttpResponseDiagnoserMaximumMessageBytes = 2U * 1'024U * 1'024U;
inline constexpr std::size_t kHttpResponseDiagnoserMaximumHeaderBytes = 64U * 1'024U;
inline constexpr std::size_t kHttpResponseDiagnoserMaximumBodyBytes = 1U * 1'024U * 1'024U;
inline constexpr std::size_t kHttpResponseDiagnoserMaximumLineBytes = 8U * 1'024U;
inline constexpr std::size_t kHttpResponseDiagnoserMaximumHeaders = 256U;
inline constexpr std::size_t kHttpResponseDiagnoserMaximumFindings = 128U;

enum class HttpResponseFindingKind {
    unexpected_status,
    malformed_header,
    duplicate_header,
    inconsistent_header,
    content_type_body_mismatch,
    content_encoding_inconsistent,
    redirect_missing_location,
    location_without_redirect,
    redirect_target,
    invalid_location,
    cors_origin_missing,
    cors_origin_mismatch,
    cors_credentials_wildcard,
    cors_method_mismatch,
    cors_header_mismatch,
    cors_cache_variance_missing,
    content_length_mismatch,
    payload_truncated,
    malformed_transfer_encoding,
    response_body_forbidden,
    tls_failure,
    transport_failure
};

enum class HttpResponseFindingSeverity { information, warning, error };

// This summary deliberately excludes user-info, paths, query strings, and fragments. It is
// attached to redirect findings so the destination can be reviewed without retaining secrets.
struct HttpResponseSafeLocation {
    bool absolute{};
    std::optional<std::string> scheme;
    std::optional<std::string> host;
    std::optional<std::uint16_t> port;
    std::size_t path_segment_count{};
    bool has_query{};
    bool has_fragment{};
};

struct HttpResponseFinding {
    HttpResponseFindingKind kind{HttpResponseFindingKind::inconsistent_header};
    HttpResponseFindingSeverity severity{HttpResponseFindingSeverity::warning};
    // Header names are validated HTTP tokens and normalized to lowercase. Header values and
    // body bytes are never retained in findings.
    std::optional<std::string> header_name;
    std::optional<int> status_code;
    std::optional<std::size_t> expected_bytes;
    std::optional<std::size_t> observed_bytes;
    std::optional<HttpResponseSafeLocation> safe_location;
    std::string detail;
};

enum class HttpResponseExternalFailure {
    tls_certificate,
    tls_protocol,
    dns_resolution,
    timeout,
    connection_refused,
    connection_reset,
    proxy,
    other_transport
};

struct HttpResponseCorsRequest {
    // Origin is compared after scheme/host normalization and is never copied into the report.
    std::string origin;
    // For a preflight, this is the requested target method (from
    // Access-Control-Request-Method); otherwise it is the actual request method.
    std::optional<std::string> method;
    // For a preflight, these are the names from Access-Control-Request-Headers.
    std::vector<std::string> headers;
    std::optional<bool> preflight;
};

struct HttpResponseDiagnoserInput {
    // Views are consumed synchronously and are not retained; backing storage must remain valid
    // until diagnose_http_response returns.
    // Optional raw HTTP/1.0 or HTTP/1.1 request. It is parsed only to extract safe metadata and
    // CORS preflight context; the request is never sent.
    std::optional<std::string_view> request_message;
    // Raw HTTP/1.0 or HTTP/1.1 response. It is required unless external_failure is supplied alone.
    // The operation inspects only these supplied bytes.
    std::string_view response_message;
    // Optional structured result from a separate caller-provided observation. No transport is
    // invoked by this operation; provide this when no HTTP response text exists or to annotate it.
    std::optional<HttpResponseExternalFailure> external_failure;
};

struct HttpResponseDiagnoserOptions {
    // Empty means status is not checked against an expectation.
    std::vector<int> expected_statuses;
    // Optional CORS request context. When absent, a supplied request message is used to derive
    // Origin and preflight fields. Nonempty explicit values take precedence over parsed fields.
    std::optional<HttpResponseCorsRequest> cors_request;
};

struct HttpResponseDiagnoserReport {
    // This is always false: this operation is offline and does not make or imply a request.
    bool network_access_performed{};
    std::optional<std::string> request_method;
    std::optional<int> response_status;
    std::optional<std::string> response_version;
    std::size_t response_header_count{};
    // Bytes in the supplied HTTP body section, including any transfer-coding framing.
    std::size_t response_body_bytes{};
    std::vector<HttpResponseFinding> findings;
    std::size_t finding_count{};
    bool findings_truncated{};
};

// Diagnoses explicitly supplied HTTP/1.0 or HTTP/1.1 message text. HTTP/2 pseudoheaders,
// network access, redirects, and remote observations are outside this operation's scope.
// Parse/resource errors are returned as OperationError; diagnostic findings contain only safe
// status/count/header-name metadata and redacted redirect summaries, never message values.
[[nodiscard]] OperationResult<HttpResponseDiagnoserReport>
diagnose_http_response(const HttpResponseDiagnoserInput& input,
                       const HttpResponseDiagnoserOptions& options = {},
                       std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(HttpResponseFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(HttpResponseFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(HttpResponseExternalFailure failure) noexcept;

// Serializes only diagnostic metadata retained by the report. Redirect hostnames remain
// hidden unless the caller explicitly enables their inclusion; message bytes and header values
// are never serialized.
[[nodiscard]] std::string serialize_http_response_diagnoser_report_json(
    const HttpResponseDiagnoserReport& report, bool include_redirect_hostnames = false);

} // namespace nudglet::diagnostics
