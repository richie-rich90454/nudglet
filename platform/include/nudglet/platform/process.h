// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::platform {

inline constexpr std::size_t kProcessOutputHardMaximumBytes = 64U << 20U;
inline constexpr std::size_t kProcessInputHardMaximumBytes = 2U << 20U;
inline constexpr std::size_t kProcessArgumentHardMaximumBytes = 1U << 20U;
inline constexpr std::size_t kProcessArgumentCountHardMaximum = 4096U;
inline constexpr std::chrono::milliseconds kProcessDeadlineHardMaximum{10 * 60 * 1000};
inline constexpr std::uint64_t kWorkerMemoryLimitHardMaximumBytes = 8ULL << 30U;
inline constexpr std::uint64_t kWorkerFileSizeLimitHardMaximumBytes = 4ULL << 30U;
inline constexpr std::uint32_t kWorkerOpenFileLimitHardMaximum = 4096U;
inline constexpr std::chrono::seconds kWorkerCpuTimeHardMaximum{600};

// Best-effort native limits applied to a worker process tree. POSIX applies these through
// setrlimit and closes inherited descriptors before exec; Windows applies them through a Job
// Object, which also caps the tree at a fixed active-process count and blocks desktop interaction.
// File-size and descriptor-count limits are not exposed by the Windows Job Object API.
struct ProcessResourceLimits {
    std::uint64_t maximum_memory_bytes{2ULL << 30U};
    std::chrono::seconds maximum_cpu_time{120};
    std::uint64_t maximum_file_size_bytes{1ULL << 30U};
    std::uint32_t maximum_open_files{256U};
};

struct ProcessRunOptions {
    std::size_t maximum_stdout_bytes{8U << 20U};
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    bool capture_standard_error{};
    std::size_t maximum_stderr_bytes{1U << 20U};
    // Ordinary process invocations leave native resource limits unset. run_worker_request fills
    // this with bounded worker defaults unless a caller supplies explicit limits.
    std::optional<ProcessResourceLimits> resource_limits;
};

struct ProcessRunResult {
    int exit_code{};
    std::string standard_output;
    std::string standard_error;
    bool standard_error_truncated{};
};

// Starts a program directly with a separate argument vector. No shell parsing, expansion, or
// interpolation is performed. Standard input is closed immediately, and captured stdout is bounded.
// Standard error is inherited by default; when requested, it is captured separately and truncated
// at maximum_stderr_bytes while the child pipe continues to drain. A requested resource limit is
// enforced using native process controls where the platform supports it; this is not a complete
// operating-system sandbox.
[[nodiscard]] OperationResult<ProcessRunResult>
run_process(const std::filesystem::path& executable, std::span<const std::string> arguments,
            const ProcessRunOptions& options = {}, std::stop_token cancellation = {});

// Starts a one-shot worker with separate argv and bounded binary stdin/stdout. Input is written
// while stdout is drained, so a worker may produce output before consuming its complete request.
// The worker receives EOF after request_bytes are delivered. Cancellation, I/O failure, output
// overflow, or deadline expiry terminates the whole child process group/job and reaps it.
[[nodiscard]] OperationResult<ProcessRunResult>
run_process_with_input(const std::filesystem::path& executable,
                       std::span<const std::string> arguments,
                       std::span<const std::uint8_t> request_bytes,
                       const ProcessRunOptions& options = {}, std::stop_token cancellation = {});

// Resolves the running application executable for sibling-process lookup without consulting PATH.
[[nodiscard]] OperationResult<std::filesystem::path> current_executable_path();

} // namespace nudglet::platform
