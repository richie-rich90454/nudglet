// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kDnsTlsDiagnoserMaximumHostnameBytes = 253U;
inline constexpr std::size_t kDnsTlsDiagnoserMaximumRecordsPerQuery = 128U;
inline constexpr std::size_t kDnsTlsDiagnoserMaximumTxtBytes = 4U << 10U;
inline constexpr std::size_t kDnsTlsDiagnoserMaximumCertificateChain = 16U;
inline constexpr std::size_t kDnsTlsDiagnoserMaximumSubjectAltNames = 128U;
inline constexpr std::size_t kDnsTlsDiagnoserMaximumTlsAddresses = 4U;
inline constexpr std::chrono::milliseconds kDnsTlsDiagnoserMaximumDuration{30'000};

enum class DnsRecordType { a, aaaa, cname, mx, txt };
enum class DnsQueryStatus {
    success,
    no_records,
    name_not_found,
    timed_out,
    refused,
    server_failure,
    resolver_unavailable,
    malformed_response,
    network_failure,
    not_attempted_deadline
};
enum class DnsTlsConnectionStatus {
    not_attempted,
    connected,
    no_public_address,
    timed_out,
    blocked_address,
    connection_failure,
    tls_failure,
    unsupported_tls_backend
};

struct DnsRecordAnswer {
    // IPv4/IPv6 address, canonical DNS name, MX exchange, or concatenated TXT payload.
    std::string value;
    std::uint32_t ttl_seconds{};
    std::uint16_t priority{}; // Set for MX records; zero for all other types.
};

struct DnsQueryReport {
    DnsRecordType type{DnsRecordType::a};
    DnsQueryStatus status{DnsQueryStatus::network_failure};
    std::vector<DnsRecordAnswer> answers;
    std::string explanation;
    bool answers_truncated{};
};

struct DnsTlsCertificate {
    std::string subject;
    std::string issuer;
    std::string not_before_utc;
    std::string not_after_utc;
    std::string sha256_fingerprint;
    std::vector<std::string> subject_alternative_names;
    bool expired{};
    bool subject_alternative_names_truncated{};
};

struct DnsTlsConnectionReport {
    DnsTlsConnectionStatus status{DnsTlsConnectionStatus::not_attempted};
    std::string tls_version;
    std::string cipher;
    std::string explanation;
    std::string certificate_verification_message;
    bool certificate_chain_trusted{};
    bool hostname_matches{};
    bool certificate_expired{};
    std::vector<DnsTlsCertificate> certificate_chain;
    bool certificate_chain_truncated{};
};

struct DnsTlsDiagnoserReport {
    // ASCII IDNA hostname queried and used for TLS verification/SNI.
    std::string hostname;
    std::vector<DnsQueryReport> dns_queries;
    DnsTlsConnectionReport tls;
    bool private_or_reserved_addresses_found{};
};

struct DnsTlsDiagnoserOptions {
    // Required before any query reaches the system-configured DNS resolver or a TLS endpoint.
    bool user_confirmed_network_access{};
    std::chrono::milliseconds maximum_duration{kDnsTlsDiagnoserMaximumDuration};
    std::size_t maximum_tls_addresses{kDnsTlsDiagnoserMaximumTlsAddresses};
};

// Queries the system-configured resolver for A, AAAA, CNAME, MX, and TXT records, then performs
// a TLS handshake without sending HTTP/application data. DNS queries can disclose the hostname
// to the configured resolver. TLS is attempted only against a DNS answer classified as globally
// routable, and the selected address is pinned and rechecked when its socket is created. Explicit
// user consent is mandatory. System resolver and CA trust configuration may be read; no result
// files are written by this operation.
[[nodiscard]] OperationResult<DnsTlsDiagnoserReport>
diagnose_dns_tls(std::string_view hostname, const DnsTlsDiagnoserOptions& options = {},
                 std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(DnsRecordType type) noexcept;
[[nodiscard]] std::string_view to_string(DnsQueryStatus status) noexcept;
[[nodiscard]] std::string_view to_string(DnsTlsConnectionStatus status) noexcept;

} // namespace nudglet::diagnostics
