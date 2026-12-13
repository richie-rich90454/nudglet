// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_drop_transport.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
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
using Socket = int;

constexpr Socket kInvalidSocket = -1;
constexpr auto kPollQuantum = std::chrono::milliseconds{50};
constexpr auto kMaximumConnectDuration = std::chrono::seconds{15};
constexpr auto kMaximumListenDuration = std::chrono::minutes{5};
constexpr auto kIoDuration = std::chrono::seconds{30};
constexpr std::size_t kMaximumRecord = diagnostics::kLocalDropMaximumEncryptedRecordBytes;

[[nodiscard]] OperationError invalid(std::string message = "Local drop endpoint or record is invalid.") {
    return {OperationErrorCode::invalid_input, std::move(message)};
}
[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "Local drop network operation was cancelled or expired."};
}
[[nodiscard]] OperationError io_error(std::string message = "Local drop network operation failed.") {
    return {OperationErrorCode::io_error, std::move(message)};
}
[[nodiscard]] OperationError timed_out() {
    return {OperationErrorCode::io_error, "Local drop network operation reached its deadline."};
}
[[nodiscard]] OperationError unsupported(std::string message = "This local address form is not supported.") {
    return {OperationErrorCode::unsupported, std::move(message)};
}

struct NumericEndpoint {
    sockaddr_storage storage{};
    socklen_t length{};
    int family{};
};

[[nodiscard]] bool private_ipv4(std::uint32_t host_order) noexcept {
    const auto first = static_cast<std::uint8_t>(host_order >> 24U);
    const auto second = static_cast<std::uint8_t>((host_order >> 16U) & 0xFFU);
    // RFC 1918 only. Link-local, loopback, carrier-grade NAT, multicast, and public routes
    // are deliberately unsupported by this transport.
    const bool private_range = first == 10U || (first == 172U && second >= 16U && second <= 31U) ||
                               (first == 192U && second == 168U);
    // Subnet-specific network and broadcast addresses cannot be inferred without a
    // netmask. Leave that decision to the operating system instead of rejecting valid
    // RFC 1918 host addresses solely because their final octet is 0 or 255.
    return private_range;
}

[[nodiscard]] bool private_ipv6(const in6_addr& address) noexcept {
    // IPv6 ULA (fc00::/7) and link-local (fe80::/10) are supported. Other scopes,
    // including loopback and IPv4-mapped addresses, are rejected.
    const auto first = address.s6_addr[0];
    const bool unique_local = (first & 0xFEU) == 0xFCU;
    const bool link_local = first == 0xFEU && (address.s6_addr[1] & 0xC0U) == 0x80U;
    return unique_local || link_local;
}

[[nodiscard]] OperationResult<NumericEndpoint> parse_endpoint(std::string_view text) {
    if (text.empty() || text.size() > diagnostics::kLocalDropMaximumEndpointBytes ||
        text.find('\0') != std::string_view::npos)
        return invalid();

    NumericEndpoint result;
    std::string address(text);
    const auto zone = address.find('%');
    if (zone == std::string::npos) {
        sockaddr_in ipv4{};
        if (::inet_pton(AF_INET, address.c_str(), &ipv4.sin_addr) == 1) {
            const auto host = ntohl(ipv4.sin_addr.s_addr);
            if (!private_ipv4(host)) return unsupported("Only private IPv4 unicast endpoints are supported.");
            ipv4.sin_family = AF_INET;
            result.family = AF_INET;
            result.length = static_cast<socklen_t>(sizeof(ipv4));
            std::memcpy(&result.storage, &ipv4, sizeof(ipv4));
            return result;
        }
    }

    const auto address_part = std::string_view(address).substr(0U, zone);
    sockaddr_in6 ipv6{};
    const std::string address_text(address_part);
    if (::inet_pton(AF_INET6, address_text.c_str(), &ipv6.sin6_addr) != 1)
        return invalid("Endpoint must be a literal numeric IP address.");
    if (!private_ipv6(ipv6.sin6_addr)) return unsupported("Only IPv6 ULA or link-local endpoints are supported.");

    const bool link_local = ipv6.sin6_addr.s6_addr[0] == 0xFEU &&
                            (ipv6.sin6_addr.s6_addr[1] & 0xC0U) == 0x80U;
    if (zone != std::string::npos) {
        if (!link_local) return invalid("An IPv6 zone is valid only for a link-local endpoint.");
        const auto zone_text = std::string_view(address).substr(zone + 1U);
        if (zone_text.empty()) return invalid("IPv6 link-local endpoints require a numeric interface scope.");
        unsigned long scope{};
        const auto [ptr, error] = std::from_chars(zone_text.data(), zone_text.data() + zone_text.size(), scope);
        if (error != std::errc{} || ptr != zone_text.data() + zone_text.size() || scope == 0UL ||
            scope > std::numeric_limits<std::uint32_t>::max())
            return unsupported("IPv6 link-local scope must be a numeric interface index.");
        ipv6.sin6_scope_id = static_cast<std::uint32_t>(scope);
    } else if (link_local) {
        return invalid("IPv6 link-local endpoints require a numeric interface scope.");
    }

    ipv6.sin6_family = AF_INET6;
    result.family = AF_INET6;
    result.length = static_cast<socklen_t>(sizeof(ipv6));
    std::memcpy(&result.storage, &ipv6, sizeof(ipv6));
    return result;
}

[[nodiscard]] bool set_nonblocking(Socket socket) noexcept {
    const int flags = ::fcntl(socket, F_GETFL, 0);
    if (flags < 0 || ::fcntl(socket, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    const int descriptor_flags = ::fcntl(socket, F_GETFD, 0);
    return descriptor_flags >= 0 && ::fcntl(socket, F_SETFD, descriptor_flags | FD_CLOEXEC) == 0;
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
        if (socket_ != kInvalidSocket) (void)::close(socket_);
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
    const auto requested_duration = requested - wall_now;
    const auto duration = std::min(std::chrono::duration_cast<std::chrono::steady_clock::duration>(requested_duration),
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

[[nodiscard]] bool suppress_sigpipe(Socket socket) noexcept {
#if defined(SO_NOSIGPIPE)
    const int enabled = 1;
    return ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &enabled,
                        static_cast<socklen_t>(sizeof(enabled))) == 0;
#elif defined(MSG_NOSIGNAL)
    (void)socket;
    return true;
#else
    (void)socket;
    return false;
#endif
}

[[nodiscard]] bool require_direct_route(Socket socket) noexcept {
    const int enabled = 1;
    return ::setsockopt(socket, SOL_SOCKET, SO_DONTROUTE, &enabled,
                        static_cast<socklen_t>(sizeof(enabled))) == 0;
}

[[nodiscard]] OperationResult<bool> wait_ready(Socket socket, short events,
                                                std::chrono::steady_clock::time_point deadline,
                                                const std::atomic_bool& closing,
                                                std::stop_token cancellation) {
    while (true) {
        if (cancellation.stop_requested() || closing.load(std::memory_order_acquire)) return cancelled();
        const auto timeout = poll_timeout(deadline);
        if (timeout == 0) return timed_out();
        pollfd descriptor{socket, events, 0};
        const int count = ::poll(&descriptor, 1, timeout);
        if (count < 0) {
            if (errno == EINTR) continue;
            return io_error();
        }
        if (count == 0) continue;
        if ((descriptor.revents & events) != 0) return true;
        return io_error("Local drop peer closed the TCP connection.");
    }
}

class PosixRecordTransport final : public NativeLocalDropRecordTransport {
  public:
    explicit PosixRecordTransport(Socket socket) noexcept : socket_(socket) {}
    ~PosixRecordTransport() override { close(); }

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
            return {OperationErrorCode::internal_error, "Unable to allocate the bounded local drop record."};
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
        if (socket_ != kInvalidSocket) (void)::shutdown(socket_, SHUT_RDWR);
    }

    void close_descriptor() noexcept {
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) {
            (void)::close(socket_);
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
            const auto ready = wait_ready(socket, POLLOUT, deadline, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready))
                return std::get<OperationError>(ready);
#if defined(MSG_NOSIGNAL)
            constexpr int send_flags = MSG_NOSIGNAL;
#else
            constexpr int send_flags = 0;
#endif
            const auto remaining = bytes.size() - offset;
            const auto count = ::send(socket, bytes.data() + offset, remaining, send_flags);
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
                continue;
            }
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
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
            const auto ready = wait_ready(socket, POLLIN, deadline, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready))
                return std::get<OperationError>(ready);
            const auto count = ::recv(socket, bytes.data() + offset, bytes.size() - offset, 0);
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
                continue;
            }
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            return io_error("Peer closed before the complete local drop frame arrived.");
        }
        return true;
    }

    std::mutex operation_mutex_;
    std::mutex state_mutex_;
    std::atomic_bool closing_{false};
    Socket socket_{kInvalidSocket};
};

class PosixListener final : public NativeLocalDropListener {
  public:
    PosixListener(Socket socket, std::uint16_t port,
                  std::chrono::steady_clock::time_point deadline,
                  std::uint32_t local_scope) noexcept
        : socket_(socket), port_(port), deadline_(deadline), local_scope_(local_scope) {}
    ~PosixListener() override { close(); }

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
            const auto ready = wait_ready(socket, POLLIN, deadline_, closing_, cancellation);
            if (std::holds_alternative<OperationError>(ready)) {
                const auto error = std::get<OperationError>(ready);
                close_from_operation();
                return error;
            }
            sockaddr_storage peer{};
            socklen_t peer_length = static_cast<socklen_t>(sizeof(peer));
            const auto accepted = ::accept(socket, reinterpret_cast<sockaddr*>(&peer), &peer_length);
            if (accepted < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                close_from_operation();
                return io_error("Unable to accept the local drop peer.");
            }
            SocketOwner accepted_owner(accepted);
            if (!set_nonblocking(accepted)) {
                close_from_operation();
                return io_error("Unable to configure the local drop connection.");
            }
            if (!suppress_sigpipe(accepted)) {
                close_from_operation();
                return io_error("Unable to configure safe local drop socket writes.");
            }
            // Ignore an out-of-policy connection without consuming the one-use invite;
            // otherwise any host on the network could deny service before the intended peer.
            if (!private_peer(peer, local_scope_)) continue;
            if (cancellation.stop_requested() || closing_.load(std::memory_order_acquire)) {
                close_from_operation();
                return cancelled();
            }
            close_from_operation(); // one invitation accepts exactly one peer
            try {
                return std::unique_ptr<NativeLocalDropRecordTransport>(
                    new PosixRecordTransport(accepted_owner.release()));
            } catch (const std::bad_alloc&) {
                return {OperationErrorCode::internal_error,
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
            const bool link_local = address->sin6_addr.s6_addr[0] == 0xFEU &&
                                    (address->sin6_addr.s6_addr[1] & 0xC0U) == 0x80U;
            return !link_local || (local_scope != 0U && address->sin6_scope_id == local_scope);
        }
        return false;
    }

    void signal_shutdown() noexcept {
        closing_.store(true, std::memory_order_release);
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) (void)::shutdown(socket_, SHUT_RDWR);
    }
    void close_descriptor() noexcept {
        std::lock_guard state_lock(state_mutex_);
        if (socket_ != kInvalidSocket) {
            (void)::close(socket_);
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
};

class PosixTransportFactory final : public NativeLocalDropTransportFactory {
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
        SocketOwner socket(::socket(endpoint.family, SOCK_STREAM, 0));
        if (socket.get() == kInvalidSocket) return io_error("Unable to create the local drop listener.");
        if (!set_nonblocking(socket.get()))
            return io_error("Unable to configure the local drop listener.");
        if (!suppress_sigpipe(socket.get())) return unsupported("This system lacks per-socket SIGPIPE suppression.");
        if (endpoint.family == AF_INET)
            reinterpret_cast<sockaddr_in*>(&endpoint.storage)->sin_port = htons(port);
        else
            reinterpret_cast<sockaddr_in6*>(&endpoint.storage)->sin6_port = htons(port);
        if (endpoint.family == AF_INET6) {
            const int only_v6 = 1;
            if (::setsockopt(socket.get(), IPPROTO_IPV6, IPV6_V6ONLY, &only_v6,
                             static_cast<socklen_t>(sizeof(only_v6))) != 0)
                return io_error("Unable to restrict the listener to the selected IPv6 interface.");
        }
        if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&endpoint.storage), endpoint.length) != 0)
            return {OperationErrorCode::permission_denied,
                    "The selected private address is not available for local listening."};
        if (::listen(socket.get(), 1) != 0) return io_error("Unable to start the local drop listener.");
        sockaddr_storage local{};
        socklen_t local_length = static_cast<socklen_t>(sizeof(local));
        if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&local), &local_length) != 0)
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
                new PosixListener(socket.release(), bound_port, expires, local_scope));
        } catch (const std::bad_alloc&) {
            return {OperationErrorCode::internal_error, "Unable to allocate the local drop listener."};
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
        SocketOwner socket(::socket(endpoint.family, SOCK_STREAM, 0));
        if (socket.get() == kInvalidSocket) return io_error("Unable to create the local drop connection.");
        if (!set_nonblocking(socket.get())) return io_error("Unable to configure the local drop connection.");
        if (!suppress_sigpipe(socket.get())) return unsupported("This system lacks per-socket SIGPIPE suppression.");
        if (!require_direct_route(socket.get()))
            return unsupported("The operating system cannot restrict this transfer to a directly connected network.");
        const int result = ::connect(socket.get(), reinterpret_cast<const sockaddr*>(&endpoint.storage), endpoint.length);
        if (result != 0 && errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EINTR)
            return io_error("Unable to connect to the selected private local endpoint.");
        if (result != 0) {
            std::atomic_bool not_closing{false};
            std::stop_callback stop_callback(cancellation, [&socket] {
                if (socket.get() != kInvalidSocket) (void)::shutdown(socket.get(), SHUT_RDWR);
            });
            const auto ready = wait_ready(socket.get(), POLLOUT, expires, not_closing, cancellation);
            if (std::holds_alternative<OperationError>(ready)) return std::get<OperationError>(ready);
            int socket_error{};
            socklen_t error_length = static_cast<socklen_t>(sizeof(socket_error));
            if (::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &socket_error, &error_length) != 0 || socket_error != 0)
                return io_error("Unable to connect to the selected private local endpoint.");
        }
        if (cancellation.stop_requested()) return cancelled();
        try {
            return std::unique_ptr<NativeLocalDropRecordTransport>(new PosixRecordTransport(socket.release()));
        } catch (const std::bad_alloc&) {
            return {OperationErrorCode::internal_error, "Unable to allocate the local drop connection wrapper."};
        }
    }
};

} // namespace

std::unique_ptr<diagnostics::NativeLocalDropTransportFactory> make_native_local_drop_transport_factory() {
    return std::make_unique<PosixTransportFactory>();
}

} // namespace nudglet::platform
