// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/dns_tls_diagnoser.h"

#include <ares.h>
#include <curl/curl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <unicode/uidna.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

namespace nudglet::diagnostics {
namespace {

using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaximumDnsPacketBytes = 65'535U;
constexpr std::size_t kMaximumDnsNameExpansionSteps = 128U;
constexpr std::size_t kMaximumDnsLabelBytes = 63U;
constexpr std::size_t kMaximumDnsNameBytes = 253U;
constexpr std::size_t kMaximumTlsCertificateTextBytes = 4U << 10U;
constexpr long kMaximumTlsCertificateListBytes = 256L * 1'024L;
constexpr int kMaximumTlsChainDepth = static_cast<int>(kDnsTlsDiagnoserMaximumCertificateChain);
// DNS wire-format constants are used directly to parse responses. Defining the RFC values here
// avoids relying on platform-specific resolver headers for the legacy c-ares query API.
constexpr std::uint16_t kDnsClassInternet = 1U;
constexpr std::uint16_t kDnsTypeA = 1U;
constexpr std::uint16_t kDnsTypeCname = 5U;
constexpr std::uint16_t kDnsTypeMx = 15U;
constexpr std::uint16_t kDnsTypeTxt = 16U;
constexpr std::uint16_t kDnsTypeAaaa = 28U;
constexpr std::chrono::milliseconds kMaximumDnsQueryWait{2'500};
constexpr std::chrono::milliseconds kResolverPerServerWait{750};
constexpr std::chrono::milliseconds kMaximumTlsConnectWait{3'000};
constexpr std::chrono::milliseconds kMaximumResolverPollWait{100};

struct Cancelled final {};
struct ResourceLimit final {};

struct DnsAddress {
    int family{AF_UNSPEC};
    std::array<unsigned char, 16> bytes{};
    std::string text;
};

struct QueryCallbackState {
    bool completed{};
    bool allocation_failed{};
    int status{ARES_ECANCELLED};
    std::vector<unsigned char> packet;
};

struct ResolverSocket {
    ares_socket_t socket{ARES_SOCKET_BAD};
    bool readable{};
    bool writable{};
};

struct ResolverSocketState {
    std::vector<ResolverSocket> sockets;
    bool resource_limit{};
};

struct ParsedDnsAnswer {
    std::vector<DnsRecordAnswer> answers;
    bool truncated{};
};

using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using CurlSlistPtr = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
using CurlEasyPtr = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

struct TlsCapture {
    std::vector<X509Ptr> chain;
    bool callback_called{};
    bool callback_failed{};
    bool chain_truncated{};
    bool chain_trusted{};
    int verification_error{X509_V_OK};
    std::string tls_version;
    std::string cipher;
};

struct SocketContext {
    DnsAddress expected;
    bool blocked{};
};

[[nodiscard]] unsigned char lower_ascii(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] bool suffix_matches(std::string_view value, std::string_view suffix) noexcept {
    return value.size() >= suffix.size() && value.substr(value.size() - suffix.size()) == suffix;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError internal_error(std::string message) {
    return OperationError{OperationErrorCode::internal_error, std::move(message)};
}

[[nodiscard]] std::optional<std::string> canonical_public_hostname(std::string_view input) {
    if (input.empty() || input.size() > 1'024U) {
        return std::nullopt;
    }
    if (input.back() == '.') {
        input.remove_suffix(1U);
    }
    if (input.empty()) {
        return std::nullopt;
    }
    UErrorCode error = U_ZERO_ERROR;
    constexpr std::uint32_t flags = UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ |
                                    UIDNA_NONTRANSITIONAL_TO_ASCII;
    using UidnaPtr = std::unique_ptr<UIDNA, decltype(&uidna_close)>;
    UidnaPtr idna(uidna_openUTS46(flags, &error), uidna_close);
    if (U_FAILURE(error) || !idna) {
        throw ResourceLimit{};
    }
    std::vector<char> output(input.size() * 4U + 64U);
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    const int length = uidna_nameToASCII_UTF8(idna.get(), input.data(), static_cast<std::int32_t>(input.size()),
                                               output.data(), static_cast<std::int32_t>(output.size()), &info, &error);
    if (U_FAILURE(error) || info.errors != 0U || length <= 0 ||
        static_cast<std::size_t>(length) > kDnsTlsDiagnoserMaximumHostnameBytes) {
        return std::nullopt;
    }
    std::string hostname(output.data(), static_cast<std::size_t>(length));
    std::transform(hostname.begin(), hostname.end(), hostname.begin(), [](char character) {
        return static_cast<char>(lower_ascii(static_cast<unsigned char>(character)));
    });
    if (hostname.size() < 3U || hostname.find('.') == std::string::npos) {
        return std::nullopt;
    }
    std::array<unsigned char, 16> address_bytes{};
#ifdef _WIN32
    if (InetPtonA(AF_INET, hostname.c_str(), address_bytes.data()) == 1 ||
        InetPtonA(AF_INET6, hostname.c_str(), address_bytes.data()) == 1) {
#else
    if (inet_pton(AF_INET, hostname.c_str(), address_bytes.data()) == 1 ||
        inet_pton(AF_INET6, hostname.c_str(), address_bytes.data()) == 1) {
#endif
        return std::nullopt;
    }
    std::size_t label_begin = 0U;
    while (label_begin < hostname.size()) {
        const std::size_t label_end = hostname.find('.', label_begin);
        const std::size_t end = label_end == std::string::npos ? hostname.size() : label_end;
        const std::size_t length_of_label = end - label_begin;
        if (length_of_label == 0U || length_of_label > kMaximumDnsLabelBytes || hostname[label_begin] == '-' ||
            hostname[end - 1U] == '-') {
            return std::nullopt;
        }
        for (std::size_t index = label_begin; index < end; ++index) {
            const auto byte = static_cast<unsigned char>(hostname[index]);
            if (!((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-')) {
                return std::nullopt;
            }
        }
        label_begin = end + 1U;
    }
    for (const std::string_view suffix : {".localhost", ".local", ".internal", ".home", ".lan", ".test",
                                          ".invalid", ".example", ".onion", ".home.arpa", ".localdomain",
                                          ".intranet", ".private"}) {
        if (suffix_matches(hostname, suffix)) {
            return std::nullopt;
        }
    }
    if (hostname == "localhost" || hostname == "local" || hostname == "internal") {
        return std::nullopt;
    }
    return hostname;
}

[[nodiscard]] bool public_ipv4(std::uint32_t address) noexcept {
    const auto in_subnet = [address](std::uint32_t network, std::uint32_t mask) noexcept {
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

[[nodiscard]] bool public_ipv6(const unsigned char* address) noexcept {
    if (address[0] < 0x20U || address[0] > 0x3fU) {
        return false;
    }
    const auto second_word = (static_cast<unsigned int>(address[2]) << 8U) | address[3];
    return !((address[0] == 0x20U && address[1] == 0x01U && second_word <= 0x01ffU) ||
             (address[0] == 0x20U && address[1] == 0x01U && address[2] == 0x0dU && address[3] == 0xb8U) ||
             (address[0] == 0x20U && address[1] == 0x02U) ||
             (address[0] == 0x3fU && address[1] == 0xffU && (address[2] & 0xf0U) == 0U));
}

[[nodiscard]] bool is_public_address(const DnsAddress& address) noexcept {
    if (address.family == AF_INET) {
        const std::uint32_t value = (static_cast<std::uint32_t>(address.bytes[0]) << 24U) |
                                    (static_cast<std::uint32_t>(address.bytes[1]) << 16U) |
                                    (static_cast<std::uint32_t>(address.bytes[2]) << 8U) |
                                    static_cast<std::uint32_t>(address.bytes[3]);
        return public_ipv4(value);
    }
    return address.family == AF_INET6 && public_ipv6(address.bytes.data());
}

[[nodiscard]] std::optional<DnsAddress> parse_address(std::string_view value, int family) {
    DnsAddress result;
    result.family = family;
    const std::string owned(value);
#ifdef _WIN32
    const int parsed = InetPtonA(family, owned.c_str(), result.bytes.data());
#else
    const int parsed = inet_pton(family, owned.c_str(), result.bytes.data());
#endif
    if (parsed != 1) {
        return std::nullopt;
    }
    std::array<char, INET6_ADDRSTRLEN> rendered{};
#ifdef _WIN32
    if (InetNtopA(family, result.bytes.data(), rendered.data(), static_cast<DWORD>(rendered.size())) == nullptr) {
#else
    if (inet_ntop(family, result.bytes.data(), rendered.data(), static_cast<socklen_t>(rendered.size())) == nullptr) {
#endif
        return std::nullopt;
    }
    result.text = rendered.data();
    return result;
}

void query_callback(void* argument, int status, int, unsigned char* packet, int packet_length) noexcept {
    auto& state = *static_cast<QueryCallbackState*>(argument);
    state.status = status;
    if (packet != nullptr && packet_length >= 0 &&
        static_cast<std::size_t>(packet_length) <= kMaximumDnsPacketBytes) {
        try {
            state.packet.assign(packet, packet + packet_length);
        } catch (...) {
            state.allocation_failed = true;
        }
    }
    state.completed = true;
}

void resolver_socket_state_callback(void* argument, ares_socket_t socket, int readable, int writable) noexcept {
    auto& state = *static_cast<ResolverSocketState*>(argument);
    try {
        const auto found = std::find_if(state.sockets.begin(), state.sockets.end(), [socket](const ResolverSocket& item) {
            return item.socket == socket;
        });
        if (readable == 0 && writable == 0) {
            if (found != state.sockets.end()) {
                state.sockets.erase(found);
            }
            return;
        }
        if (found != state.sockets.end()) {
            found->readable = readable != 0;
            found->writable = writable != 0;
            return;
        }
        if (state.sockets.size() >= 32U) {
            state.resource_limit = true;
            return;
        }
        state.sockets.push_back(ResolverSocket{socket, readable != 0, writable != 0});
    } catch (...) {
        state.resource_limit = true;
    }
}

[[nodiscard]] bool wait_for_query(ares_channel channel, ResolverSocketState& socket_state,
                                  QueryCallbackState& state, Clock::time_point deadline,
                                  std::stop_token cancellation) {
    while (!state.completed) {
        if (socket_state.resource_limit) {
            ares_cancel(channel);
            throw ResourceLimit{};
        }
        if (cancellation.stop_requested()) {
            ares_cancel(channel);
            throw Cancelled{};
        }
        if (Clock::now() >= deadline) {
            ares_cancel(channel);
            return false;
        }
        std::vector<ResolverSocket> sockets = socket_state.sockets;
        const bool any_socket = !sockets.empty();
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - Clock::now());
        const auto wait = std::min(remaining,
                                   std::chrono::duration_cast<std::chrono::microseconds>(kMaximumResolverPollWait));
        if (wait <= std::chrono::microseconds::zero()) {
            ares_process_fd(channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);
            continue;
        }
        if (!any_socket) {
            std::this_thread::sleep_for(wait);
            ares_process_fd(channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);
            continue;
        }
        std::vector<bool> ready_to_read(sockets.size(), false);
        std::vector<bool> ready_to_write(sockets.size(), false);
#ifdef _WIN32
        fd_set reads;
        fd_set writes;
        FD_ZERO(&reads);
        FD_ZERO(&writes);
        for (const ResolverSocket& item : sockets) {
            if (item.readable) {
                FD_SET(item.socket, &reads);
            }
            if (item.writable) {
                FD_SET(item.socket, &writes);
            }
        }
        timeval timeout{};
        timeout.tv_sec = static_cast<long>(wait.count() / 1'000'000LL);
        timeout.tv_usec = static_cast<long>(wait.count() % 1'000'000LL);
        const int selected = select(0, &reads, &writes, nullptr, &timeout);
        if (selected > 0) {
            for (std::size_t index = 0; index < sockets.size(); ++index) {
                ready_to_read[index] = sockets[index].readable && FD_ISSET(sockets[index].socket, &reads);
                ready_to_write[index] = sockets[index].writable && FD_ISSET(sockets[index].socket, &writes);
            }
        }
#else
        std::vector<pollfd> poll_items;
        poll_items.reserve(sockets.size());
        for (const ResolverSocket& item : sockets) {
            short events = 0;
            if (item.readable) {
                events = static_cast<short>(events | POLLIN);
            }
            if (item.writable) {
                events = static_cast<short>(events | POLLOUT);
            }
            poll_items.push_back(pollfd{item.socket, events, 0});
        }
        const int timeout_ms = static_cast<int>(std::max<std::int64_t>(1, wait.count() / 1'000LL));
        const int selected = poll(poll_items.data(), static_cast<nfds_t>(poll_items.size()), timeout_ms);
        if (selected > 0) {
            for (std::size_t index = 0; index < poll_items.size(); ++index) {
                const short events = poll_items[index].revents;
                ready_to_read[index] = (events & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0;
                ready_to_write[index] = (events & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)) != 0;
            }
        }
#endif
        if (selected <= 0) {
            ares_process_fd(channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);
            continue;
        }
        for (std::size_t index = 0; index < sockets.size(); ++index) {
            const ares_socket_t socket = sockets[index].socket;
            const bool read_ready = ready_to_read[index] && sockets[index].readable;
            const bool write_ready = ready_to_write[index] && sockets[index].writable;
            if (read_ready || write_ready) {
                ares_process_fd(channel, read_ready ? socket : ARES_SOCKET_BAD,
                                write_ready ? socket : ARES_SOCKET_BAD);
            }
        }
    }
    return true;
}

[[nodiscard]] bool expand_dns_name(std::span<const unsigned char> packet, std::size_t& offset,
                                   std::string& output) {
    std::size_t cursor = offset;
    std::size_t original_next = offset;
    bool jumped = false;
    std::size_t steps = 0U;
    output.clear();
    while (++steps <= kMaximumDnsNameExpansionSteps) {
        if (cursor >= packet.size()) {
            return false;
        }
        const unsigned char length = packet[cursor];
        if ((length & 0xc0U) == 0xc0U) {
            if (cursor + 1U >= packet.size()) {
                return false;
            }
            const std::size_t target = (static_cast<std::size_t>(length & 0x3fU) << 8U) | packet[cursor + 1U];
            if (target >= packet.size()) {
                return false;
            }
            if (!jumped) {
                original_next = cursor + 2U;
                jumped = true;
            }
            cursor = target;
            continue;
        }
        if ((length & 0xc0U) != 0U || length > kMaximumDnsLabelBytes) {
            return false;
        }
        ++cursor;
        if (length == 0U) {
            offset = jumped ? original_next : cursor;
            return output.size() <= kMaximumDnsNameBytes;
        }
        if (cursor + length > packet.size() || output.size() + length + (output.empty() ? 0U : 1U) >
                                                       kMaximumDnsNameBytes) {
            return false;
        }
        if (!output.empty()) {
            output.push_back('.');
        }
        for (std::size_t index = 0; index < length; ++index) {
            const unsigned char byte = packet[cursor + index];
            if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                (byte >= '0' && byte <= '9') || byte == '-') {
                output.push_back(static_cast<char>(lower_ascii(byte)));
            } else {
                constexpr char digits[] = "0123456789abcdef";
                output.push_back('\\');
                output.push_back(digits[byte >> 4U]);
                output.push_back(digits[byte & 0x0fU]);
            }
        }
        cursor += length;
    }
    return false;
}

[[nodiscard]] std::uint16_t read_u16(std::span<const unsigned char> packet, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(packet[offset]) << 8U) | packet[offset + 1U]);
}

[[nodiscard]] std::uint32_t read_u32(std::span<const unsigned char> packet, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(packet[offset]) << 24U) |
           (static_cast<std::uint32_t>(packet[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(packet[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(packet[offset + 3U]);
}

[[nodiscard]] std::string printable_txt(std::span<const unsigned char> bytes) {
    constexpr char hex[] = "0123456789abcdef";
    std::string output;
    output.reserve(std::min(bytes.size(), kDnsTlsDiagnoserMaximumTxtBytes));
    for (const unsigned char byte : bytes) {
        if (output.size() >= kDnsTlsDiagnoserMaximumTxtBytes) {
            break;
        }
        if (byte >= 0x20U && byte <= 0x7eU && byte != '\\') {
            output.push_back(static_cast<char>(byte));
        } else if (byte == '\\') {
            output += "\\\\";
        } else {
            if (output.size() + 4U > kDnsTlsDiagnoserMaximumTxtBytes) {
                break;
            }
            output += "\\x";
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        }
    }
    return output;
}

[[nodiscard]] std::optional<DnsRecordAnswer> parse_resource_record(std::span<const unsigned char> packet,
                                                                    std::uint16_t wanted_type,
                                                                    std::size_t& offset,
                                                                    bool& malformed) {
    std::string owner;
    if (!expand_dns_name(packet, offset, owner) || offset + 10U > packet.size()) {
        malformed = true;
        return std::nullopt;
    }
    const std::uint16_t type = read_u16(packet, offset);
    const std::uint16_t record_class = read_u16(packet, offset + 2U);
    const std::uint32_t ttl = read_u32(packet, offset + 4U);
    const std::uint16_t data_length = read_u16(packet, offset + 8U);
    offset += 10U;
    if (offset + data_length > packet.size()) {
        malformed = true;
        return std::nullopt;
    }
    const std::size_t data_begin = offset;
    const std::size_t data_end = data_begin + data_length;
    offset = data_end;
    if (type != wanted_type || record_class != kDnsClassInternet) {
        return std::nullopt;
    }
    DnsRecordAnswer answer;
    answer.ttl_seconds = ttl;
    if (type == kDnsTypeA && data_length == 4U) {
        std::array<char, INET_ADDRSTRLEN> text{};
#ifdef _WIN32
        if (InetNtopA(AF_INET, const_cast<unsigned char*>(packet.data() + data_begin), text.data(),
                      static_cast<DWORD>(text.size())) == nullptr) {
#else
        if (inet_ntop(AF_INET, packet.data() + data_begin, text.data(), static_cast<socklen_t>(text.size())) == nullptr) {
#endif
            malformed = true;
            return std::nullopt;
        }
        answer.value = text.data();
    } else if (type == kDnsTypeAaaa && data_length == 16U) {
        std::array<char, INET6_ADDRSTRLEN> text{};
#ifdef _WIN32
        if (InetNtopA(AF_INET6, const_cast<unsigned char*>(packet.data() + data_begin), text.data(),
                      static_cast<DWORD>(text.size())) == nullptr) {
#else
        if (inet_ntop(AF_INET6, packet.data() + data_begin, text.data(), static_cast<socklen_t>(text.size())) == nullptr) {
#endif
            malformed = true;
            return std::nullopt;
        }
        answer.value = text.data();
    } else if (type == kDnsTypeCname) {
        std::size_t name_offset = data_begin;
        if (!expand_dns_name(packet, name_offset, answer.value) || name_offset > data_end) {
            malformed = true;
            return std::nullopt;
        }
    } else if (type == kDnsTypeMx && data_length >= 3U) {
        answer.priority = read_u16(packet, data_begin);
        std::size_t name_offset = data_begin + 2U;
        if (!expand_dns_name(packet, name_offset, answer.value) || name_offset > data_end) {
            malformed = true;
            return std::nullopt;
        }
    } else if (type == kDnsTypeTxt) {
        std::vector<unsigned char> text_bytes;
        text_bytes.reserve(std::min<std::size_t>(data_length, kDnsTlsDiagnoserMaximumTxtBytes));
        std::size_t cursor = data_begin;
        while (cursor < data_end) {
            const std::size_t segment_size = packet[cursor++];
            if (cursor + segment_size > data_end) {
                malformed = true;
                return std::nullopt;
            }
            const std::size_t copy_size = std::min(segment_size, kDnsTlsDiagnoserMaximumTxtBytes - text_bytes.size());
            text_bytes.insert(text_bytes.end(), packet.begin() + static_cast<std::ptrdiff_t>(cursor),
                              packet.begin() + static_cast<std::ptrdiff_t>(cursor + copy_size));
            cursor += segment_size;
        }
        answer.value = printable_txt(text_bytes);
    } else {
        if (type == wanted_type) {
            malformed = true;
        }
        return std::nullopt;
    }
    return answer;
}

[[nodiscard]] ParsedDnsAnswer parse_dns_packet(std::span<const unsigned char> packet, std::uint16_t wanted_type,
                                               std::string_view expected_name) {
    if (packet.size() < 12U || packet.size() > kMaximumDnsPacketBytes) {
        throw ResourceLimit{};
    }
    const std::uint16_t flags = read_u16(packet, 2U);
    if ((flags & 0x8000U) == 0U) {
        throw ResourceLimit{};
    }
    const std::uint16_t question_count = read_u16(packet, 4U);
    const std::uint16_t answer_count = read_u16(packet, 6U);
    if (question_count != 1U) {
        throw ResourceLimit{};
    }
    std::size_t offset = 12U;
    for (std::uint16_t index = 0; index < question_count; ++index) {
        std::string question;
        if (!expand_dns_name(packet, offset, question) || offset + 4U > packet.size()) {
            throw ResourceLimit{};
        }
        std::string_view expected = expected_name;
        if (!expected.empty() && expected.back() == '.') {
            expected.remove_suffix(1U);
        }
        if (question != expected || read_u16(packet, offset) != wanted_type ||
            read_u16(packet, offset + 2U) != kDnsClassInternet) {
            throw ResourceLimit{};
        }
        offset += 4U;
    }
    ParsedDnsAnswer parsed;
    bool malformed = false;
    for (std::uint16_t index = 0; index < answer_count; ++index) {
        auto record = parse_resource_record(packet, wanted_type, offset, malformed);
        if (malformed) {
            throw ResourceLimit{};
        }
        if (record.has_value()) {
            if (parsed.answers.size() < kDnsTlsDiagnoserMaximumRecordsPerQuery) {
                parsed.answers.push_back(std::move(*record));
            } else {
                parsed.truncated = true;
            }
        }
    }
    return parsed;
}

[[nodiscard]] DnsQueryStatus map_ares_status(int status) noexcept {
    switch (status) {
    case ARES_SUCCESS:
        return DnsQueryStatus::success;
    case ARES_ENODATA:
        return DnsQueryStatus::no_records;
    case ARES_ENOTFOUND:
        return DnsQueryStatus::name_not_found;
    case ARES_ETIMEOUT:
        return DnsQueryStatus::timed_out;
    case ARES_EREFUSED:
        return DnsQueryStatus::refused;
    case ARES_ESERVFAIL:
        return DnsQueryStatus::server_failure;
    case ARES_ENOSERVER:
        return DnsQueryStatus::resolver_unavailable;
    case ARES_EBADRESP:
    case ARES_EFORMERR:
        return DnsQueryStatus::malformed_response;
    default:
        return DnsQueryStatus::network_failure;
    }
}

[[nodiscard]] DnsQueryStatus map_dns_rcode(std::uint16_t rcode) noexcept {
    switch (rcode) {
    case 0U:
        return DnsQueryStatus::success;
    case 1U:
        return DnsQueryStatus::malformed_response;
    case 2U:
        return DnsQueryStatus::server_failure;
    case 3U:
        return DnsQueryStatus::name_not_found;
    case 5U:
        return DnsQueryStatus::refused;
    default:
        return DnsQueryStatus::network_failure;
    }
}

[[nodiscard]] std::string query_explanation(DnsQueryStatus status) {
    switch (status) {
    case DnsQueryStatus::success:
        return "The DNS query completed.";
    case DnsQueryStatus::no_records:
        return "The hostname exists but has no records of this type.";
    case DnsQueryStatus::name_not_found:
        return "The DNS resolver reports that the hostname does not exist.";
    case DnsQueryStatus::timed_out:
        return "The DNS resolver did not respond before the query deadline.";
    case DnsQueryStatus::refused:
        return "The DNS resolver refused the query.";
    case DnsQueryStatus::server_failure:
        return "The DNS resolver reported a server failure.";
    case DnsQueryStatus::resolver_unavailable:
        return "No system-configured DNS resolver is available.";
    case DnsQueryStatus::malformed_response:
        return "The DNS resolver returned a malformed response.";
    case DnsQueryStatus::network_failure:
        return "The DNS query could not be completed because of a network or resolver error.";
    case DnsQueryStatus::not_attempted_deadline:
        return "The overall operation deadline elapsed before this query could be started.";
    }
    return "The DNS query did not complete.";
}

[[nodiscard]] DnsQueryReport query_dns(ares_channel channel, ResolverSocketState& socket_state,
                                       std::string_view absolute_hostname,
                                       DnsRecordType record_type, int dns_type, Clock::time_point operation_deadline,
                                       std::stop_token cancellation) {
    DnsQueryReport report;
    report.type = record_type;
    QueryCallbackState callback;
    const std::string query_name(absolute_hostname);
    ares_query(channel, query_name.c_str(), kDnsClassInternet, dns_type, query_callback, &callback);
    const Clock::time_point deadline = std::min(operation_deadline, Clock::now() + kMaximumDnsQueryWait);
    if (!wait_for_query(channel, socket_state, callback, deadline, cancellation)) {
        report.status = DnsQueryStatus::timed_out;
        report.explanation = query_explanation(report.status);
        return report;
    }
    if (callback.allocation_failed) {
        throw ResourceLimit{};
    }
    report.status = map_ares_status(callback.status);
    if (callback.packet.empty() && callback.status == ARES_SUCCESS) {
        report.status = DnsQueryStatus::no_records;
    } else if (!callback.packet.empty()) {
        try {
            ParsedDnsAnswer parsed = parse_dns_packet(callback.packet, static_cast<std::uint16_t>(dns_type),
                                                      absolute_hostname);
            const std::uint16_t rcode = read_u16(callback.packet, 2U) & 0x000fU;
            if (rcode != 0U) {
                report.status = map_dns_rcode(rcode);
            } else if (callback.status != ARES_SUCCESS && callback.status != ARES_ENODATA) {
                report.status = map_ares_status(callback.status);
            } else {
                report.answers = std::move(parsed.answers);
                report.answers_truncated = parsed.truncated;
                report.status = report.answers.empty() ? DnsQueryStatus::no_records : DnsQueryStatus::success;
            }
        } catch (const ResourceLimit&) {
            report.status = DnsQueryStatus::malformed_response;
        }
    }
    report.explanation = query_explanation(report.status);
    return report;
}

[[nodiscard]] bool initialize_cares() {
    static std::once_flag initialization;
    static int result = ARES_EDESTRUCTION;
    std::call_once(initialization, [] { result = ares_library_init(ARES_LIB_INIT_ALL); });
    return result == ARES_SUCCESS;
}

[[nodiscard]] bool initialize_curl() {
    static std::once_flag initialization;
    static CURLcode result = CURLE_FAILED_INIT;
    std::call_once(initialization, [] { result = curl_global_init(CURL_GLOBAL_DEFAULT); });
    return result == CURLE_OK;
}

[[nodiscard]] std::string bio_text(BIO* bio, std::size_t maximum) {
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    if (length <= 0 || data == nullptr) {
        return {};
    }
    const std::size_t bounded = std::min(static_cast<std::size_t>(length), maximum);
    return std::string(data, bounded);
}

[[nodiscard]] std::string x509_name(const X509_NAME* name) {
    if (name == nullptr) {
        return {};
    }
    BIO* raw_bio = BIO_new(BIO_s_mem());
    if (raw_bio == nullptr) {
        return {};
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(raw_bio, BIO_free);
    if (X509_NAME_print_ex(raw_bio, name, 0, XN_FLAG_RFC2253) < 0) {
        return {};
    }
    return bio_text(raw_bio, kMaximumTlsCertificateTextBytes);
}

[[nodiscard]] std::string x509_time(const ASN1_TIME* time) {
    if (time == nullptr) {
        return {};
    }
    BIO* raw_bio = BIO_new(BIO_s_mem());
    if (raw_bio == nullptr) {
        return {};
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(raw_bio, BIO_free);
    if (ASN1_TIME_print(raw_bio, time) != 1) {
        return {};
    }
    return bio_text(raw_bio, 128U);
}

[[nodiscard]] std::string x509_fingerprint(X509* certificate) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int length = 0U;
    if (X509_digest(certificate, EVP_sha256(), digest.data(), &length) != 1 || length == 0U) {
        return {};
    }
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(static_cast<std::size_t>(length) * 3U - 1U);
    for (unsigned int index = 0; index < length; ++index) {
        if (index != 0U) {
            result.push_back(':');
        }
        result.push_back(hex[digest[index] >> 4U]);
        result.push_back(hex[digest[index] & 0x0fU]);
    }
    return result;
}

[[nodiscard]] std::vector<std::string> x509_subject_alt_names(X509* certificate, bool& truncated) {
    std::vector<std::string> result;
    GENERAL_NAMES* raw_names = static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(certificate, NID_subject_alt_name,
                                                                            nullptr, nullptr));
    if (raw_names == nullptr) {
        return result;
    }
    const std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)> names(raw_names, GENERAL_NAMES_free);
    const int count = sk_GENERAL_NAME_num(raw_names);
    for (int index = 0; index < count; ++index) {
        const GENERAL_NAME* name = sk_GENERAL_NAME_value(raw_names, index);
        if (name == nullptr) {
            continue;
        }
        std::string rendered;
        if (name->type == GEN_DNS) {
            const ASN1_STRING* string = name->d.dNSName;
            const int length = ASN1_STRING_length(string);
            const unsigned char* value = ASN1_STRING_get0_data(string);
            if (length <= 0 || static_cast<std::size_t>(length) > kDnsTlsDiagnoserMaximumHostnameBytes ||
                value == nullptr || std::memchr(value, '\0', static_cast<std::size_t>(length)) != nullptr) {
                continue;
            }
            bool safe_name = true;
            for (int byte_index = 0; byte_index < length; ++byte_index) {
                const unsigned char byte = value[byte_index];
                if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                      (byte >= '0' && byte <= '9') || byte == '*' || byte == '.' || byte == '-')) {
                    safe_name = false;
                    break;
                }
            }
            if (!safe_name) {
                continue;
            }
            rendered = "DNS:";
            rendered.append(reinterpret_cast<const char*>(value), static_cast<std::size_t>(length));
        } else if (name->type == GEN_IPADD) {
            const ASN1_STRING* string = name->d.iPAddress;
            const int length = ASN1_STRING_length(string);
            const unsigned char* value = ASN1_STRING_get0_data(string);
            if ((length != 4 && length != 16) || value == nullptr) {
                continue;
            }
            std::array<char, INET6_ADDRSTRLEN> text{};
#ifdef _WIN32
            const int family = length == 4 ? AF_INET : AF_INET6;
            if (InetNtopA(family, const_cast<unsigned char*>(value), text.data(),
                          static_cast<DWORD>(text.size())) == nullptr) {
#else
            const int family = length == 4 ? AF_INET : AF_INET6;
            if (inet_ntop(family, value, text.data(), static_cast<socklen_t>(text.size())) == nullptr) {
#endif
                continue;
            }
            rendered = "IP:";
            rendered += text.data();
        } else {
            continue;
        }
        if (result.size() >= kDnsTlsDiagnoserMaximumSubjectAltNames) {
            truncated = true;
            break;
        }
        result.push_back(std::move(rendered));
    }
    return result;
}

[[nodiscard]] DnsTlsCertificate summarize_certificate(X509* certificate) {
    DnsTlsCertificate summary;
    summary.subject = x509_name(X509_get_subject_name(certificate));
    summary.issuer = x509_name(X509_get_issuer_name(certificate));
    summary.not_before_utc = x509_time(X509_get0_notBefore(certificate));
    summary.not_after_utc = x509_time(X509_get0_notAfter(certificate));
    summary.sha256_fingerprint = x509_fingerprint(certificate);
    summary.expired = X509_cmp_current_time(X509_get0_notAfter(certificate)) < 0;
    summary.subject_alternative_names = x509_subject_alt_names(certificate, summary.subject_alternative_names_truncated);
    return summary;
}

void capture_chain(TlsCapture& capture, X509_STORE_CTX* store) noexcept {
    capture.callback_called = true;
    try {
        capture.chain.clear();
        const STACK_OF(X509)* verified_chain = X509_STORE_CTX_get0_chain(store);
        const STACK_OF(X509)* peer_chain = X509_STORE_CTX_get0_untrusted(store);
        const bool has_verified_chain = verified_chain != nullptr && sk_X509_num(verified_chain) > 0;
        X509* leaf = X509_STORE_CTX_get0_cert(store);
        auto append_certificate = [&capture](X509* certificate) {
            if (certificate == nullptr) {
                return;
            }
            if (capture.chain.size() >= kDnsTlsDiagnoserMaximumCertificateChain) {
                capture.chain_truncated = true;
                return;
            }
            X509* copy = X509_dup(certificate);
            if (copy == nullptr) {
                capture.callback_failed = true;
                return;
            }
            capture.chain.emplace_back(copy, X509_free);
        };
        if (has_verified_chain) {
            const int count = sk_X509_num(verified_chain);
            for (int index = 0; index < count; ++index) {
                append_certificate(sk_X509_value(verified_chain, index));
            }
        } else {
            append_certificate(leaf);
            if (peer_chain != nullptr) {
                const int count = sk_X509_num(peer_chain);
                for (int index = 0; index < count; ++index) {
                    X509* certificate = sk_X509_value(peer_chain, index);
                    if (leaf == nullptr || X509_cmp(certificate, leaf) != 0) {
                        append_certificate(certificate);
                    }
                }
            }
        }
        SSL* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
        if (ssl != nullptr) {
            const char* version = SSL_get_version(ssl);
            const char* cipher = SSL_get_cipher_name(ssl);
            if (version != nullptr) {
                capture.tls_version = version;
            }
            if (cipher != nullptr) {
                capture.cipher = cipher;
            }
        }
    } catch (...) {
        capture.callback_failed = true;
    }
}

int inspect_certificate_callback(X509_STORE_CTX* store, void* argument) noexcept {
    auto* capture = static_cast<TlsCapture*>(argument);
    if (capture == nullptr) {
        return 0;
    }
    const int verified = X509_verify_cert(store);
    capture->chain_trusted = verified == 1;
    capture->verification_error = X509_STORE_CTX_get_error(store);
    capture_chain(*capture, store);
    // The connection is CURLOPT_CONNECT_ONLY and no application bytes are sent. Continue the
    // handshake after recording verification so expired/untrusted chains remain inspectable.
    ERR_clear_error();
    return 1;
}

CURLcode ssl_context_callback(CURL*, void* ssl_context, void* user_data) noexcept {
    auto* context = static_cast<SSL_CTX*>(ssl_context);
    auto* capture = static_cast<TlsCapture*>(user_data);
    if (context == nullptr || capture == nullptr) {
        return CURLE_SSL_CONNECT_ERROR;
    }
    SSL_CTX_set_max_cert_list(context, kMaximumTlsCertificateListBytes);
    X509_VERIFY_PARAM* verify_parameters = SSL_CTX_get0_param(context);
    if (verify_parameters == nullptr) {
        return CURLE_SSL_CONNECT_ERROR;
    }
    X509_VERIFY_PARAM_set_depth(verify_parameters, kMaximumTlsChainDepth);
    SSL_CTX_set_cert_verify_callback(context, inspect_certificate_callback, capture);
    return CURLE_OK;
}

[[nodiscard]] bool socket_address_matches(const sockaddr* address, const DnsAddress& expected) noexcept {
    if (address == nullptr) {
        return false;
    }
    if (address->sa_family == AF_INET && expected.family == AF_INET) {
        const auto* ipv4 = reinterpret_cast<const sockaddr_in*>(address);
        return public_ipv4(ntohl(ipv4->sin_addr.s_addr)) &&
               std::memcmp(&ipv4->sin_addr, expected.bytes.data(), 4U) == 0;
    }
    if (address->sa_family == AF_INET6 && expected.family == AF_INET6) {
        const auto* ipv6 = reinterpret_cast<const sockaddr_in6*>(address);
        return public_ipv6(ipv6->sin6_addr.s6_addr) &&
               std::memcmp(ipv6->sin6_addr.s6_addr, expected.bytes.data(), 16U) == 0;
    }
    return false;
}

curl_socket_t open_socket_callback(void* userdata, curlsocktype purpose, struct curl_sockaddr* address) noexcept {
    auto& context = *static_cast<SocketContext*>(userdata);
    if (purpose != CURLSOCKTYPE_IPCXN || address == nullptr ||
        !socket_address_matches(reinterpret_cast<const sockaddr*>(&address->addr), context.expected)) {
        context.blocked = true;
        return CURL_SOCKET_BAD;
    }
    return ::socket(address->family, address->socktype, address->protocol);
}

[[nodiscard]] DnsTlsConnectionReport connect_tls(std::string_view hostname, const DnsAddress& address,
                                                  std::chrono::milliseconds timeout,
                                                  std::stop_token cancellation) {
    DnsTlsConnectionReport report;
    SocketContext socket_context{address, false};
    TlsCapture capture;
    CURL* raw_easy = curl_easy_init();
    if (raw_easy == nullptr) {
        report.status = DnsTlsConnectionStatus::tls_failure;
        report.explanation = "The TLS client could not be initialized.";
        return report;
    }
    const CurlEasyPtr easy(raw_easy, curl_easy_cleanup);
    std::string resolve_entry(hostname);
    resolve_entry += ":443:";
    resolve_entry += address.family == AF_INET6 ? "[" + address.text + "]" : address.text;
    curl_slist* raw_resolve = curl_slist_append(nullptr, resolve_entry.c_str());
    if (raw_resolve == nullptr) {
        report.status = DnsTlsConnectionStatus::tls_failure;
        report.explanation = "The TLS connection could not be prepared within memory limits.";
        return report;
    }
    const CurlSlistPtr resolve(raw_resolve, curl_slist_free_all);
    const std::string url = "https://" + std::string(hostname) + "/";
    auto set_option = [raw_easy](CURLoption option, auto value) {
        return curl_easy_setopt(raw_easy, option, value) == CURLE_OK;
    };
    const long timeout_ms = static_cast<long>(std::clamp<std::int64_t>(timeout.count(), 1, 30'000));
    const bool configured =
        set_option(CURLOPT_URL, url.c_str()) && set_option(CURLOPT_NOSIGNAL, 1L) &&
        set_option(CURLOPT_FOLLOWLOCATION, 0L) && set_option(CURLOPT_PROTOCOLS_STR, "https") &&
        set_option(CURLOPT_PROXY, "") && set_option(CURLOPT_NOPROXY, "*") &&
        set_option(CURLOPT_NETRC, CURL_NETRC_IGNORED) && set_option(CURLOPT_HTTPAUTH, CURLAUTH_NONE) &&
        set_option(CURLOPT_CONNECTTIMEOUT_MS, timeout_ms) && set_option(CURLOPT_TIMEOUT_MS, timeout_ms) &&
        set_option(CURLOPT_SSL_VERIFYPEER, 1L) && set_option(CURLOPT_SSL_VERIFYHOST, 0L) &&
        set_option(CURLOPT_CONNECT_ONLY, 1L) && set_option(CURLOPT_FRESH_CONNECT, 1L) &&
        set_option(CURLOPT_FORBID_REUSE, 1L) && set_option(CURLOPT_RESOLVE, raw_resolve) &&
        set_option(CURLOPT_OPENSOCKETFUNCTION, open_socket_callback) &&
        set_option(CURLOPT_OPENSOCKETDATA, &socket_context) &&
        set_option(CURLOPT_SSL_CTX_FUNCTION, ssl_context_callback) &&
        set_option(CURLOPT_SSL_CTX_DATA, &capture) && set_option(CURLOPT_NOPROGRESS, 0L) &&
        set_option(CURLOPT_XFERINFOFUNCTION,
                   +[](void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                       return static_cast<std::stop_token*>(context)->stop_requested() ? 1 : 0;
                   }) && set_option(CURLOPT_XFERINFODATA, &cancellation);
    if (!configured) {
        report.status = DnsTlsConnectionStatus::tls_failure;
        report.explanation = "The TLS client could not be configured safely.";
        return report;
    }
    const CURLcode curl_status = curl_easy_perform(raw_easy);
    if (socket_context.blocked) {
        report.status = DnsTlsConnectionStatus::blocked_address;
        report.explanation = "The TLS socket was blocked because its destination differed from the pinned public DNS address.";
        return report;
    }
    if (curl_status == CURLE_ABORTED_BY_CALLBACK && cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (curl_status == CURLE_OPERATION_TIMEDOUT) {
        report.status = DnsTlsConnectionStatus::timed_out;
        report.explanation = "The TLS handshake did not finish before its deadline.";
    } else if (curl_status != CURLE_OK) {
        report.status = capture.callback_called ? DnsTlsConnectionStatus::tls_failure
                                                : DnsTlsConnectionStatus::connection_failure;
        report.explanation = capture.callback_called ? "The TLS handshake failed after the server certificate was received."
                                                     : "A TLS connection to the selected public address could not be established.";
    } else {
        report.status = DnsTlsConnectionStatus::connected;
        report.explanation = "The TLS handshake completed; no HTTP or application data was sent.";
    }
    report.tls_version = std::move(capture.tls_version);
    report.cipher = std::move(capture.cipher);
    if (capture.callback_called) {
        const char* verification_message = X509_verify_cert_error_string(capture.verification_error);
        if (verification_message != nullptr) {
            report.certificate_verification_message = verification_message;
        }
    }
    report.certificate_chain_trusted = capture.chain_trusted;
    report.certificate_chain_truncated = capture.chain_truncated;
    if (!capture.chain.empty()) {
        X509* leaf = capture.chain.front().get();
        report.hostname_matches = X509_check_host(leaf, hostname.data(), hostname.size(),
                                                  X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS, nullptr) == 1;
        report.certificate_expired = X509_cmp_current_time(X509_get0_notAfter(leaf)) < 0;
        for (const auto& certificate : capture.chain) {
            if (report.certificate_chain.size() >= kDnsTlsDiagnoserMaximumCertificateChain) {
                report.certificate_chain_truncated = true;
                break;
            }
            report.certificate_chain.push_back(summarize_certificate(certificate.get()));
        }
    }
    if (!capture.callback_called && curl_status == CURLE_OK) {
        report.status = DnsTlsConnectionStatus::tls_failure;
        report.explanation = "The TLS connection completed without a certificate verification callback.";
    } else if (capture.callback_failed) {
        report.status = DnsTlsConnectionStatus::tls_failure;
        report.explanation = "The TLS certificate chain could not be fully collected within the configured bounds.";
    }
    return report;
}

[[nodiscard]] int dns_type(DnsRecordType type) noexcept {
    switch (type) {
    case DnsRecordType::a:
        return kDnsTypeA;
    case DnsRecordType::aaaa:
        return kDnsTypeAaaa;
    case DnsRecordType::cname:
        return kDnsTypeCname;
    case DnsRecordType::mx:
        return kDnsTypeMx;
    case DnsRecordType::txt:
        return kDnsTypeTxt;
    }
    return kDnsTypeA;
}

} // namespace

OperationResult<DnsTlsDiagnoserReport> diagnose_dns_tls(std::string_view hostname,
                                                        const DnsTlsDiagnoserOptions& options,
                                                        std::stop_token cancellation) {
    if (!options.user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Explicit user consent is required before DNS queries or TLS connections."};
    }
    if (options.maximum_duration <= std::chrono::milliseconds::zero() ||
        options.maximum_duration > kDnsTlsDiagnoserMaximumDuration || options.maximum_tls_addresses == 0U ||
        options.maximum_tls_addresses > kDnsTlsDiagnoserMaximumTlsAddresses) {
        return invalid_input("DNS/TLS time and address limits are outside the permitted bounds.");
    }
    std::optional<std::string> canonical_hostname;
    try {
        canonical_hostname = canonical_public_hostname(hostname);
    } catch (const ResourceLimit&) {
        return internal_error("Internationalized hostname validation could not be initialized.");
    } catch (const std::bad_alloc&) {
        return internal_error("There is not enough memory to validate the hostname.");
    }
    if (!canonical_hostname.has_value()) {
        return invalid_input("Enter a valid public DNS hostname; local, reserved, single-label, and IP-literal targets are not probed.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "DNS/TLS diagnosis was cancelled."};
    }
#ifdef _WIN32
    WSADATA winsock_data{};
    if (WSAStartup(MAKEWORD(2, 2), &winsock_data) != 0) {
        return internal_error("The Windows socket library could not be initialized.");
    }
    struct WinsockGuard {
        ~WinsockGuard() { WSACleanup(); }
    } winsock_guard;
    static_cast<void>(winsock_guard);
#endif
    if (!initialize_cares()) {
        return internal_error("The DNS resolver library could not be initialized.");
    }
    const bool curl_initialized = initialize_curl();
    const curl_version_info_data* curl_info = curl_initialized ? curl_version_info(CURLVERSION_NOW) : nullptr;
    const bool openssl_tls_backend = curl_info != nullptr && curl_info->ssl_version != nullptr &&
                                     std::string_view(curl_info->ssl_version).find("OpenSSL") !=
                                         std::string_view::npos;
    ares_options resolver_options{};
    resolver_options.timeout = static_cast<int>(kResolverPerServerWait.count());
    resolver_options.tries = 1;
    resolver_options.flags = ARES_FLAG_NOCHECKRESP;
    ResolverSocketState resolver_sockets;
    resolver_options.sock_state_cb = resolver_socket_state_callback;
    resolver_options.sock_state_cb_data = &resolver_sockets;
    ares_channel channel = nullptr;
    const int resolver_status = ares_init_options(&channel, &resolver_options,
                                                   ARES_OPT_TIMEOUTMS | ARES_OPT_TRIES | ARES_OPT_FLAGS |
                                                       ARES_OPT_SOCK_STATE_CB);
    if (resolver_status != ARES_SUCCESS) {
        return internal_error("The system-configured DNS resolver could not be opened.");
    }
    struct ChannelGuard {
        ares_channel value;
        ~ChannelGuard() { ares_destroy(value); }
    } channel_guard{channel};

    try {
        DnsTlsDiagnoserReport report;
        report.hostname = *canonical_hostname;
        const Clock::time_point operation_deadline = Clock::now() + options.maximum_duration;
        const std::string absolute_hostname = *canonical_hostname + ".";
        constexpr std::array<DnsRecordType, 5> record_types = {DnsRecordType::a, DnsRecordType::aaaa,
                                                              DnsRecordType::cname, DnsRecordType::mx,
                                                              DnsRecordType::txt};
        report.dns_queries.reserve(record_types.size());
        for (const DnsRecordType type : record_types) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (Clock::now() >= operation_deadline) {
                DnsQueryReport not_attempted;
                not_attempted.type = type;
                not_attempted.status = DnsQueryStatus::not_attempted_deadline;
                not_attempted.explanation = query_explanation(not_attempted.status);
                report.dns_queries.push_back(std::move(not_attempted));
                continue;
            }
            report.dns_queries.push_back(query_dns(channel, resolver_sockets, absolute_hostname, type, dns_type(type),
                                                  operation_deadline, cancellation));
        }
        std::vector<DnsAddress> public_addresses;
        for (const DnsQueryReport& query : report.dns_queries) {
            if (query.type != DnsRecordType::a && query.type != DnsRecordType::aaaa) {
                continue;
            }
            const int family = query.type == DnsRecordType::a ? AF_INET : AF_INET6;
            for (const DnsRecordAnswer& answer : query.answers) {
                const auto address = parse_address(answer.value, family);
                if (!address.has_value()) {
                    continue;
                }
                if (!is_public_address(*address)) {
                    report.private_or_reserved_addresses_found = true;
                    continue;
                }
                const bool duplicate = std::any_of(public_addresses.begin(), public_addresses.end(),
                                                   [&address](const DnsAddress& current) {
                                                       return current.family == address->family &&
                                                              current.bytes == address->bytes;
                                                   });
                if (!duplicate && public_addresses.size() < options.maximum_tls_addresses) {
                    public_addresses.push_back(*address);
                }
            }
        }
        if (public_addresses.empty()) {
            const bool dns_incomplete = std::any_of(report.dns_queries.begin(), report.dns_queries.end(),
                                                    [](const DnsQueryReport& query) {
                                                        return query.status == DnsQueryStatus::not_attempted_deadline;
                                                    });
            report.tls.status = dns_incomplete ? DnsTlsConnectionStatus::timed_out
                                               : DnsTlsConnectionStatus::no_public_address;
            report.tls.explanation = dns_incomplete
                                         ? "The operation deadline elapsed before public DNS answers were available."
                                         : "TLS was not attempted because no globally routable A or AAAA answer was available.";
            return report;
        }
        if (!openssl_tls_backend) {
            report.tls.status = DnsTlsConnectionStatus::unsupported_tls_backend;
            report.tls.explanation =
                "The TLS client is unavailable or was built without the OpenSSL backend required for certificate inspection.";
            return report;
        }
        for (const DnsAddress& address : public_addresses) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (Clock::now() >= operation_deadline) {
                report.tls.status = DnsTlsConnectionStatus::timed_out;
                report.tls.explanation = "The overall operation deadline elapsed before a TLS address could be checked.";
                break;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(operation_deadline - Clock::now());
            report.tls = connect_tls(*canonical_hostname, address, std::min(remaining, kMaximumTlsConnectWait),
                                     cancellation);
            if (report.tls.status == DnsTlsConnectionStatus::connected ||
                !report.tls.certificate_chain.empty()) {
                break;
            }
        }
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "DNS/TLS diagnosis was cancelled."};
    } catch (const ResourceLimit&) {
        return OperationError{OperationErrorCode::invalid_input,
                              "DNS or certificate data exceeded a configured processing bound."};
    } catch (const std::bad_alloc&) {
        return internal_error("There is not enough memory to finish DNS/TLS diagnosis within its limits.");
    }
}

std::string_view to_string(DnsRecordType type) noexcept {
    switch (type) {
    case DnsRecordType::a:
        return "A";
    case DnsRecordType::aaaa:
        return "AAAA";
    case DnsRecordType::cname:
        return "CNAME";
    case DnsRecordType::mx:
        return "MX";
    case DnsRecordType::txt:
        return "TXT";
    }
    return "unknown";
}

std::string_view to_string(DnsQueryStatus status) noexcept {
    switch (status) {
    case DnsQueryStatus::success:
        return "success";
    case DnsQueryStatus::no_records:
        return "no_records";
    case DnsQueryStatus::name_not_found:
        return "name_not_found";
    case DnsQueryStatus::timed_out:
        return "timed_out";
    case DnsQueryStatus::refused:
        return "refused";
    case DnsQueryStatus::server_failure:
        return "server_failure";
    case DnsQueryStatus::resolver_unavailable:
        return "resolver_unavailable";
    case DnsQueryStatus::malformed_response:
        return "malformed_response";
    case DnsQueryStatus::network_failure:
        return "network_failure";
    case DnsQueryStatus::not_attempted_deadline:
        return "not_attempted_deadline";
    }
    return "unknown";
}

std::string_view to_string(DnsTlsConnectionStatus status) noexcept {
    switch (status) {
    case DnsTlsConnectionStatus::not_attempted:
        return "not_attempted";
    case DnsTlsConnectionStatus::connected:
        return "connected";
    case DnsTlsConnectionStatus::no_public_address:
        return "no_public_address";
    case DnsTlsConnectionStatus::timed_out:
        return "timed_out";
    case DnsTlsConnectionStatus::blocked_address:
        return "blocked_address";
    case DnsTlsConnectionStatus::connection_failure:
        return "connection_failure";
    case DnsTlsConnectionStatus::tls_failure:
        return "tls_failure";
    case DnsTlsConnectionStatus::unsupported_tls_backend:
        return "unsupported_tls_backend";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
