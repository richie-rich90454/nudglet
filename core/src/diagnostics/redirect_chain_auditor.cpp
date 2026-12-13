// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/redirect_chain_auditor.h"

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
#include <set>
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
inline constexpr auto kRequestTimeout = std::chrono::milliseconds{5'000};
inline constexpr auto kConnectTimeout = std::chrono::milliseconds{2'000};

struct CurlUrlDeleter {
    void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};
using CurlUrl = std::unique_ptr<CURLU, CurlUrlDeleter>;

struct ParsedUrl {
    std::string value;
    std::string scheme;
    std::string host;
    std::string loop_key;
    bool blocked{};
};

struct HeaderContext {
    std::size_t bytes{};
    std::size_t location_count{};
    std::string location;
    bool limit_exceeded{};
    bool ambiguous_location{};
    bool callback_failed{};
};

struct BodyContext {
    std::size_t bytes{};
    bool limit_exceeded{};
};

struct SocketContext {
    bool blocked_address{};
};

struct HttpFetchResult {
    CURLcode curl_code{CURLE_FAILED_INIT};
    long status{};
    std::string location;
    bool header_limit_exceeded{};
    bool ambiguous_location{};
    bool callback_failed{};
    bool body_limit_exceeded{};
    bool blocked_address{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] char lower_ascii(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] std::string lowercase(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), lower_ascii);
    return result;
}

[[nodiscard]] std::string_view trim_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                              value.back() == '\n')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] std::optional<std::string> get_url_part(CURLU* url, CURLUPart part,
                                                       CURLUcode* error = nullptr,
                                                       unsigned int flags = 0U) {
    char* raw = nullptr;
    const auto code = curl_url_get(url, part, &raw, flags);
    if (error != nullptr) {
        *error = code;
    }
    if (code != CURLUE_OK) {
        return std::nullopt;
    }
    std::unique_ptr<char, decltype(&curl_free)> value(raw, curl_free);
    return std::string(value.get());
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
    // Reject special-purpose, private, documentation, benchmarking, multicast, and reserved space.
    constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 18> blocked_ranges{{
        {0x00000000U, 0xff000000U}, // This network.
        {0x0a000000U, 0xff000000U}, // Private use.
        {0x64400000U, 0xffc00000U}, // Shared address space.
        {0x7f000000U, 0xff000000U}, // Loopback.
        {0xa9fe0000U, 0xffff0000U}, // Link local.
        {0xac100000U, 0xfff00000U}, // Private use.
        {0xc0000000U, 0xffffff00U}, // IETF protocol assignments.
        {0xc0000200U, 0xffffff00U}, // Documentation.
        {0xc0586300U, 0xffffff00U}, // 6to4 relay anycast.
        {0xc0a80000U, 0xffff0000U}, // Private use.
        {0xc6120000U, 0xfffe0000U}, // Benchmarking.
        {0xc6336400U, 0xffffff00U}, // Documentation.
        {0xcb007100U, 0xffffff00U}, // Documentation.
        {0xc0586300U, 0xffffff00U}, // Deprecated transition range.
        {0xc0000000U, 0xffff0000U}, // IETF assignments and special use.
        {0xc0af3000U, 0xfffff000U}, // Deprecated relay anycast range.
        {0xe0000000U, 0xf0000000U}, // Multicast.
        {0xf0000000U, 0xf0000000U}, // Reserved and broadcast.
    }};
    if (std::any_of(blocked_ranges.begin(), blocked_ranges.end(),
                    [&](const auto& range) { return in_subnet(range.first, range.second); })) {
        return false;
    }
    return address < 0xffffffffU;
}

[[nodiscard]] bool is_public_ipv6(const unsigned char* address) noexcept {
    // Globally reachable unicast space is 2000::/3. This also excludes unspecified, loopback,
    // IPv4-mapped, link-local, unique-local, multicast, and translation prefixes.
    if ((address[0] & 0xe0U) != 0x20U) {
        return false;
    }
    // IETF special assignments, Teredo, documentation, 6to4, and the documentation prefix.
    if ((address[0] == 0x20U && address[1] == 0x01U &&
         (address[2] == 0x00U || (address[2] == 0x01U && address[3] <= 0xffU))) ||
        (address[0] == 0x20U && address[1] == 0x02U) ||
        (address[0] == 0x3fU && address[1] == 0xffU && (address[2] & 0xf0U) == 0U)) {
        return false;
    }
    return true;
}

[[nodiscard]] bool is_public_socket_address(const sockaddr* address) noexcept {
    if (address == nullptr) {
        return false;
    }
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

[[nodiscard]] curl_socket_t open_socket_callback(void* userdata, curlsocktype purpose,
                                                  struct curl_sockaddr* address) noexcept {
    auto& context = *static_cast<SocketContext*>(userdata);
    if (purpose != CURLSOCKTYPE_IPCXN || address == nullptr ||
        !is_public_socket_address(reinterpret_cast<const sockaddr*>(&address->addr))) {
        context.blocked_address = true;
        return CURL_SOCKET_BAD;
    }
    return ::socket(address->family, address->socktype, address->protocol);
}

[[nodiscard]] bool is_numeric_looking_host(std::string_view host) noexcept {
    bool saw_hex_marker = false;
    for (const char value : host) {
        const auto byte = static_cast<unsigned char>(value);
        if (value == '.' || (byte >= '0' && byte <= '9')) {
            continue;
        }
        if (value == 'x' || value == 'X') {
            saw_hex_marker = true;
            continue;
        }
        if ((byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F')) {
            saw_hex_marker = true;
            continue;
        }
        return false;
    }
    return saw_hex_marker || std::all_of(host.begin(), host.end(), [](char value) {
               return value == '.' || (value >= '0' && value <= '9');
           });
}

[[nodiscard]] bool is_blocked_hostname(std::string_view host) {
    static constexpr std::array<std::string_view, 10> blocked_suffixes{
        ".localhost", ".local", ".internal", ".home", ".lan", ".test", ".invalid", ".example",
        ".onion", ".arpa"};
    if (host == "localhost" || host == "local" || host == "internal" ||
        std::find(blocked_suffixes.begin(), blocked_suffixes.end(), host) != blocked_suffixes.end() ||
        is_numeric_looking_host(host)) {
        return true;
    }
    return std::any_of(blocked_suffixes.begin(), blocked_suffixes.end(), [host](std::string_view suffix) {
        return host.size() > suffix.size() && host.ends_with(suffix);
    });
}

[[nodiscard]] OperationResult<std::string> host_to_ascii(std::string_view host) {
    std::array<unsigned char, 16> address_bytes{};
    int family = AF_UNSPEC;
    if (parse_ip_address(host, address_bytes, family)) {
        if (host.size() >= 2U && host.front() == '[' && host.back() == ']') {
            host.remove_prefix(1U);
            host.remove_suffix(1U);
        }
        return lowercase(host);
    }
    if (host.empty() || host.size() > kRedirectChainAuditorMaximumUrlBytes ||
        host.size() > static_cast<std::size_t>(INT32_MAX)) {
        return invalid_input("A redirect URL has an invalid or oversized host.");
    }
    UErrorCode status = U_ZERO_ERROR;
    constexpr std::uint32_t flags = UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ |
                                    UIDNA_NONTRANSITIONAL_TO_ASCII;
    using UidnaHandle = std::unique_ptr<UIDNA, decltype(&uidna_close)>;
    UidnaHandle idna(uidna_openUTS46(flags, &status), uidna_close);
    if (U_FAILURE(status) || !idna) {
        return OperationError{OperationErrorCode::internal_error, "Internationalized host validation failed."};
    }
    std::vector<char> output(host.size() * 4U + 64U);
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    const auto output_length = uidna_nameToASCII_UTF8(
        idna.get(), host.data(), static_cast<std::int32_t>(host.size()), output.data(),
        static_cast<std::int32_t>(output.size()), &info, &status);
    if (U_FAILURE(status) || info.errors != 0U || output_length <= 0) {
        return invalid_input("A redirect URL has an invalid internationalized hostname.");
    }
    std::string ascii(output.data(), static_cast<std::size_t>(output_length));
    std::transform(ascii.begin(), ascii.end(), ascii.begin(), lower_ascii);
    if (!ascii.empty() && ascii.back() == '.') {
        ascii.pop_back();
    }
    return ascii;
}

[[nodiscard]] OperationResult<ParsedUrl> normalize_url(std::string_view input) {
    if (input.empty() || input.size() > kRedirectChainAuditorMaximumUrlBytes ||
        input.find('\0') != std::string_view::npos) {
        return invalid_input("A redirect URL is empty or exceeds the 8 KiB limit.");
    }
    for (const auto value : input) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte <= 0x20U || byte == 0x7fU) {
            return invalid_input("Redirect URLs cannot contain spaces or control characters.");
        }
    }

    CurlUrl parsed(curl_url());
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, std::string(input).c_str(), 0) != CURLUE_OK) {
        return invalid_input("A redirect URL could not be parsed.");
    }
    const auto scheme_value = get_url_part(parsed.get(), CURLUPART_SCHEME);
    const auto host_value = get_url_part(parsed.get(), CURLUPART_HOST);
    if (!scheme_value.has_value() || !host_value.has_value()) {
        return invalid_input("Redirect URLs must be absolute HTTP or HTTPS URLs with a host.");
    }
    const auto scheme = lowercase(*scheme_value);
    if (scheme != "http" && scheme != "https") {
        return invalid_input("Only HTTP and HTTPS redirect URLs are supported.");
    }
    CURLUcode username_code = CURLUE_OK;
    static_cast<void>(get_url_part(parsed.get(), CURLUPART_USER, &username_code));
    CURLUcode password_code = CURLUE_OK;
    static_cast<void>(get_url_part(parsed.get(), CURLUPART_PASSWORD, &password_code));
    if (username_code == CURLUE_OK || password_code == CURLUE_OK) {
        return invalid_input("Credential-bearing URLs are not sent to remote hosts.");
    }

    CURLUcode port_code = CURLUE_OK;
    const auto explicit_port = get_url_part(parsed.get(), CURLUPART_PORT, &port_code);
    if (port_code != CURLUE_OK && port_code != CURLUE_NO_PORT) {
        return invalid_input("A redirect URL has an invalid port.");
    }
    const auto standard_port = scheme == "https" ? std::string_view("443") : std::string_view("80");
    if (explicit_port.has_value() && *explicit_port != standard_port) {
        return invalid_input("Only standard HTTP (80) and HTTPS (443) ports are checked.");
    }

    auto ascii_result = host_to_ascii(*host_value);
    if (const auto* error = std::get_if<OperationError>(&ascii_result)) {
        return *error;
    }
    auto host = std::get<std::string>(std::move(ascii_result));
    if (host.empty()) {
        return invalid_input("A redirect URL has an empty hostname.");
    }
    std::array<unsigned char, 16> address_bytes{};
    int family = AF_UNSPEC;
    const bool is_ip = parse_ip_address(host, address_bytes, family);
    bool blocked = false;
    if (is_ip) {
        if (family == AF_INET) {
            std::uint32_t network_order_address = 0U;
            std::memcpy(&network_order_address, address_bytes.data(), sizeof(network_order_address));
            blocked = !is_public_ipv4(ntohl(network_order_address));
        } else {
            blocked = !is_public_ipv6(address_bytes.data());
        }
    } else {
        blocked = host.find('.') == std::string::npos || is_blocked_hostname(host);
    }

    if (curl_url_set(parsed.get(), CURLUPART_SCHEME, scheme.c_str(), 0) != CURLUE_OK) {
        return invalid_input("A redirect URL scheme could not be normalized.");
    }
    std::string host_for_url = host;
    if (family == AF_INET6 && is_ip) {
        host_for_url = "[" + host + "]";
    }
    if (curl_url_set(parsed.get(), CURLUPART_HOST, host_for_url.c_str(), 0) != CURLUE_OK) {
        return invalid_input("A redirect URL hostname could not be normalized.");
    }
    if (explicit_port.has_value() && *explicit_port == standard_port &&
        curl_url_set(parsed.get(), CURLUPART_PORT, nullptr, 0) != CURLUE_OK) {
        return invalid_input("A redirect URL port could not be normalized.");
    }
    // Fragments are client-side only. Removing them also makes loop detection reflect actual requests.
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_FRAGMENT, nullptr, 0));
    auto canonical = get_url_part(parsed.get(), CURLUPART_URL, nullptr, CURLU_NO_DEFAULT_PORT);
    if (!canonical.has_value() || canonical->size() > kRedirectChainAuditorMaximumUrlBytes) {
        return invalid_input("A normalized redirect URL exceeds the 8 KiB limit.");
    }
    const auto loop_key = *canonical;
    return ParsedUrl{std::move(*canonical), scheme, std::move(host), loop_key, blocked};
}

[[nodiscard]] OperationResult<ParsedUrl> resolve_location(std::string_view base,
                                                          std::string_view location) {
    if (location.empty() || location.size() > kRedirectChainAuditorMaximumUrlBytes) {
        return invalid_input("A redirect response has an empty or oversized Location value.");
    }
    for (const auto value : location) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte <= 0x20U || byte == 0x7fU) {
            return invalid_input("A redirect Location contains spaces or control characters.");
        }
    }
    CurlUrl parsed(curl_url());
    const std::string base_owned(base);
    const std::string location_owned(location);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, base_owned.c_str(), 0) != CURLUE_OK ||
        curl_url_set(parsed.get(), CURLUPART_URL, location_owned.c_str(), 0) != CURLUE_OK) {
        return invalid_input("A redirect Location could not be resolved against the current URL.");
    }
    auto absolute = get_url_part(parsed.get(), CURLUPART_URL);
    if (!absolute.has_value()) {
        return invalid_input("A redirect Location did not resolve to an absolute URL.");
    }
    return normalize_url(*absolute);
}

[[nodiscard]] std::size_t header_callback(char* buffer, std::size_t size, std::size_t count,
                                          void* userdata) noexcept {
    auto& context = *static_cast<HeaderContext*>(userdata);
    if (size != 0U && count > static_cast<std::size_t>(-1) / size) {
        context.limit_exceeded = true;
        return 0U;
    }
    const auto bytes = size * count;
    if (bytes > kRedirectChainAuditorMaximumHeaderBytes - context.bytes) {
        context.limit_exceeded = true;
        return 0U;
    }
    context.bytes += bytes;
    try {
        const std::string_view line(buffer, bytes);
        if (line.starts_with("HTTP/")) {
            context.location.clear();
            context.location_count = 0U;
            context.ambiguous_location = false;
        } else if (line.size() >= 9U && lower_ascii(line[0]) == 'l' && lower_ascii(line[1]) == 'o' &&
                   lower_ascii(line[2]) == 'c' && lower_ascii(line[3]) == 'a' &&
                   lower_ascii(line[4]) == 't' && lower_ascii(line[5]) == 'i' &&
                   lower_ascii(line[6]) == 'o' && lower_ascii(line[7]) == 'n' && line[8] == ':') {
            const auto location = trim_ows(line.substr(9U));
            if (location.size() > kRedirectChainAuditorMaximumUrlBytes) {
                context.limit_exceeded = true;
                return 0U;
            }
            ++context.location_count;
            if (context.location_count > 1U && context.location != location) {
                context.ambiguous_location = true;
            }
            context.location.assign(location);
        }
    } catch (...) {
        context.callback_failed = true;
        return 0U;
    }
    return bytes;
}

[[nodiscard]] std::size_t body_callback(char*, std::size_t size, std::size_t count,
                                        void* userdata) noexcept {
    auto& context = *static_cast<BodyContext*>(userdata);
    if (size != 0U && count > static_cast<std::size_t>(-1) / size) {
        context.limit_exceeded = true;
        return 0U;
    }
    const auto bytes = size * count;
    if (bytes > kRedirectChainAuditorMaximumBodyBytes - context.bytes) {
        context.limit_exceeded = true;
        return 0U;
    }
    context.bytes += bytes;
    return bytes;
}

[[nodiscard]] RedirectChainNetworkFailure classify_network_failure(CURLcode code,
                                                                     bool response_limited) noexcept;

[[nodiscard]] HttpFetchResult perform_safe_request(std::string_view url,
                                                    std::stop_token cancellation,
                                                    Clock::time_point deadline) {
    if (cancellation.stop_requested()) {
        return HttpFetchResult{CURLE_ABORTED_BY_CALLBACK};
    }
    const auto now = Clock::now();
    if (now >= deadline) {
        return HttpFetchResult{CURLE_OPERATION_TIMEDOUT};
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    const auto timeout = std::min(kRequestTimeout, remaining);
    const auto connect_timeout = std::min(kConnectTimeout, timeout);

    CURL* raw = curl_easy_init();
    if (raw == nullptr) {
        return HttpFetchResult{};
    }
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> easy(raw, curl_easy_cleanup);
    HeaderContext headers;
    BodyContext body;
    SocketContext socket_context;
    const std::string owned_url(url);
    auto set_option = [raw](CURLoption option, auto value) {
        return curl_easy_setopt(raw, option, value) == CURLE_OK;
    };
    const auto remaining_ms = static_cast<long>(std::max<std::int64_t>(1, timeout.count()));
    const auto connect_ms = static_cast<long>(std::max<std::int64_t>(1, connect_timeout.count()));
    const bool configured =
        set_option(CURLOPT_URL, owned_url.c_str()) && set_option(CURLOPT_NOSIGNAL, 1L) &&
        set_option(CURLOPT_FOLLOWLOCATION, 0L) && set_option(CURLOPT_MAXREDIRS, 0L) &&
        set_option(CURLOPT_PROTOCOLS_STR, "http,https") && set_option(CURLOPT_REDIR_PROTOCOLS_STR, "http,https") &&
        set_option(CURLOPT_PROXY, "") && set_option(CURLOPT_NOPROXY, "*") &&
        set_option(CURLOPT_NETRC, CURL_NETRC_IGNORED) && set_option(CURLOPT_HTTPAUTH, CURLAUTH_NONE) &&
        set_option(CURLOPT_UNRESTRICTED_AUTH, 0L) && set_option(CURLOPT_SSL_VERIFYPEER, 1L) &&
        set_option(CURLOPT_SSL_VERIFYHOST, 2L) &&
        set_option(CURLOPT_CONNECTTIMEOUT_MS, connect_ms) && set_option(CURLOPT_TIMEOUT_MS, remaining_ms) &&
        set_option(CURLOPT_USERAGENT, "Nudglet redirect-chain auditor") &&
        set_option(CURLOPT_HTTPGET, 1L) &&
        set_option(CURLOPT_RANGE, "0-0") && set_option(CURLOPT_HEADERFUNCTION, header_callback) &&
        set_option(CURLOPT_HEADERDATA, &headers) && set_option(CURLOPT_WRITEFUNCTION, body_callback) &&
        set_option(CURLOPT_WRITEDATA, &body) && set_option(CURLOPT_NOPROGRESS, 0L) &&
        set_option(CURLOPT_XFERINFOFUNCTION,
                   +[](void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                       const auto* state = static_cast<const std::pair<std::stop_token, Clock::time_point>*>(context);
                       return state->first.stop_requested() || Clock::now() >= state->second ? 1 : 0;
                   });
    if (!configured) {
        return HttpFetchResult{CURLE_FAILED_INIT};
    }
    const std::pair<std::stop_token, Clock::time_point> progress_context{cancellation, deadline};
    if (!set_option(CURLOPT_XFERINFODATA, &progress_context) ||
        !set_option(CURLOPT_OPENSOCKETFUNCTION, open_socket_callback) ||
        !set_option(CURLOPT_OPENSOCKETDATA, &socket_context)) {
        return HttpFetchResult{CURLE_FAILED_INIT};
    }

    const auto code = curl_easy_perform(raw);
    long status = 0L;
    static_cast<void>(curl_easy_getinfo(raw, CURLINFO_RESPONSE_CODE, &status));
    return HttpFetchResult{code,
                           status,
                           std::move(headers.location),
                           headers.limit_exceeded,
                           headers.ambiguous_location,
                           headers.callback_failed,
                           body.limit_exceeded,
                           socket_context.blocked_address};
}

[[nodiscard]] OperationResult<RedirectHopResponse> fetch_one_safe(std::string_view url,
                                                                   std::stop_token cancellation,
                                                                   Clock::time_point deadline) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
    }
    auto parsed = normalize_url(url);
    if (const auto* error = std::get_if<OperationError>(&parsed)) {
        return *error;
    }
    const auto& target = std::get<ParsedUrl>(parsed);
    if (target.blocked) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The redirect destination is not a public network address."};
    }
    static std::once_flag initialization;
    static CURLcode initialization_result = CURLE_FAILED_INIT;
    std::call_once(initialization, [] { initialization_result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    if (initialization_result != CURLE_OK) {
        return OperationError{OperationErrorCode::internal_error, "The HTTP client could not be initialized."};
    }

    const auto response = perform_safe_request(target.value, cancellation, deadline);
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
    }
    if (Clock::now() >= deadline) {
        return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::timeout};
    }
    if (response.blocked_address && response.curl_code != CURLE_OK) {
        return OperationError{OperationErrorCode::permission_denied,
                              "DNS resolution returned a non-public network address; the connection was blocked."};
    }
    if (response.header_limit_exceeded || response.body_limit_exceeded || response.callback_failed) {
        return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::response_limit};
    }
    if (response.curl_code != CURLE_OK) {
        return RedirectHopResponse{0, std::nullopt,
                                   classify_network_failure(response.curl_code, false)};
    }
    if (response.ambiguous_location) {
        return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::transport};
    }
    if (response.status < 100L || response.status > 599L) {
        return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::transport};
    }
    std::optional<std::string> location;
    if (!response.location.empty()) {
        location = response.location;
    }
    return RedirectHopResponse{static_cast<int>(response.status), std::move(location)};
}

[[nodiscard]] bool is_redirect_status(int status) noexcept {
    return status == 300 || status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

[[nodiscard]] RedirectChainNetworkFailure classify_network_failure(CURLcode code,
                                                                     bool response_limited) noexcept {
    if (response_limited) {
        return RedirectChainNetworkFailure::response_limit;
    }
    switch (code) {
    case CURLE_OPERATION_TIMEDOUT:
        return RedirectChainNetworkFailure::timeout;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_RESOLVE_PROXY:
        return RedirectChainNetworkFailure::dns_resolution;
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
        return RedirectChainNetworkFailure::tls;
    case CURLE_COULDNT_CONNECT:
    case CURLE_RECV_ERROR:
    case CURLE_SEND_ERROR:
    case CURLE_GOT_NOTHING:
        return RedirectChainNetworkFailure::connection;
    default:
        return RedirectChainNetworkFailure::transport;
    }
}

[[nodiscard]] OperationResult<std::vector<RedirectChainReport>>
audit_impl(std::span<const std::string> urls, const RedirectHopFetcher& fetcher,
          const RedirectChainOptions& options, std::stop_token cancellation) {
    if (!options.user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Redirect checks require explicit user confirmation before network access."};
    }
    if (!fetcher) {
        return invalid_input("A one-hop HTTP fetcher is required.");
    }
    if (options.maximum_targets == 0U || options.maximum_targets > kRedirectChainAuditorMaximumTargets ||
        options.maximum_redirects > kRedirectChainAuditorMaximumRedirects ||
        options.maximum_duration <= std::chrono::milliseconds::zero() ||
        options.maximum_duration > kRedirectChainAuditorMaximumDuration) {
        return invalid_input("Redirect audit limits exceed the documented safe bounds.");
    }
    if (urls.size() > options.maximum_targets || urls.size() > kRedirectChainAuditorMaximumTargets) {
        return invalid_input("A redirect audit accepts at most the configured 20 targets.");
    }
    std::size_t total_bytes = 0U;
    std::vector<ParsedUrl> normalized_urls;
    normalized_urls.reserve(urls.size());
    for (const auto& url : urls) {
        if (url.size() > kRedirectChainAuditorMaximumUrlBytes ||
            url.size() > kRedirectChainAuditorMaximumTotalTargetBytes - total_bytes) {
            return invalid_input("Redirect inputs are limited to 8 KiB per URL and 64 KiB in total.");
        }
        total_bytes += url.size();
        auto normalized = normalize_url(url);
        if (const auto* error = std::get_if<OperationError>(&normalized)) {
            return *error;
        }
        normalized_urls.push_back(std::get<ParsedUrl>(std::move(normalized)));
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
    }

    const auto deadline = Clock::now() + options.maximum_duration;
    std::vector<RedirectChainReport> reports;
    reports.reserve(normalized_urls.size());
    for (const auto& initial : normalized_urls) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
        }
        RedirectChainReport report;
        report.initial_url = initial.value;
        if (initial.blocked) {
            report.stop_reason = RedirectChainStopReason::blocked_address;
            report.rejected_destination = initial.value;
            report.explanation = "The initial URL targets a private, reserved, or local-only host.";
            reports.push_back(std::move(report));
            continue;
        }

        std::set<std::string> visited;
        visited.insert(initial.loop_key);
        auto current = initial;
        for (;;) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
            }
            if (Clock::now() >= deadline) {
                report.stop_reason = RedirectChainStopReason::network_error;
                report.network_failure = RedirectChainNetworkFailure::timeout;
                report.explanation = "The total redirect audit time limit was reached.";
                break;
            }
            const auto fetched = fetcher(current.value, cancellation);
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
            }
            if (const auto* error = std::get_if<OperationError>(&fetched)) {
                if (error->code == OperationErrorCode::cancelled) {
                    return OperationError{OperationErrorCode::cancelled, "The redirect audit was cancelled."};
                }
                report.stop_reason = error->code == OperationErrorCode::permission_denied
                                         ? RedirectChainStopReason::blocked_address
                                         : RedirectChainStopReason::network_error;
                if (report.stop_reason == RedirectChainStopReason::blocked_address) {
                    report.rejected_destination = current.value;
                    report.explanation = "The network connection was blocked because its address was not public.";
                } else {
                    report.network_failure = RedirectChainNetworkFailure::transport;
                    report.explanation = "The HTTP request could not be completed.";
                }
                break;
            }
            const auto& response = std::get<RedirectHopResponse>(fetched);
            if (response.network_failure != RedirectChainNetworkFailure::none) {
                report.stop_reason = RedirectChainStopReason::network_error;
                report.network_failure = response.network_failure;
                report.explanation = "The HTTP request failed before a usable response was received.";
                break;
            }
            if (response.status_code < 100 || response.status_code > 599) {
                report.stop_reason = RedirectChainStopReason::network_error;
                report.network_failure = RedirectChainNetworkFailure::transport;
                report.explanation = "The one-hop fetcher returned an invalid HTTP status code.";
                break;
            }
            RedirectChainHop hop;
            hop.url = current.value;
            hop.status_code = response.status_code;
            report.hops.push_back(std::move(hop));
            report.final_url = current.value;

            if (!is_redirect_status(response.status_code) || !response.location.has_value()) {
                report.stop_reason = RedirectChainStopReason::completed;
                break;
            }

            auto resolved_result = resolve_location(current.value, *response.location);
            if (const auto* error = std::get_if<OperationError>(&resolved_result)) {
                report.stop_reason = RedirectChainStopReason::invalid_redirect;
                report.explanation = "The response contained a Location value that could not be safely resolved.";
                break;
            }
            auto next = std::get<ParsedUrl>(std::move(resolved_result));
            auto& recorded_hop = report.hops.back();
            recorded_hop.redirect_to = next.value;
            recorded_hop.hostname_changed = current.host != next.host;
            recorded_hop.https_downgrade = current.scheme == "https" && next.scheme == "http";
            if (recorded_hop.hostname_changed) {
                ++report.hostname_change_count;
            }
            if (recorded_hop.https_downgrade) {
                ++report.https_downgrade_count;
            }

            if (next.blocked) {
                report.stop_reason = RedirectChainStopReason::blocked_address;
                report.rejected_destination = next.value;
                report.explanation = "A redirect targeted a private, reserved, or local-only host; it was not contacted.";
                break;
            }
            if (visited.contains(next.loop_key)) {
                report.stop_reason = RedirectChainStopReason::redirect_loop;
                report.explanation = "A redirect returned to a URL that was already requested in this chain.";
                break;
            }
            if (report.redirect_count >= options.maximum_redirects) {
                report.stop_reason = RedirectChainStopReason::redirect_limit;
                report.explanation = "The configured maximum number of followed redirects was reached.";
                break;
            }
            ++report.redirect_count;
            visited.insert(next.loop_key);
            current = std::move(next);
        }
        reports.push_back(std::move(report));
    }
    return reports;
}

} // namespace

OperationResult<std::vector<RedirectChainReport>>
audit_redirect_chains(std::span<const std::string> urls, const RedirectChainOptions& options,
                      std::stop_token cancellation) {
    if (!options.user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Redirect checks require explicit user confirmation before network access."};
    }
    const auto bounded_duration =
        std::clamp(options.maximum_duration, std::chrono::milliseconds::zero(),
                   kRedirectChainAuditorMaximumDuration);
    const auto deadline = Clock::now() + bounded_duration;
    const RedirectHopFetcher fetcher = [deadline](std::string_view url, std::stop_token token) {
        const auto result = fetch_one_safe(url, token, deadline);
        if (const auto* error = std::get_if<OperationError>(&result)) {
            return OperationResult<RedirectHopResponse>(*error);
        }
        return OperationResult<RedirectHopResponse>(std::get<RedirectHopResponse>(result));
    };
    return audit_impl(urls, fetcher, options, cancellation);
}

OperationResult<std::vector<RedirectChainReport>>
audit_redirect_chains_with_fetcher(std::span<const std::string> urls, const RedirectHopFetcher& fetcher,
                                   const RedirectChainOptions& options,
                                   std::stop_token cancellation) {
    return audit_impl(urls, fetcher, options, cancellation);
}

std::string_view to_string(RedirectChainStopReason reason) noexcept {
    switch (reason) {
    case RedirectChainStopReason::completed:
        return "completed";
    case RedirectChainStopReason::redirect_loop:
        return "redirect_loop";
    case RedirectChainStopReason::redirect_limit:
        return "redirect_limit";
    case RedirectChainStopReason::blocked_address:
        return "blocked_address";
    case RedirectChainStopReason::invalid_redirect:
        return "invalid_redirect";
    case RedirectChainStopReason::network_error:
        return "network_error";
    }
    return "unknown";
}

std::string_view to_string(RedirectChainNetworkFailure failure) noexcept {
    switch (failure) {
    case RedirectChainNetworkFailure::none:
        return "none";
    case RedirectChainNetworkFailure::dns_resolution:
        return "dns_resolution";
    case RedirectChainNetworkFailure::timeout:
        return "timeout";
    case RedirectChainNetworkFailure::tls:
        return "tls";
    case RedirectChainNetworkFailure::connection:
        return "connection";
    case RedirectChainNetworkFailure::response_limit:
        return "response_limit";
    case RedirectChainNetworkFailure::transport:
        return "transport";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
