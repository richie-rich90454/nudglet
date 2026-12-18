// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/process.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#if defined(__linux__)
#include <sys/syscall.h>
#endif

namespace nudglet::platform {
namespace {

class FileDescriptor final {
  public:
    explicit FileDescriptor(int value = -1) noexcept : value_(value) {}
    ~FileDescriptor() { reset(); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    FileDescriptor(FileDescriptor&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    FileDescriptor& operator=(FileDescriptor&& other) noexcept {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, -1);
        }
        return *this;
    }
    [[nodiscard]] int get() const noexcept { return value_; }
    [[nodiscard]] int release() noexcept { return std::exchange(value_, -1); }
    void reset(int value = -1) noexcept {
        if (value_ >= 0) static_cast<void>(::close(value_));
        value_ = value;
    }

  private:
    int value_;
};

[[nodiscard]] OperationError process_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] bool set_close_on_exec(int descriptor) noexcept {
    const int flags = ::fcntl(descriptor, F_GETFD, 0);
    return flags >= 0 && ::fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) == 0;
}

[[nodiscard]] bool set_nonblocking(int descriptor) noexcept {
    const int flags = ::fcntl(descriptor, F_GETFL, 0);
    return flags >= 0 && ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0;
}

// Runs in the forked child before exec, where only async-signal-safe calls are permitted. Closes
// every descriptor above the standard streams so unrelated handles owned by the parent never
// reach the worker.
void close_inherited_descriptors() noexcept {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
#if defined(F_CLOSEM)
    if (::fcntl(3, F_CLOSEM, 0) == 0) return;
#endif
    long maximum = 65536;
#if defined(RLIMIT_NOFILE)
    struct rlimit descriptor_limit {};
    if (::getrlimit(RLIMIT_NOFILE, &descriptor_limit) == 0 && descriptor_limit.rlim_cur != RLIM_INFINITY)
        maximum = static_cast<long>(std::min<rlim_t>(descriptor_limit.rlim_cur, 65536U));
#endif
    for (long descriptor = 3; descriptor < maximum; ++descriptor)
        static_cast<void>(::close(static_cast<int>(descriptor)));
}

void terminate_group(pid_t process_group) noexcept {
    if (process_group <= 0) return;
    static_cast<void>(::kill(-process_group, SIGTERM));
    static_cast<void>(::kill(process_group, SIGTERM));
    // Give ordinary cleanup handlers a short chance, but never leave a failed worker running.
    timespec pause{0, 50'000'000};
    while (::nanosleep(&pause, &pause) != 0 && errno == EINTR) {}
    static_cast<void>(::kill(-process_group, SIGKILL));
    static_cast<void>(::kill(process_group, SIGKILL));
}

void reap_child(pid_t child) noexcept {
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
}

[[nodiscard]] bool valid_invocation(const std::filesystem::path& executable,
                                    std::span<const std::string> arguments,
                                    std::span<const std::uint8_t> input,
                                    const ProcessRunOptions& options) {
    if (executable.empty() || executable.native().find('\0') != std::string::npos ||
        input.size() > kProcessInputHardMaximumBytes || options.maximum_stdout_bytes == 0U ||
        options.maximum_stdout_bytes > kProcessOutputHardMaximumBytes ||
        options.maximum_stderr_bytes > kProcessOutputHardMaximumBytes ||
        (options.capture_standard_error && options.maximum_stderr_bytes == 0U) ||
        arguments.size() > kProcessArgumentCountHardMaximum ||
        options.timeout <= std::chrono::milliseconds::zero() || options.timeout > kProcessDeadlineHardMaximum) {
        return false;
    }
    if (options.resource_limits.has_value()) {
        const auto& limits = *options.resource_limits;
        if (limits.maximum_memory_bytes == 0U ||
            limits.maximum_memory_bytes > kWorkerMemoryLimitHardMaximumBytes ||
            limits.maximum_cpu_time <= std::chrono::seconds::zero() ||
            limits.maximum_cpu_time > kWorkerCpuTimeHardMaximum ||
            limits.maximum_file_size_bytes == 0U ||
            limits.maximum_file_size_bytes > kWorkerFileSizeLimitHardMaximumBytes ||
            limits.maximum_open_files < 3U ||
            limits.maximum_open_files > kWorkerOpenFileLimitHardMaximum) {
            return false;
        }
    }
    std::size_t total = executable.native().size();
    for (const auto& argument : arguments) {
        if (argument.find('\0') != std::string::npos || argument.size() > kProcessArgumentHardMaximumBytes ||
            argument.size() > kProcessArgumentHardMaximumBytes - total) {
            return false;
        }
        total += argument.size();
    }
    return total <= kProcessArgumentHardMaximumBytes;
}

[[nodiscard]] bool apply_resource_limit(int resource, std::uint64_t requested) noexcept {
    struct rlimit current {};
    if (::getrlimit(resource, &current) != 0) return false;
    if (requested > static_cast<std::uint64_t>(std::numeric_limits<rlim_t>::max())) return false;
    const auto requested_limit = static_cast<rlim_t>(requested);
    const rlim_t soft_limit = current.rlim_cur == RLIM_INFINITY
                                  ? requested_limit
                                  : std::min(current.rlim_cur, requested_limit);
    const rlim_t hard_limit = current.rlim_max == RLIM_INFINITY
                                  ? requested_limit
                                  : std::min(current.rlim_max, requested_limit);
    if (soft_limit > hard_limit) return false;
    const struct rlimit bounded{soft_limit, hard_limit};
    return ::setrlimit(resource, &bounded) == 0;
}

[[nodiscard]] bool apply_worker_resource_limits(const ProcessResourceLimits& limits) noexcept {
#if defined(RLIMIT_AS)
    constexpr int memory_resource = RLIMIT_AS;
#elif defined(RLIMIT_DATA)
    // Some POSIX platforms do not expose an address-space limit. RLIMIT_DATA still bounds the
    // process data segment and heap, but does not cover all memory mappings.
    constexpr int memory_resource = RLIMIT_DATA;
#else
    return false;
#endif
    if (!apply_resource_limit(memory_resource, limits.maximum_memory_bytes)) return false;
#if defined(RLIMIT_CPU)
    if (!apply_resource_limit(RLIMIT_CPU, static_cast<std::uint64_t>(limits.maximum_cpu_time.count()))) return false;
#else
    return false;
#endif
#if defined(RLIMIT_FSIZE)
    if (!apply_resource_limit(RLIMIT_FSIZE, limits.maximum_file_size_bytes)) return false;
#else
    return false;
#endif
#if defined(RLIMIT_NOFILE)
    if (!apply_resource_limit(RLIMIT_NOFILE, limits.maximum_open_files)) return false;
#else
    return false;
#endif
    return true;
}

} // namespace

OperationResult<ProcessRunResult> run_process_with_input(const std::filesystem::path& executable,
                                                          std::span<const std::string> arguments,
                                                          std::span<const std::uint8_t> request_bytes,
                                                          const ProcessRunOptions& options,
                                                          std::stop_token cancellation) {
    if (!valid_invocation(executable, arguments, request_bytes, options)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Process arguments, input/output bounds, or deadline are invalid."};
    }

    std::vector<std::string> owned_arguments;
    owned_arguments.reserve(arguments.size() + 1U);
    owned_arguments.push_back(executable.native());
    owned_arguments.insert(owned_arguments.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(owned_arguments.size() + 1U);
    for (auto& argument : owned_arguments) argv.push_back(argument.data());
    argv.push_back(nullptr);

    int input_sockets[2]{};
    int output_pipe[2]{};
    int error_pipe[2]{};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, input_sockets) != 0) {
        return process_error("Could not create the worker input channel.");
    }
    FileDescriptor parent_input(input_sockets[0]);
    FileDescriptor child_input(input_sockets[1]);
#if defined(SO_NOSIGPIPE)
    const int no_sigpipe = 1;
    if (::setsockopt(parent_input.get(), SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) != 0) {
        return process_error("Could not secure the worker input channel.");
    }
#endif
    if (::pipe(output_pipe) != 0) return process_error("Could not create the worker output channel.");
    FileDescriptor child_output(output_pipe[1]);
    FileDescriptor parent_output(output_pipe[0]);
    FileDescriptor child_error;
    FileDescriptor parent_error;
    if (options.capture_standard_error) {
        if (::pipe(error_pipe) != 0) return process_error("Could not create the worker error channel.");
        child_error.reset(error_pipe[1]);
        parent_error.reset(error_pipe[0]);
    }
    if (!set_close_on_exec(parent_input.get()) || !set_close_on_exec(child_input.get()) ||
        !set_close_on_exec(child_output.get()) || !set_close_on_exec(parent_output.get()) ||
        (options.capture_standard_error &&
         (!set_close_on_exec(child_error.get()) || !set_close_on_exec(parent_error.get())))) {
        return process_error("Could not secure worker communication handles.");
    }

    const auto deadline = std::chrono::steady_clock::now() + options.timeout;
    const pid_t child = ::fork();
    if (child < 0) return process_error("Could not start the selected worker.");
    if (child == 0) {
        static_cast<void>(::setpgid(0, 0));
        if (::dup2(child_input.get(), STDIN_FILENO) < 0 ||
            ::dup2(child_output.get(), STDOUT_FILENO) < 0 ||
            (options.capture_standard_error && ::dup2(child_error.get(), STDERR_FILENO) < 0)) {
            _exit(126);
        }
        static_cast<void>(::close(parent_input.get()));
        static_cast<void>(::close(child_input.get()));
        static_cast<void>(::close(parent_output.get()));
        static_cast<void>(::close(child_output.get()));
        if (options.capture_standard_error) {
            static_cast<void>(::close(parent_error.get()));
            static_cast<void>(::close(child_error.get()));
        }
        close_inherited_descriptors();
        if (options.resource_limits.has_value() &&
            !apply_worker_resource_limits(*options.resource_limits)) {
            _exit(126);
        }
        ::execv(executable.c_str(), argv.data());
        _exit(127);
    }

    static_cast<void>(::setpgid(child, child));
    child_input.reset();
    child_output.reset();
    child_error.reset();
    if (request_bytes.empty()) {
        parent_input.reset();
    } else if (!set_nonblocking(parent_input.get())) {
        terminate_group(child);
        reap_child(child);
        return process_error("Could not configure the worker input channel.");
    }
    if (!set_nonblocking(parent_output.get())) {
        terminate_group(child);
        reap_child(child);
        return process_error("Could not configure the worker output channel.");
    }
    if (options.capture_standard_error && !set_nonblocking(parent_error.get())) {
        terminate_group(child);
        reap_child(child);
        return process_error("Could not configure the worker error channel.");
    }

    ProcessRunResult result;
    result.standard_output.reserve(std::min<std::size_t>(options.maximum_stdout_bytes, 64U << 10U));
    if (options.capture_standard_error)
        result.standard_error.reserve(std::min<std::size_t>(options.maximum_stderr_bytes, 64U << 10U));
    std::array<char, 16U << 10U> buffer{};
    std::size_t input_offset = 0U;
    bool output_closed = false;
    bool error_closed = !options.capture_standard_error;
    bool child_exited = false;
    int child_status = 0;
    auto fail_and_reap = [&](OperationError error) -> OperationResult<ProcessRunResult> {
        parent_input.reset();
        parent_output.reset();
        parent_error.reset();
        terminate_group(child);
        if (!child_exited) reap_child(child);
        return error;
    };

    while (!output_closed || !error_closed || !child_exited) {
        if (cancellation.stop_requested()) {
            return fail_and_reap({OperationErrorCode::cancelled, "The selected worker was cancelled."});
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return fail_and_reap(process_error("The selected worker exceeded its execution deadline."));
        }

        std::array<pollfd, 3> descriptors{};
        nfds_t descriptor_count = 0U;
        const auto input_index = descriptor_count;
        if (parent_input.get() >= 0) {
            descriptors[descriptor_count++] = {parent_input.get(), POLLOUT | POLLHUP | POLLERR, 0};
        }
        const auto output_index = descriptor_count;
        if (!output_closed) descriptors[descriptor_count++] = {parent_output.get(), POLLIN | POLLHUP | POLLERR, 0};
        const auto error_index = descriptor_count;
        if (!error_closed) descriptors[descriptor_count++] = {parent_error.get(), POLLIN | POLLHUP | POLLERR, 0};
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        const int wait_ms = static_cast<int>(std::clamp<std::int64_t>(remaining.count(), 1, 25));
        const int poll_result = ::poll(descriptors.data(), descriptor_count, wait_ms);
        if (poll_result < 0 && errno != EINTR) {
            return fail_and_reap(process_error("Could not wait for worker communication."));
        }

        if (parent_input.get() >= 0 && poll_result > 0 &&
            (descriptors[input_index].revents & (POLLOUT | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if ((descriptors[input_index].revents & POLLNVAL) != 0) {
                return fail_and_reap(process_error("The worker input channel became invalid."));
            }
            const auto remaining_input = request_bytes.size() - input_offset;
            if (remaining_input == 0U) {
                static_cast<void>(::shutdown(parent_input.get(), SHUT_WR));
                parent_input.reset();
            } else {
                const auto amount = std::min<std::size_t>(remaining_input, buffer.size());
                int send_flags = 0;
#if defined(MSG_NOSIGNAL)
                send_flags |= MSG_NOSIGNAL;
#endif
                const auto written = ::send(parent_input.get(), request_bytes.data() + input_offset, amount, send_flags);
                if (written > 0) {
                    input_offset += static_cast<std::size_t>(written);
                    if (input_offset == request_bytes.size()) {
                        static_cast<void>(::shutdown(parent_input.get(), SHUT_WR));
                        parent_input.reset();
                    }
                } else if (written < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    return fail_and_reap(process_error("The worker exited before accepting its complete request."));
                }
            }
        }

        if (!output_closed && poll_result > 0 &&
            (descriptors[output_index].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if ((descriptors[output_index].revents & POLLNVAL) != 0) {
                return fail_and_reap(process_error("The worker output channel became invalid."));
            }
            for (;;) {
                const auto count = ::read(parent_output.get(), buffer.data(), buffer.size());
                if (count > 0) {
                    const auto byte_count = static_cast<std::size_t>(count);
                    if (byte_count > options.maximum_stdout_bytes - result.standard_output.size()) {
                        return fail_and_reap({OperationErrorCode::invalid_input,
                                              "Worker output exceeded its configured byte limit."});
                    }
                    result.standard_output.append(buffer.data(), byte_count);
                    continue;
                }
                if (count == 0) output_closed = true;
                else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    return fail_and_reap(process_error("Could not read worker output."));
                }
                break;
            }
            if (output_closed) parent_output.reset();
        }

        if (!error_closed && poll_result > 0 &&
            (descriptors[error_index].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) != 0) {
            if ((descriptors[error_index].revents & POLLNVAL) != 0) {
                return fail_and_reap(process_error("The worker error channel became invalid."));
            }
            for (;;) {
                const auto count = ::read(parent_error.get(), buffer.data(), buffer.size());
                if (count > 0) {
                    const auto byte_count = static_cast<std::size_t>(count);
                    const auto available = options.maximum_stderr_bytes - result.standard_error.size();
                    const auto retained = std::min(byte_count, available);
                    if (retained > 0U) result.standard_error.append(buffer.data(), retained);
                    if (retained < byte_count) result.standard_error_truncated = true;
                    continue;
                }
                if (count == 0) error_closed = true;
                else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    return fail_and_reap(process_error("Could not read worker diagnostics."));
                }
                break;
            }
            if (error_closed) parent_error.reset();
        }

        if (!child_exited) {
            siginfo_t child_info{};
            const auto wait_result = ::waitid(P_PID, static_cast<id_t>(child), &child_info,
                                              WEXITED | WNOHANG | WNOWAIT);
            if (wait_result == 0 && child_info.si_pid == child) {
                child_exited = true;
                // A one-shot worker owns its descendants. Stop any child that inherited the
                // communication descriptors so the pipes cannot remain open after the worker.
                static_cast<void>(::kill(-child, SIGTERM));
                static_cast<void>(::kill(-child, SIGKILL));
                while (::waitpid(child, &child_status, 0) < 0 && errno == EINTR) {}
                if (input_offset < request_bytes.size()) {
                    parent_input.reset();
                    return process_error("The worker exited before accepting its complete request.");
                }
            } else if (wait_result < 0 && errno != EINTR) {
                return fail_and_reap(process_error("Could not collect the worker process result."));
            }
        }
    }

    parent_input.reset();
    parent_output.reset();
    if (WIFEXITED(child_status)) result.exit_code = WEXITSTATUS(child_status);
    else if (WIFSIGNALED(child_status)) result.exit_code = 128 + WTERMSIG(child_status);
    else result.exit_code = 1;
    return result;
}

OperationResult<ProcessRunResult> run_process(const std::filesystem::path& executable,
                                              std::span<const std::string> arguments,
                                              const ProcessRunOptions& options,
                                              std::stop_token cancellation) {
    return run_process_with_input(executable, arguments, {}, options, cancellation);
}

OperationResult<std::filesystem::path> current_executable_path() {
#if defined(__APPLE__)
    std::uint32_t required_size = 0U;
    static_cast<void>(::_NSGetExecutablePath(nullptr, &required_size));
    if (required_size == 0U || required_size > (1U << 20U))
        return OperationError{OperationErrorCode::io_error, "Could not resolve the running executable path."};
    std::vector<char> path(required_size);
    if (::_NSGetExecutablePath(path.data(), &required_size) != 0)
        return OperationError{OperationErrorCode::io_error, "Could not resolve the running executable path."};
    std::error_code error;
    const auto canonical = std::filesystem::canonical(path.data(), error);
    if (error) return OperationError{OperationErrorCode::io_error, "Could not resolve the running executable path."};
    return canonical;
#else
    std::vector<char> path(4096U);
    const auto count = ::readlink("/proc/self/exe", path.data(), path.size() - 1U);
    if (count <= 0 || static_cast<std::size_t>(count) >= path.size() - 1U)
        return OperationError{OperationErrorCode::io_error, "Could not resolve the running executable path."};
    path[static_cast<std::size_t>(count)] = '\0';
    return std::filesystem::path(path.data());
#endif
}

} // namespace nudglet::platform
