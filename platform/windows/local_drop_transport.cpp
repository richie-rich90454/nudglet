// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "nudglet/platform/local_drop_transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace nudglet::platform {
namespace {

using diagnostics::LocalDropBytes;
using diagnostics::NativeLocalDropListener;
using diagnostics::NativeLocalDropRecordTransport;
using diagnostics::NativeLocalDropTransportFactory;
using Socket = SOCKET;

constexpr Socket kInvalidSocket = INVALID_SOCKET;
constexpr auto kPollQuantum = std::chrono::milliseconds{50};
constexpr auto kMaximumConnectDuration = std::chrono::seconds{15};
constexpr auto kMaximumListenDuration = std::chrono::minutes{5};
constexpr auto kIoDuration = std::chrono::seconds{30};
constexpr std::size_t kMaximumRecord = diagnostics::kLocalDropMaximumEncryptedRecordBytes;

[[nodiscard]] OperationError invalid(std::string message = "Local drop endpoint or record is invalid.") {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}
[[nodiscard]] OperationError cancelled() {
    return OperationError{OperationErrorCode::cancelled, "Local drop network operation was cancelled or expired."};
}
[[nodiscard]] OperationError io_error(std::string message = "Local drop network operation failed.") {
    return OperationError{OperationErrorCode::io_error, std::move(message)};
}
[[nodiscard]] OperationError timed_out() {
    return OperationError{OperationErrorCode::io_error, "Local drop network operation reached its deadline."};
}
[[nodiscard]] OperationError unsupported(std::string message = "This local address form is not supported.") {
    return OperationError{OperationErrorCode::unsupported, std::move(message)};
}

struct WinsockLease {
    WinsockLease() noexcept {
        WSADATA data{};
        status = ::WSAStartup(MAKEWORD(2, 2), &data);
        if (status == 0 && (LOBYTE(data.wVersion) != 2U || HIBYTE(data.wVersion) != 2U)) {
            (void)::WSACleanup();
            status = WSAVERNOTSUPPORTED;
        }
    }
    ~WinsockLease() {
        if (status == 0) (void)::WSACleanup();
    }
    int status{WSASYSNOTREADY};
};

[[nodiscard]] OperationResult<std::shared_ptr<WinsockLease>> acquire_winsock() {
    static std::mutex mutex;
    static std::weak_ptr<WinsockLease> cached_lease;
    std::lock_guard lock(mutex);
    if (auto existing = cached_lease.lock()) return existing;
    try {
        auto lease = std::make_shared<WinsockLease>();
        if (lease->status != 0)
            return OperationError{OperationErrorCode::unsupported, "Winsock 2.2 could not be initialized."};
        cached_lease = lease;
        return lease;
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Unable to initialize the local drop network runtime."};
    }
}

struct NumericEndpoint {
    sockaddr_storage storage{};
    int length{};
    int family{};
};

[[nodiscard]] bool private_ipv4(std::uint32_t host_order) noexcept {
    const auto first = static_cast<std::uint8_t>(host_order >> 24U);
    const auto second = static_cast<std::uint8_t>((host_order >> 16U) & 0xFFU);
    const bool private_range = first == 10U || (first == 172U && second >= 16U && second <= 31U) ||
                               (first == 192U && second == 168U);
    // Subnet-specific network and broadcast addresses cannot be inferred without a
    // netmask. Leave that decision to the operating system instead of rejecting valid
    // RFC 1918 host addresses solely because their final octet is 0 or 255.
    return private_range;
}

[[nodiscard]] bool private_ipv6(const in6_addr& address) noexcept {
    const auto first = address.u.Byte[0];
    const bool unique_local = (first & 0xFEU) == 0xFCU;
    const bool link_local = first == 0xFEU && (address.u.Byte[1] & 0xC0U) == 0x80U;
    return unique_local || link_local;
}

[[nodiscard]] OperationResult<NumericEndpoint> parse_endpoint(std::string_view text) {
    if (text.empty() || text.size() > diagnostics::kLocalDropMaximumEndpointBytes ||
        text.find('\0') != std::string_view::npos)
        return invalid();
    NumericEndpoint result;
    const std::string address(text);
    const auto zone = address.find('%');
    if (zone == std::string::npos) {
        sockaddr_in ipv4{};
        if (::InetPtonA(AF_INET, address.c_str(), &ipv4.sin_addr) == 1) {
            if (!private_ipv4(ntohl(ipv4.sin_addr.s_addr)))
                return unsupported("Only private IPv4 unicast endpoints are supported.");
            ipv4.sin_family = AF_INET;
            result.family = AF_INET;
            result.length = static_cast<int>(sizeof(ipv4));
            std::memcpy(&result.storage, &ipv4, sizeof(ipv4));
            return result;
        }
    }
    const std::string address_text(std::string_view(address).substr(0U, zone));
    sockaddr_in6 ipv6{};
    if (::InetPtonA(AF_INET6, address_text.c_str(), &ipv6.sin6_addr) != 1)
        return invalid("Endpoint must be a literal numeric IP address.");
    if (!private_ipv6(ipv6.sin6_addr))
        return unsupported("Only IPv6 ULA or link-local endpoints are supported.");
    const bool link_local = ipv6.sin6_addr.u.Byte[0] == 0xFEU &&
                            (ipv6.sin6_addr.u.Byte[1] & 0xC0U) == 0x80U;
    if (zone != std::string::npos) {
        if (!link_local) return invalid("An IPv6 zone is valid only for a link-local endpoint.");
        const auto zone_text = std::string_view(address).substr(zone + 1U);
        unsigned long long scope{};
        const auto [ptr, error] = std::from_chars(zone_text.data(), zone_text.data() + zone_text.size(), scope);
        if (zone_text.empty() || error != std::errc{} || ptr != zone_text.data() + zone_text.size() || scope == 0ULL ||
            scope > std::numeric_limits<ULONG>::max())
            return unsupported("IPv6 link-local scope must be a numeric interface index.");
        ipv6.sin6_scope_id = static_cast<ULONG>(scope);
    } else if (link_local) {
        return invalid("IPv6 link-local endpoints require a numeric interface scope.");
    }
    ipv6.sin6_family = AF_INET6;
    result.family = AF_INET6;
    result.length = static_cast<int>(sizeof(ipv6));
    std::memcpy(&result.storage, &ipv6, sizeof(ipv6));
    return result;
}

[[nodiscard]] bool set_nonblocking(Socket socket) noexcept {
    u_long enabled = 1UL;
    return ::ioctlsocket(socket, FIONBIO, &enabled) == 0;
}

[[nodiscard]] bool require_direct_route(Socket socket) noexcept {
    const BOOL enabled = TRUE;
    return ::setsockopt(socket, SOL_SOCKET, SO_DONTROUTE,
                        reinterpret_cast<const char*>(&enabled),
                        static_cast<int>(sizeof(enabled))) == 0;
}

class SocketOwner {
  public:
    explicit SocketOwner(Socket socket = kInvalidSocket) noexcept : socket_(socket) {}
    ~SocketOwner() { reset(); }
    SocketOwner(const SocketOwner&) = delete;
    SocketOwner& operator=(const SocketOwner&) = delete;
    SocketOwner(SocketOwner&& other) noexcept : socket_(std::exchange(other.socket_, kInvalidSocket)) {}
    SocketOwner& operator=(SocketOwner&& other) noexcept {
        if (this != &other) {
            reset();
            socket_ = std::exchange(other.socket_, kInvalidSocket);
        }
        return *this;
    }
    [[nodiscard]] Socket get() const noexcept { return socket_; }
    [[nodiscard]] Socket release() noexcept { return std::exchange(socket_, kInvalidSocket); }
    void reset(Socket replacement = kInvalidSocket) noexcept {
        if (socket_ != kInvalidSocket) (void)::closesocket(socket_);
        socket_ = replacement;
    }

  private:
    Socket socket_;
};

[[nodiscard]] std::chrono::steady_clock::time_point bounded_deadline(
    std::chrono::system_clock::time_point requested, std::chrono::steady_clock::duration maximum) noexcept {
    const auto wall_now = std::chrono::system_clock::now();
    const auto steady_now = std::chrono::steady_clock::now();
    if (requested <= wall_now) return steady_now;
    const auto duration = std::min(std::chrono::duration_cast<std::chrono::steady_clock::duration>(requested - wall_now),
                                   maximum);
    return steady_now + duration;
}

[[nodiscard]] int poll_timeout(std::chrono::steady_clock::time_point deadline) noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    using MillisecondsRep = std::chrono::milliseconds::rep;
    return static_cast<int>(std::clamp(remaining.count(), static_cast<MillisecondsRep>(1),
                                       kPollQuantum.count()));
}

[[nodiscard]] OperationResult<bool> wait_ready(Socket socket, short events,
                                                std::chrono::steady_clock::time_point deadline,
                                                const std::atomic_bool& closing,
                                                std::stop_token cancellation) {
    while (true) {
        if (cancellation.stop_requested() || closing.load(std::memory_order_acquire)) return cancelled();
        const int timeout = poll_timeout(deadline);
        if (timeout == 0) return timed_out();
        WSAPOLLFD descriptor{};
        descriptor.fd = socket;
        descriptor.events = events;
        const int count = ::WSAPoll(&descriptor, 1UL, timeout);
        if (count == SOCKET_ERROR) {
            if (::WSAGetLastError() == WSAEINTR) continue;
            return io_error();
        }
        if (count == 0) continue;
        if ((descriptor.revents & events) != 0) return true;
        return io_error("Local drop peer closed the TCP connection.");
    }
}

class WindowsRecordTransport final : public NativeLocalDropRecordTransport {
  public:
    WindowsRecordTransport(Socket socket, std::shared_ptr<WinsockLease> lease) noexcept
        : socket_(socket), lease_(std::move(lease)) {}
    ~WindowsRecordTransport() override { close(); }

    OperationResult<std::size_t> send_record(std::span<const std::uint8_t> record,
                                              std::stop_token cancellation) override {
        if (record.empty() || record.size() > kMaximumRecord) {
            close();
            return invalid("Local drop record exceeds the supported record size.");
        }
        std::unique_lock operation_lock(operation_mutex_);
        if (closing_.load(std::memory_order_acquire)) return cancelled();
        std::stop_callback stop_callback(cancellation, [this] { signal_shutdown(); });
        const auto deadline = std::chrono::steady_clock::now() + kIoDuration;
        std::array<std::uint8_t, 4U> header{};
        const auto length = static_cast<std::uint32_t>(record.size());
        header[0] = static_cast<std::uint8_t>(length >> 24U);
        header[1] = static_cast<std::uint8_t>(length >> 16U);
        header[2] = static_cast<std::uint8_t>(length >> 8U);
        header[3] = static_cast<std::uint8_t>(length);
        auto result = send_exact(header, deadline, cancellation);
        if (std::holds_alternative<OperationError>(result)) {
            const auto error = std::get<OperationError>(std::move(result));
            close_from_operation();
            return error;
        }
        result = send_exact(record, deadline, cancellation);
        if (std::holds_alternative<OperationError>(result)) {
            const auto error = std::get<OperationError>(std::move(result));
            close_from_operation();
            return error;
        }
        return record.size();
    }

    OperationResult<LocalDropBytes> receive_record(std::size_t maximum_record_bytes,
                                                    std::stop_token cancellation) override {
        if (maximum_record_bytes == 0U || maximum_record_bytes > kMaximumRecord) {
            close();
            return invalid("Local drop receive limit is outside the supported range.");
        }
        std::unique_lock operation_lock(operation_mutex_);
        if (closing_.load(std::memory_order_acquire)) return cancelled();
        std::stop_callback stop_callback(cancellation, [this] { signal_shutdown(); });
        const auto deadline = std::chrono::steady_clock::now() + kIoDuration;
        std::array<std::uint8_t, 4U> header{};
        auto result = receive_exact(header, deadline, cancellation);
        if (std::holds_alternative<OperationError>(result)) {
            const auto error = std::get<OperationError>(std::move(result));
            close_from_operation();
            return error;
        }
        const std::uint32_t length = (static_cast<std::uint32_t>(header[0]) << 24U) |
                                     (static_cast<std::uint32_t>(header[1]) << 16U) |
                                     (static_cast<std::uint32_t>(header[2]) << 8U) |
                                     static_cast<std::uint32_t>(header[3]);
        if (length == 0U || static_cast<std::size_t>(length) > maximum_record_bytes) {
            close_from_operation();
            return invalid("Peer sent a malformed or oversized local drop frame.");
        }
        LocalDropBytes record;
        try {
            record.resize(static_cast<std::size_t>(length));
        } catch (const std::bad_alloc&) {
            close_from_operation();
            return OperationError{OperationErrorCode::internal_error, "Unable to allocate the bounded local drop record."};
        }
        result = receive_exact(record, deadline, cancellation);
        if (std::holds_alternative<OperationError>(result)) {
            const auto error = std::get<OperationError>(std::move(result));
            close_from_operation();
            return error;
        }
        return record;
    }

    void close() noexcept override {
        signal_shutdown();
        std::lock_guard operation_lock(operation_mutex_);
        close_descriptor();
    }

  private:
    void signal_shutdown() noexcept {
        closing_.store(true, std::memory_order_release);
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) (void)::shutdown(socket_, SD_BOTH);
    }
    void close_descriptor() noexcept {
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) {
            (void)::closesocket(socket_);
            socket_ = kInvalidSocket;
        }
    }
    void close_from_operation() noexcept {
        closing_.store(true, std::memory_order_release);
        close_descriptor();
    }
    [[nodiscard]] Socket socket_snapshot() noexcept {
        std::lock_guard state_lock(state_mutex_);
        return socket_;
    }
    [[nodiscard]] OperationResult<bool> send_exact(std::span<const std::uint8_t> bytes,
                                                    std::chrono::steady_clock::time_point deadline,
                                                    std::stop_token cancellation) {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested() || closing_.load(std::memory_order_acquire)) return cancelled();
            const auto socket = socket_snapshot();
            if (socket == kInvalidSocket) return cancelled();
            const auto ready = wait_ready(socket, POLLWRNORM, deadline, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready)) return std::get<OperationError>(ready);
            const auto remaining = std::min(bytes.size() - offset,
                                            static_cast<std::size_t>(std::numeric_limits<int>::max()));
            const int count = ::send(socket, reinterpret_cast<const char*>(bytes.data() + offset),
                                     static_cast<int>(remaining), 0);
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
                continue;
            }
            if (count == SOCKET_ERROR) {
                const int error = ::WSAGetLastError();
                if (error == WSAEINTR || error == WSAEWOULDBLOCK) continue;
            }
            return io_error("Unable to write a complete local drop frame.");
        }
        return true;
    }
    [[nodiscard]] OperationResult<bool> receive_exact(std::span<std::uint8_t> bytes,
                                                       std::chrono::steady_clock::time_point deadline,
                                                       std::stop_token cancellation) {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested() || closing_.load(std::memory_order_acquire)) return cancelled();
            const auto socket = socket_snapshot();
            if (socket == kInvalidSocket) return cancelled();
            const auto ready = wait_ready(socket, POLLRDNORM, deadline, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready)) return std::get<OperationError>(ready);
            const auto remaining = std::min(bytes.size() - offset,
                                            static_cast<std::size_t>(std::numeric_limits<int>::max()));
            const int count = ::recv(socket, reinterpret_cast<char*>(bytes.data() + offset),
                                     static_cast<int>(remaining), 0);
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
                continue;
            }
            if (count == SOCKET_ERROR) {
                const int error = ::WSAGetLastError();
                if (error == WSAEINTR || error == WSAEWOULDBLOCK) continue;
            }
            return io_error("Peer closed before the complete local drop frame arrived.");
        }
        return true;
    }

    std::mutex operation_mutex_;
    std::mutex state_mutex_;
    std::atomic_bool closing_{false};
    Socket socket_{kInvalidSocket};
    std::shared_ptr<WinsockLease> lease_;
};

class WindowsListener final : public NativeLocalDropListener {
  public:
    WindowsListener(Socket socket, std::uint16_t port,
                    std::chrono::steady_clock::time_point deadline,
                    std::uint32_t local_scope,
                    std::shared_ptr<WinsockLease> lease) noexcept
        : socket_(socket), port_(port), deadline_(deadline), local_scope_(local_scope),
          lease_(std::move(lease)) {}
    ~WindowsListener() override { close(); }

    std::uint16_t bound_port() const noexcept override { return port_; }

    OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> accept(
        std::stop_token cancellation) override {
        std::unique_lock operation_lock(operation_mutex_);
        if (closing_.load(std::memory_order_acquire)) return cancelled();
        std::stop_callback stop_callback(cancellation, [this] { signal_shutdown(); });
        while (true) {
            if (cancellation.stop_requested() || closing_.load(std::memory_order_acquire)) {
                close_from_operation();
                return cancelled();
            }
            if (std::chrono::steady_clock::now() >= deadline_) {
                close_from_operation();
                return timed_out();
            }
            const auto socket = socket_snapshot();
            if (socket == kInvalidSocket) return cancelled();
            const auto ready = wait_ready(socket, POLLRDNORM, deadline_, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready)) {
                const auto error = std::get<OperationError>(ready);
                close_from_operation();
                return error;
            }
            sockaddr_storage peer{};
            int peer_length = static_cast<int>(sizeof(peer));
            const auto accepted = ::accept(socket, reinterpret_cast<sockaddr*>(&peer), &peer_length);
            if (accepted == kInvalidSocket) {
                const int error = ::WSAGetLastError();
                if (error == WSAEINTR || error == WSAEWOULDBLOCK) continue;
                close_from_operation();
                return io_error("Unable to accept the local drop peer.");
            }
            SocketOwner accepted_owner(accepted);
            if (!set_nonblocking(accepted)) {
                close_from_operation();
                return io_error("Unable to configure the local drop connection.");
            }
            if (!private_peer(peer, local_scope_)) continue;
            if (cancellation.stop_requested() || closing_.load(std::memory_order_acquire)) {
                close_from_operation();
                return cancelled();
            }
            close_from_operation();
            try {
                return std::unique_ptr<NativeLocalDropRecordTransport>(
                    new WindowsRecordTransport(accepted_owner.release(), lease_));
            } catch (const std::bad_alloc&) {
                return OperationError{OperationErrorCode::internal_error,
                        "Unable to allocate the local drop connection wrapper."};
            }
        }
    }

    void close() noexcept override {
        signal_shutdown();
        std::lock_guard operation_lock(operation_mutex_);
        close_descriptor();
    }

  private:
    [[nodiscard]] static bool private_peer(const sockaddr_storage& peer,
                                          std::uint32_t local_scope) noexcept {
        if (peer.ss_family == AF_INET) {
            const auto* address = reinterpret_cast<const sockaddr_in*>(&peer);
            return private_ipv4(ntohl(address->sin_addr.s_addr));
        }
        if (peer.ss_family == AF_INET6) {
            const auto* address = reinterpret_cast<const sockaddr_in6*>(&peer);
            if (!private_ipv6(address->sin6_addr)) return false;
            const bool link_local = address->sin6_addr.u.Byte[0] == 0xFEU &&
                                    (address->sin6_addr.u.Byte[1] & 0xC0U) == 0x80U;
            return !link_local || (local_scope != 0U && address->sin6_scope_id == local_scope);
        }
        return false;
    }
    void signal_shutdown() noexcept {
        closing_.store(true, std::memory_order_release);
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) (void)::shutdown(socket_, SD_BOTH);
    }
    void close_descriptor() noexcept {
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) {
            (void)::closesocket(socket_);
            socket_ = kInvalidSocket;
        }
    }
    void close_from_operation() noexcept {
        closing_.store(true, std::memory_order_release);
        close_descriptor();
    }
    [[nodiscard]] Socket socket_snapshot() noexcept {
        std::lock_guard state_lock(state_mutex_);
        return socket_;
    }

    std::mutex operation_mutex_;
    std::mutex state_mutex_;
    std::atomic_bool closing_{false};
    Socket socket_{kInvalidSocket};
    const std::uint16_t port_;
    const std::chrono::steady_clock::time_point deadline_;
    const std::uint32_t local_scope_;
    std::shared_ptr<WinsockLease> lease_;
};

class WindowsTransportFactory final : public NativeLocalDropTransportFactory {
  public:
    OperationResult<std::unique_ptr<NativeLocalDropListener>> listen(
        std::string_view numeric_address, std::uint16_t port,
        std::chrono::system_clock::time_point deadline, std::stop_token cancellation) override {
        if (cancellation.stop_requested()) return cancelled();
        const auto expires = bounded_deadline(deadline, kMaximumListenDuration);
        if (std::chrono::steady_clock::now() >= expires) return timed_out();
        auto parsed = parse_endpoint(numeric_address);
        if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(std::move(parsed));
        auto endpoint = std::get<NumericEndpoint>(std::move(parsed));
        const auto local_scope = endpoint.family == AF_INET6
                                     ? reinterpret_cast<const sockaddr_in6*>(&endpoint.storage)->sin6_scope_id
                                     : 0U;
        auto lease_result = acquire_winsock();
        if (std::holds_alternative<OperationError>(lease_result))
            return std::get<OperationError>(std::move(lease_result));
        auto lease = std::get<std::shared_ptr<WinsockLease>>(std::move(lease_result));
        SocketOwner socket(::socket(endpoint.family, SOCK_STREAM, IPPROTO_TCP));
        if (socket.get() == kInvalidSocket) return io_error("Unable to create the local drop listener.");
        if (!set_nonblocking(socket.get())) return io_error("Unable to configure the local drop listener.");
        const BOOL exclusive = TRUE;
        if (::setsockopt(socket.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                         reinterpret_cast<const char*>(&exclusive),
                         static_cast<int>(sizeof(exclusive))) == SOCKET_ERROR)
            return io_error("Unable to reserve the selected local listening port exclusively.");
        if (endpoint.family == AF_INET6) {
            const DWORD only_v6 = 1UL;
            if (::setsockopt(socket.get(), IPPROTO_IPV6, IPV6_V6ONLY,
                             reinterpret_cast<const char*>(&only_v6),
                             static_cast<int>(sizeof(only_v6))) == SOCKET_ERROR)
                return io_error("Unable to restrict the listener to the selected IPv6 interface.");
            reinterpret_cast<sockaddr_in6*>(&endpoint.storage)->sin6_port = htons(port);
        } else {
            reinterpret_cast<sockaddr_in*>(&endpoint.storage)->sin_port = htons(port);
        }
        if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&endpoint.storage), endpoint.length) == SOCKET_ERROR)
            return OperationError{OperationErrorCode::permission_denied,
                    "The selected private address is not available for local listening."};
        if (::listen(socket.get(), 1) == SOCKET_ERROR) return io_error("Unable to start the local drop listener.");
        sockaddr_storage local{};
        int local_length = static_cast<int>(sizeof(local));
        if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&local), &local_length) == SOCKET_ERROR)
            return io_error("Unable to read the local drop listener port.");
        std::uint16_t bound_port{};
        if (local.ss_family == AF_INET)
            bound_port = ntohs(reinterpret_cast<const sockaddr_in*>(&local)->sin_port);
        else if (local.ss_family == AF_INET6)
            bound_port = ntohs(reinterpret_cast<const sockaddr_in6*>(&local)->sin6_port);
        if (bound_port == 0U) return io_error("The operating system returned an invalid local port.");
        if (cancellation.stop_requested()) return cancelled();
        try {
            return std::unique_ptr<NativeLocalDropListener>(
                new WindowsListener(socket.release(), bound_port, expires, local_scope, std::move(lease)));
        } catch (const std::bad_alloc&) {
            return OperationError{OperationErrorCode::internal_error, "Unable to allocate the local drop listener."};
        }
    }

    OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> connect(
        std::string_view numeric_address, std::uint16_t port,
        std::chrono::system_clock::time_point deadline, std::stop_token cancellation) override {
        if (port == 0U) return invalid("A local drop connection requires a nonzero port.");
        if (cancellation.stop_requested()) return cancelled();
        const auto expires = bounded_deadline(deadline, kMaximumConnectDuration);
        if (std::chrono::steady_clock::now() >= expires) return timed_out();
        auto parsed = parse_endpoint(numeric_address);
        if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(std::move(parsed));
        auto endpoint = std::get<NumericEndpoint>(std::move(parsed));
        if (endpoint.family == AF_INET)
            reinterpret_cast<sockaddr_in*>(&endpoint.storage)->sin_port = htons(port);
        else
            reinterpret_cast<sockaddr_in6*>(&endpoint.storage)->sin6_port = htons(port);
        auto lease_result = acquire_winsock();
        if (std::holds_alternative<OperationError>(lease_result))
            return std::get<OperationError>(std::move(lease_result));
        auto lease = std::get<std::shared_ptr<WinsockLease>>(std::move(lease_result));
        SocketOwner socket(::socket(endpoint.family, SOCK_STREAM, IPPROTO_TCP));
        if (socket.get() == kInvalidSocket) return io_error("Unable to create the local drop connection.");
        if (!set_nonblocking(socket.get())) return io_error("Unable to configure the local drop connection.");
        if (!require_direct_route(socket.get()))
            return unsupported("The operating system cannot restrict this transfer to a directly connected network.");
        const int result = ::connect(socket.get(), reinterpret_cast<const sockaddr*>(&endpoint.storage), endpoint.length);
        if (result == SOCKET_ERROR) {
            const int error = ::WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAEINPROGRESS && error != WSAEALREADY)
                return io_error("Unable to connect to the selected private local endpoint.");
            std::atomic_bool not_closing{false};
            std::stop_callback stop_callback(cancellation, [&socket] {
                if (socket.get() != kInvalidSocket) (void)::shutdown(socket.get(), SD_BOTH);
            });
            const auto ready = wait_ready(socket.get(), POLLWRNORM, expires, not_closing, cancellation);
            if (std::holds_alternative<OperationError>(ready)) return std::get<OperationError>(ready);
            int socket_error{};
            int error_length = static_cast<int>(sizeof(socket_error));
            if (::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR,
                             reinterpret_cast<char*>(&socket_error), &error_length) == SOCKET_ERROR || socket_error != 0)
                return io_error("Unable to connect to the selected private local endpoint.");
        }
        if (cancellation.stop_requested()) return cancelled();
        try {
            return std::unique_ptr<NativeLocalDropRecordTransport>(
                new WindowsRecordTransport(socket.release(), std::move(lease)));
        } catch (const std::bad_alloc&) {
            return OperationError{OperationErrorCode::internal_error, "Unable to allocate the local drop connection wrapper."};
        }
    }
};

} // namespace

std::unique_ptr<diagnostics::NativeLocalDropTransportFactory> make_native_local_drop_transport_factory() {
    return std::make_unique<WindowsTransportFactory>();
}

} // namespace nudglet::platform
