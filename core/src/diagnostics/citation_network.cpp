// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/citation_auditor.h"
#include "nudglet/diagnostics/public_http_hop.h"

#include <curl/curl.h>
#include <unicode/uidna.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#endif

namespace nudglet::diagnostics {
namespace {

using Clock = std::chrono::steady_clock;
inline constexpr std::size_t kMaximumUrlBytes = kCitationNetworkMaximumTargetBytes;
inline constexpr std::size_t kMaximumHeaderBytes = 16U * 1'024U;
inline constexpr std::size_t kMaximumBodyBytes = 64U * 1'024U;
inline constexpr std::size_t kMaximumRedirects = 5;
inline constexpr auto kMaximumRequestDuration = std::chrono::seconds(15);
inline constexpr long kMaximumConnectTimeoutMs = 3'000L;

struct CurlUrlDeleter {
    void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};
using CurlUrl = std::unique_ptr<CURLU, CurlUrlDeleter>;

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string port;
    std::string canonical_url;
};

struct HeaderContext {
    std::size_t bytes{};
    std::string location;
    bool limit_exceeded{};
    bool callback_failed{};
};

struct BodyContext {
    std::size_t bytes{};
    bool limit_exceeded{};
};

struct HttpResult {
    CURLcode curl_code{CURLE_FAILED_INIT};
    long status{};
    std::string location;
    bool header_limit_exceeded{};
    bool body_limit_exceeded{};
    bool blocked_address{};
};

struct OpenSocketContext {
    bool blocked_address{};
};

[[nodiscard]] bool initialize_http_client() {
    static std::once_flag initialization;
    static CURLcode initialization_result = CURLE_FAILED_INIT;
    std::call_once(initialization, [] { initialization_result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    return initialization_result == CURLE_OK;
}

[[nodiscard]] bool parse_ip_address(std::string_view host, std::array<unsigned char, 16>& bytes, int& family);

[[nodiscard]] char lower_ascii(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] std::string lowercase(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), lower_ascii);
    return result;
}

[[nodiscard]] std::optional<std::string> get_url_part(CURLU* parsed, CURLUPart part,
                                                      CURLUcode* error = nullptr) {
    char* value = nullptr;
    const auto code = curl_url_get(parsed, part, &value, 0);
    if (error != nullptr) {
        *error = code;
    }
    if (code != CURLUE_OK) {
        return std::nullopt;
    }
    std::string result(value);
    curl_free(value);
    return result;
}

[[nodiscard]] OperationResult<std::string> host_to_ascii(std::string_view host) {
    std::array<unsigned char, 16> address_bytes{};
    int family = AF_UNSPEC;
    if (parse_ip_address(host, address_bytes, family)) {
        return std::string(host);
    }
    if (host.size() > kMaximumUrlBytes) {
        return OperationError{OperationErrorCode::invalid_input, "The URL host exceeds the 8 KiB limit."};
    }
    UErrorCode status = U_ZERO_ERROR;
    constexpr std::uint32_t flags =
        UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ | UIDNA_NONTRANSITIONAL_TO_ASCII;
    using UidnaHandle = std::unique_ptr<UIDNA, decltype(&uidna_close)>;
    UidnaHandle idna(uidna_openUTS46(flags, &status), uidna_close);
    if (U_FAILURE(status) || !idna) {
        return OperationError{OperationErrorCode::internal_error,
                              "Internationalized host validation failed."};
    }
    std::vector<char> output(host.size() * 4U + 64U);
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    const auto output_length =
        uidna_nameToASCII_UTF8(idna.get(), host.data(), static_cast<std::int32_t>(host.size()), output.data(),
                               static_cast<std::int32_t>(output.size()), &info, &status);
    if (U_FAILURE(status) || info.errors != 0U || output_length <= 0) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The internationalized URL host is not a valid DNS name."};
    }
    std::string ascii(output.data(), static_cast<std::size_t>(output_length));
    std::transform(ascii.begin(), ascii.end(), ascii.begin(), lower_ascii);
    return ascii;
}

[[nodiscard]] bool is_blocked_hostname(std::string_view host) {
    std::string lowered(host);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), lower_ascii);
    for (const auto suffix : {".localhost", ".local", ".internal", ".home", ".lan", ".test", ".invalid"}) {
        const std::string_view suffix_view(suffix);
        if (lowered.size() >= suffix_view.size() &&
            lowered.compare(lowered.size() - suffix_view.size(), suffix_view.size(), suffix_view) == 0) {
            return true;
        }
    }
    return lowered == "localhost" || lowered == "local" || lowered == "internal";
}

[[nodiscard]] bool parse_ip_address(std::string_view host, std::array<unsigned char, 16>& bytes,
                                    int& family) {
    if (host.size() >= 2U && host.front() == '[' && host.back() == ']') {
        host.remove_prefix(1U);
        host.remove_suffix(1U);
    }
    const std::string owned(host);
#ifdef _WIN32
    if (InetPtonA(AF_INET, owned.c_str(), bytes.data()) == 1) {
#else
    if (inet_pton(AF_INET, owned.c_str(), bytes.data()) == 1) {
#endif
        family = AF_INET;
        return true;
    }
#ifdef _WIN32
    if (InetPtonA(AF_INET6, owned.c_str(), bytes.data()) == 1) {
#else
    if (inet_pton(AF_INET6, owned.c_str(), bytes.data()) == 1) {
#endif
        family = AF_INET6;
        return true;
    }
    return false;
}

[[nodiscard]] bool is_public_ipv4(std::uint32_t address) noexcept {
    const auto in_subnet = [address](std::uint32_t network, std::uint32_t mask) {
        return (address & mask) == network;
    };
    if (in_subnet(0x00000000U, 0xff000000U) || in_subnet(0x0a000000U, 0xff000000U) ||
        in_subnet(0x64400000U, 0xffc00000U) || in_subnet(0x7f000000U, 0xff000000U) ||
        in_subnet(0xa9fe0000U, 0xffff0000U) || in_subnet(0xac100000U, 0xfff00000U) ||
        in_subnet(0xc0000000U, 0xffffff00U) || in_subnet(0xc0000200U, 0xffffff00U) ||
        in_subnet(0xc0586300U, 0xffffff00U) || in_subnet(0xc0a80000U, 0xffff0000U) ||
        in_subnet(0xc6120000U, 0xfffe0000U) || in_subnet(0xc6336400U, 0xffffff00U) ||
        in_subnet(0xcb007100U, 0xffffff00U) || in_subnet(0xe0000000U, 0xf0000000U)) {
        return false;
    }
    return address < 0xf0000000U;
}

[[nodiscard]] bool is_public_ipv6(const unsigned char* address) noexcept {
    if (address[0] < 0x20U || address[0] > 0x3fU) {
        return false;
    }
    const auto second_word = static_cast<unsigned int>((static_cast<unsigned int>(address[2]) << 8U) |
                                                       static_cast<unsigned int>(address[3]));
    if ((address[0] == 0x20U && address[1] == 0x01U && second_word <= 0x01ffU) ||
        (address[0] == 0x20U && address[1] == 0x01U && address[2] == 0x0dU && address[3] == 0xb8U) ||
        (address[0] == 0x20U && address[1] == 0x02U) ||
        (address[0] == 0x3fU && address[1] == 0xffU && (address[2] & 0xf0U) == 0U)) {
        return false;
    }
    return true;
}

[[nodiscard]] bool is_public_socket_address(const sockaddr* address) noexcept {
    if (address->sa_family == AF_INET) {
        const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(address);
        return is_public_ipv4(ntohl(ipv4->sin_addr.s_addr));
    }
    if (address->sa_family == AF_INET6) {
        const auto* ipv6 = reinterpret_cast<const sockaddr_in6*>(address);
        return is_public_ipv6(ipv6->sin6_addr.s6_addr);
    }
    return false;
}

[[nodiscard]] bool has_blocked_host_name(const ParsedUrl& url) {
    if (is_blocked_hostname(url.host)) {
        return true;
    }
    std::array<unsigned char, 16> literal_bytes{};
    int family = AF_UNSPEC;
    if (parse_ip_address(url.host, literal_bytes, family)) {
        if (family == AF_INET) {
            std::uint32_t address = 0;
            std::memcpy(&address, literal_bytes.data(), sizeof(address));
            return !is_public_ipv4(ntohl(address));
        }
        return !is_public_ipv6(literal_bytes.data());
    }
    return url.host.find('.') == std::string::npos ||
           std::any_of(url.host.begin(), url.host.end(), [](unsigned char byte) {
               return byte >= 0x80U || (std::isalnum(byte) == 0 && byte != '.' && byte != '-');
           });
}

[[nodiscard]] curl_socket_t open_socket_callback(void* userdata, curlsocktype purpose,
                                                 struct curl_sockaddr* address) noexcept {
    auto& context = *static_cast<OpenSocketContext*>(userdata);
    if (purpose != CURLSOCKTYPE_IPCXN || address == nullptr ||
        !is_public_socket_address(reinterpret_cast<const sockaddr*>(&address->addr))) {
        context.blocked_address = true;
        return CURL_SOCKET_BAD;
    }
    return ::socket(address->family, address->socktype, address->protocol);
}

[[nodiscard]] OperationResult<ParsedUrl> parse_network_url(std::string_view input) {
    if (input.empty() || input.size() > kMaximumUrlBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "A checked URL is empty or exceeds the 8 KiB URL limit."};
    }
    CurlUrl parsed(curl_url());
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, std::string(input).c_str(), 0) != CURLUE_OK) {
        return OperationError{OperationErrorCode::invalid_input, "The checked URL could not be parsed."};
    }
    const auto scheme_value = get_url_part(parsed.get(), CURLUPART_SCHEME);
    const auto host_value = get_url_part(parsed.get(), CURLUPART_HOST);
    if (!scheme_value.has_value() || !host_value.has_value()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The checked URL must include a host and scheme."};
    }
    const auto scheme = lowercase(*scheme_value);
    if (scheme != "http" && scheme != "https") {
        return OperationError{OperationErrorCode::invalid_input, "Only HTTP and HTTPS URLs can be checked."};
    }
    CURLUcode username_code = CURLUE_OK;
    const auto username = get_url_part(parsed.get(), CURLUPART_USER, &username_code);
    CURLUcode password_code = CURLUE_OK;
    const auto password = get_url_part(parsed.get(), CURLUPART_PASSWORD, &password_code);
    if (username.has_value() || password.has_value()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Credential-bearing URLs are not sent to remote hosts."};
    }

    CURLUcode port_code = CURLUE_OK;
    auto port = get_url_part(parsed.get(), CURLUPART_PORT, &port_code);
    if (port_code == CURLUE_NO_PORT) {
        port = scheme == "https" ? "443" : "80";
    } else if (port_code != CURLUE_OK || !port.has_value()) {
        return OperationError{OperationErrorCode::invalid_input, "The checked URL has an invalid port."};
    }
    if ((*port != "80" && *port != "443") || (scheme == "https" && *port != "443") ||
        (scheme == "http" && *port != "80")) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Only standard HTTP (80) and HTTPS (443) ports are checked."};
    }

    auto host = *host_value;
    if (host.size() >= 2U && host.front() == '[' && host.back() == ']') {
        host = host.substr(1U, host.size() - 2U);
    }
    if (host.empty() || host.find('%') != std::string::npos) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The checked URL host is empty or contains a scoped address."};
    }
    const auto ascii_host_result = host_to_ascii(host);
    if (const auto* error = std::get_if<OperationError>(&ascii_host_result)) {
        return *error;
    }
    const auto ascii_host = std::get<std::string>(ascii_host_result);
    if (ascii_host != host &&
        curl_url_set(parsed.get(), CURLUPART_HOST, ascii_host.c_str(), 0) != CURLUE_OK) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The internationalized URL host could not be converted for network access."};
    }
    const auto canonical_url = get_url_part(parsed.get(), CURLUPART_URL);
    if (!canonical_url.has_value()) {
        return OperationError{OperationErrorCode::invalid_input, "The checked URL could not be normalized."};
    }
    return ParsedUrl{scheme, ascii_host, std::move(*port), *canonical_url};
}

[[nodiscard]] std::size_t header_callback(char* buffer, std::size_t size, std::size_t count,
                                          void* userdata) noexcept {
    auto& context = *static_cast<HeaderContext*>(userdata);
    if (size != 0U && count > static_cast<std::size_t>(-1) / size) {
        context.limit_exceeded = true;
        return 0U;
    }
    const auto bytes = size * count;
    if (bytes > kMaximumHeaderBytes - context.bytes) {
        context.limit_exceeded = true;
        return 0U;
    }
    context.bytes += bytes;
    try {
        const std::string_view line(buffer, bytes);
        if (line.starts_with("HTTP/")) {
            context.location.clear();
        } else if (line.size() >= 9U && lower_ascii(line[0]) == 'l' && lower_ascii(line[1]) == 'o' &&
                   lower_ascii(line[2]) == 'c' && lower_ascii(line[3]) == 'a' &&
                   lower_ascii(line[4]) == 't' && lower_ascii(line[5]) == 'i' &&
                   lower_ascii(line[6]) == 'o' && lower_ascii(line[7]) == 'n' && line[8] == ':') {
            const auto location = trim(line.substr(9U));
            if (location.size() > kMaximumUrlBytes) {
                context.limit_exceeded = true;
                return 0U;
            }
            context.location.assign(location);
        }
    } catch (...) {
        context.callback_failed = true;
        return 0U;
    }
    return bytes;
}

[[nodiscard]] std::size_t body_callback(char*, std::size_t size, std::size_t count, void* userdata) noexcept {
    auto& context = *static_cast<BodyContext*>(userdata);
    if (size != 0U && count > static_cast<std::size_t>(-1) / size) {
        context.limit_exceeded = true;
        return 0U;
    }
    const auto bytes = size * count;
    if (bytes > kMaximumBodyBytes - context.bytes) {
        context.limit_exceeded = true;
        return 0U;
    }
    context.bytes += bytes;
    return bytes;
}

[[nodiscard]] HttpResult perform_request(std::string_view url, bool use_get, long timeout_ms,
                                         std::stop_token cancellation) {
    CURL* raw = curl_easy_init();
    if (raw == nullptr) {
        return HttpResult{};
    }
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(raw, curl_easy_cleanup);
    HeaderContext header_context;
    BodyContext body_context;
    OpenSocketContext socket_context;

    auto set_option = [raw](CURLoption option, auto value) {
        return curl_easy_setopt(raw, option, value) == CURLE_OK;
    };
    const std::string owned_url(url);
    if (!set_option(CURLOPT_URL, owned_url.c_str()) || !set_option(CURLOPT_NOSIGNAL, 1L) ||
        !set_option(CURLOPT_FOLLOWLOCATION, 0L) || !set_option(CURLOPT_PROTOCOLS_STR, "http,https") ||
        !set_option(CURLOPT_REDIR_PROTOCOLS_STR, "http,https") || !set_option(CURLOPT_PROXY, "") ||
        !set_option(CURLOPT_NOPROXY, "*") || !set_option(CURLOPT_NETRC, CURL_NETRC_IGNORED) ||
        !set_option(CURLOPT_HTTPAUTH, CURLAUTH_NONE) || !set_option(CURLOPT_UNRESTRICTED_AUTH, 0L) ||
        !set_option(CURLOPT_SSL_VERIFYPEER, 1L) ||
        !set_option(CURLOPT_SSL_VERIFYHOST, 2L) ||
        !set_option(CURLOPT_CONNECTTIMEOUT_MS, std::min(kMaximumConnectTimeoutMs, timeout_ms)) ||
        !set_option(CURLOPT_TIMEOUT_MS, timeout_ms) || !set_option(CURLOPT_MAXREDIRS, 0L) ||
        !set_option(CURLOPT_USERAGENT, "Nudglet/0.1 (local citation link checker)") ||
        !set_option(CURLOPT_HEADERFUNCTION, header_callback) ||
        !set_option(CURLOPT_HEADERDATA, &header_context) ||
        !set_option(CURLOPT_WRITEFUNCTION, body_callback) || !set_option(CURLOPT_WRITEDATA, &body_context) ||
        !set_option(CURLOPT_NOPROGRESS, 0L) ||
        !set_option(
            CURLOPT_XFERINFOFUNCTION,
            +[](void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<std::stop_token*>(context)->stop_requested() ? 1 : 0;
            }) ||
        !set_option(CURLOPT_XFERINFODATA, &cancellation) ||
        !set_option(CURLOPT_OPENSOCKETFUNCTION, open_socket_callback) ||
        !set_option(CURLOPT_OPENSOCKETDATA, &socket_context)) {
        return HttpResult{CURLE_FAILED_INIT, 0L, {}, false, false, false};
    }
    if (use_get) {
        if (!set_option(CURLOPT_NOBODY, 0L) || !set_option(CURLOPT_HTTPGET, 1L) ||
            !set_option(CURLOPT_RANGE, "0-0")) {
            return HttpResult{CURLE_FAILED_INIT, 0L, {}, false, false, false};
        }
    } else if (!set_option(CURLOPT_NOBODY, 1L)) {
        return HttpResult{CURLE_FAILED_INIT, 0L, {}, false, false, false};
    }

    const auto code = curl_easy_perform(raw);
    long status = 0;
    static_cast<void>(curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &status));
    return HttpResult{code,
                      status,
                      std::move(header_context.location),
                      header_context.limit_exceeded || header_context.callback_failed,
                      body_context.limit_exceeded,
                      socket_context.blocked_address};
}

[[nodiscard]] std::optional<std::string> resolve_redirect(std::string_view base, std::string_view location) {
    if (location.empty() || location.size() > kMaximumUrlBytes) {
        return std::nullopt;
    }
    CurlUrl parsed(curl_url());
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, std::string(base).c_str(), 0) != CURLUE_OK ||
        curl_url_set(parsed.get(), CURLUPART_URL, std::string(location).c_str(), 0) != CURLUE_OK) {
        return std::nullopt;
    }
    return get_url_part(parsed.get(), CURLUPART_URL, nullptr);
}

[[nodiscard]] std::string sanitize_url_for_display(std::string_view input) {
    CurlUrl parsed(curl_url());
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, std::string(input).c_str(), 0) != CURLUE_OK) {
        return "[invalid URL]";
    }
    CURLUcode query_code = CURLUE_OK;
    const auto query = get_url_part(parsed.get(), CURLUPART_QUERY, &query_code);
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_USER, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_PASSWORD, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_QUERY, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_FRAGMENT, nullptr, 0));
    auto sanitized = get_url_part(parsed.get(), CURLUPART_URL, nullptr);
    if (!sanitized.has_value()) {
        return "[URL details hidden]";
    }
    if (query.has_value()) {
        sanitized->append("?…");
    }
    return *sanitized;
}

[[nodiscard]] std::optional<std::string> percent_encode_doi(std::string_view doi,
                                                            std::size_t maximum_encoded_bytes) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(std::min(doi.size(), maximum_encoded_bytes));
    for (const auto byte : doi) {
        const auto value = static_cast<unsigned char>(byte);
        const bool unreserved = (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
                                (value >= '0' && value <= '9') || value == '-' || value == '.' ||
                                value == '_' || value == '~' || value == '/';
        const auto added_bytes = static_cast<std::size_t>(unreserved ? 1U : 3U);
        if (added_bytes > maximum_encoded_bytes - encoded.size()) {
            return std::nullopt;
        }
        if (unreserved) {
            encoded.push_back(static_cast<char>(value));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[value >> 4U]);
            encoded.push_back(kHex[value & 0x0fU]);
        }
    }
    return encoded;
}

[[nodiscard]] CitationNetworkCheck check_one(CitationNetworkTargetKind kind, std::string target,
                                             std::string initial_url, std::stop_token cancellation) {
    CitationNetworkCheck check{kind,
                               CitationNetworkStatus::network_error,
                               kind == CitationNetworkTargetKind::url ? sanitize_url_for_display(target)
                                                                      : std::move(target),
                               {},
                               0,
                               0U,
                               {}};
    const auto deadline = Clock::now() + kMaximumRequestDuration;
    auto current_url = std::move(initial_url);
    for (;;) {
        if (cancellation.stop_requested()) {
            check.status = CitationNetworkStatus::cancelled;
            check.explanation = "The network check was cancelled.";
            return check;
        }
        const auto parsed_result = parse_network_url(current_url);
        if (const auto* error = std::get_if<OperationError>(&parsed_result)) {
            check.status = CitationNetworkStatus::invalid_target;
            check.explanation = error->message;
            check.final_url = sanitize_url_for_display(current_url);
            return check;
        }
        const auto& parsed = std::get<ParsedUrl>(parsed_result);
        current_url = parsed.canonical_url;
        if (has_blocked_host_name(parsed)) {
            check.status = CitationNetworkStatus::blocked_address;
            check.explanation = "The host is local, private, or outside the supported public-host format; no "
                                "request was sent to it.";
            check.final_url = sanitize_url_for_display(current_url);
            return check;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            check.status = CitationNetworkStatus::network_error;
            check.explanation = "The request exceeded its 15-second total time limit.";
            check.final_url = current_url;
            return check;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const auto timeout = static_cast<long>(
            std::max<std::int64_t>(1LL, std::min<std::int64_t>(remaining, kMaximumConnectTimeoutMs * 5LL)));
        auto response = perform_request(current_url, false, timeout, cancellation);
        if ((response.status == 405L || response.status == 501L) && response.curl_code == CURLE_OK) {
            const auto retry_now = Clock::now();
            if (retry_now >= deadline) {
                check.status = CitationNetworkStatus::network_error;
                check.explanation = "The request exceeded its 15-second total time limit.";
                check.final_url = sanitize_url_for_display(current_url);
                return check;
            }
            const auto retry_remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - retry_now).count();
            const auto retry_timeout = static_cast<long>(std::max<std::int64_t>(
                1LL, std::min<std::int64_t>(retry_remaining, kMaximumConnectTimeoutMs * 5LL)));
            response = perform_request(current_url, true, retry_timeout, cancellation);
        }
        check.http_status = static_cast<int>(response.status);
        check.final_url = sanitize_url_for_display(current_url);
        if (cancellation.stop_requested() || response.curl_code == CURLE_ABORTED_BY_CALLBACK) {
            check.status = CitationNetworkStatus::cancelled;
            check.explanation = "The network check was cancelled.";
            return check;
        }
        if (response.blocked_address && response.curl_code != CURLE_OK) {
            check.status = CitationNetworkStatus::blocked_address;
            check.explanation = "The resolved destination was nonpublic; the connection was blocked before a "
                                "request was sent.";
            return check;
        }
        if (response.curl_code != CURLE_OK &&
            !(response.body_limit_exceeded && response.status >= 200L && response.status < 300L)) {
            check.status = CitationNetworkStatus::network_error;
            check.explanation =
                response.header_limit_exceeded || response.body_limit_exceeded
                    ? "The response exceeded the 16 KiB header or 64 KiB body limit."
                    : "The request could not be completed within the time and connection limits.";
            return check;
        }
        if (response.status >= 300L && response.status < 400L && !response.location.empty()) {
            if (check.redirect_count >= kMaximumRedirects) {
                check.status = CitationNetworkStatus::redirect_limit;
                check.explanation = "The URL exceeded the five-redirect limit.";
                return check;
            }
            const auto next_url = resolve_redirect(current_url, response.location);
            if (!next_url.has_value()) {
                check.status = CitationNetworkStatus::invalid_target;
                check.explanation = "The server returned a malformed or unsupported redirect destination.";
                return check;
            }
            current_url = *next_url;
            ++check.redirect_count;
            continue;
        }
        if (response.status >= 200L && response.status < 300L) {
            check.status = CitationNetworkStatus::accessible;
            check.explanation = "The target returned a successful HTTP response.";
        } else {
            check.status = CitationNetworkStatus::http_error;
            check.explanation = response.status == 0L ? "The server did not return an HTTP status."
                                                      : "The target returned a non-successful HTTP status.";
        }
        return check;
    }
}

[[nodiscard]] OperationResult<std::string> doi_resolver_url(std::string_view doi) {
    if (!is_valid_doi(doi)) {
        return OperationError{OperationErrorCode::invalid_input, "A requested DOI has an invalid structure."};
    }
    constexpr std::string_view kResolverPrefix = "https://doi.org/";
    auto encoded = percent_encode_doi(doi, kMaximumUrlBytes - kResolverPrefix.size());
    if (!encoded.has_value()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The encoded DOI exceeds the 8 KiB request URL limit."};
    }
    return std::string(kResolverPrefix) + std::move(*encoded);
}

} // namespace

OperationResult<PublicHttpHopResponse>
perform_public_http_hop(std::string_view url, bool user_confirmed_network_access,
                        std::chrono::milliseconds timeout,
                        std::stop_token cancellation) {
    if (!user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "A public HTTP request requires explicit user confirmation."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The HTTP request was cancelled."};
    }
    if (timeout <= std::chrono::milliseconds::zero() || timeout > kMaximumRequestDuration) {
        return OperationError{OperationErrorCode::invalid_input,
                              "A one-hop HTTP timeout must be between 1 millisecond and 15 seconds."};
    }
    if (!initialize_http_client()) {
        return OperationError{OperationErrorCode::internal_error, "The HTTP client could not be initialized."};
    }
    const auto parsed_result = parse_network_url(url);
    if (const auto* error = std::get_if<OperationError>(&parsed_result)) {
        return *error;
    }
    const auto& parsed = std::get<ParsedUrl>(parsed_result);
    if (has_blocked_host_name(parsed)) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The HTTP destination is local, private, or outside the supported public-host format."};
    }
    const auto timeout_ms = static_cast<long>(timeout.count());
    auto response = perform_request(parsed.canonical_url, false, timeout_ms, cancellation);
    if ((response.status == 405L || response.status == 501L) && response.curl_code == CURLE_OK) {
        response = perform_request(parsed.canonical_url, true, timeout_ms, cancellation);
    }
    if (cancellation.stop_requested() || response.curl_code == CURLE_ABORTED_BY_CALLBACK) {
        return OperationError{OperationErrorCode::cancelled, "The HTTP request was cancelled."};
    }
    if (response.blocked_address) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The resolved HTTP destination was nonpublic and the connection was blocked."};
    }
    const bool status_received = response.status >= 100L && response.status <= 599L;
    const bool bounded_body_abort = response.body_limit_exceeded && status_received;
    if (response.header_limit_exceeded || (response.curl_code != CURLE_OK && !bounded_body_abort)) {
        return OperationError{OperationErrorCode::io_error,
                              response.header_limit_exceeded
                                  ? "The HTTP response exceeded the 16 KiB header limit."
                                  : "The public HTTP request could not be completed within its time and connection limits."};
    }
    std::optional<std::string> location;
    if (!response.location.empty()) {
        location = std::move(response.location);
    }
    return PublicHttpHopResponse{static_cast<int>(response.status), std::move(location)};
}

OperationResult<std::vector<CitationNetworkCheck>>
check_citation_network_targets(std::span<const std::string> dois, std::span<const std::string> urls,
                               const CitationNetworkOptions& options, std::stop_token cancellation) {
    const auto doi_count = options.resolve_dois ? dois.size() : 0U;
    const auto url_count = options.check_urls ? urls.size() : 0U;
    if (doi_count == 0U && url_count == 0U) {
        return std::vector<CitationNetworkCheck>{};
    }
    if (!options.user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Remote checks require explicit user confirmation after disclosure of the data "
                              "and destinations."};
    }
    if (doi_count > kCitationNetworkMaximumTargets ||
        url_count > kCitationNetworkMaximumTargets - std::min(doi_count, kCitationNetworkMaximumTargets)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Remote checks accept at most 20 DOI and URL targets per operation."};
    }
    std::size_t total_target_bytes = 0;
    const auto account_target = [&total_target_bytes](std::string_view target) {
        if (target.size() > kCitationNetworkMaximumTargetBytes ||
            target.size() > kCitationNetworkMaximumTotalTargetBytes - total_target_bytes) {
            return false;
        }
        total_target_bytes += target.size();
        return true;
    };
    for (std::size_t index = 0; options.resolve_dois && index < dois.size(); ++index) {
        if (!account_target(dois[index])) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Remote checks accept target strings up to 8 KiB each and a combined 64 KiB."};
        }
    }
    for (std::size_t index = 0; options.check_urls && index < urls.size(); ++index) {
        if (!account_target(urls[index])) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Remote checks accept target strings up to 8 KiB each and a combined 64 KiB."};
        }
    }
    const auto target_count = doi_count + url_count;
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The citation network checks were cancelled."};
    }

    if (!initialize_http_client()) {
        return OperationError{OperationErrorCode::internal_error,
                              "The HTTP client could not be initialized."};
    }

    std::vector<CitationNetworkCheck> checks;
    checks.reserve(target_count);
    for (std::size_t index = 0; options.resolve_dois && index < dois.size(); ++index) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The citation network checks were cancelled."};
        }
        const auto resolver_url = doi_resolver_url(dois[index]);
        if (const auto* error = std::get_if<OperationError>(&resolver_url)) {
            checks.push_back(CitationNetworkCheck{CitationNetworkTargetKind::doi,
                                                  CitationNetworkStatus::invalid_target,
                                                  dois[index],
                                                  {},
                                                  0,
                                                  0U,
                                                  error->message});
            continue;
        }
        auto check = check_one(CitationNetworkTargetKind::doi, dois[index],
                               std::get<std::string>(resolver_url), cancellation);
        if (check.status == CitationNetworkStatus::cancelled) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The citation network checks were cancelled."};
        }
        checks.push_back(std::move(check));
    }
    for (std::size_t index = 0; options.check_urls && index < urls.size(); ++index) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The citation network checks were cancelled."};
        }
        auto check = check_one(CitationNetworkTargetKind::url, urls[index], urls[index], cancellation);
        if (check.status == CitationNetworkStatus::cancelled) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The citation network checks were cancelled."};
        }
        checks.push_back(std::move(check));
    }
    return checks;
}

std::string_view to_string(CitationNetworkTargetKind kind) noexcept {
    switch (kind) {
    case CitationNetworkTargetKind::doi:
        return "doi";
    case CitationNetworkTargetKind::url:
        return "url";
    }
    return "unknown";
}

std::string_view to_string(CitationNetworkStatus status) noexcept {
    switch (status) {
    case CitationNetworkStatus::accessible:
        return "accessible";
    case CitationNetworkStatus::http_error:
        return "http_error";
    case CitationNetworkStatus::invalid_target:
        return "invalid_target";
    case CitationNetworkStatus::blocked_address:
        return "blocked_address";
    case CitationNetworkStatus::redirect_limit:
        return "redirect_limit";
    case CitationNetworkStatus::network_error:
        return "network_error";
    case CitationNetworkStatus::cancelled:
        return "cancelled";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
