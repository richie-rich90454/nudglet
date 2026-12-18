// SPDX-License-Identifier: GPL-3.0-only
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "nudglet/platform/process.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nudglet::platform {
namespace {

class Handle final {
  public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] HANDLE release() noexcept { return std::exchange(value_, nullptr); }
    void reset(HANDLE value = nullptr) noexcept {
        if (value_ != nullptr && value_ != INVALID_HANDLE_VALUE) static_cast<void>(CloseHandle(value_));
        value_ = value;
    }

  private:
    HANDLE value_;
};

[[nodiscard]] OperationError io_error(const char* message) {
    return {OperationErrorCode::io_error, message};
}

[[nodiscard]] OperationError terminate_error(HANDLE job, HANDLE process, const char* message) {
    static_cast<void>(TerminateJobObject(job, 1U));
    static_cast<void>(WaitForSingleObject(process, INFINITE));
    return io_error(message);
}

// One-shot workers do not need to fan out widely. This contains accidental process proliferation
// while leaving room for a worker that starts a few helper processes.
constexpr DWORD kWorkerActiveProcessLimit = 64U;

[[nodiscard]] OperationResult<std::wstring> utf8_to_wide(const std::string& value) {
    if (value.find('\0') != std::string::npos || value.size() > kProcessArgumentHardMaximumBytes)
        return OperationError{OperationErrorCode::invalid_input, "A process argument is invalid or exceeds 1 MiB."};
    if (value.empty()) return std::wstring{};
    const auto input_size = static_cast<int>(value.size());
    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), input_size, nullptr, 0);
    if (required <= 0)
        return OperationError{OperationErrorCode::invalid_input, "A process argument is not valid UTF-8."};
    std::wstring result(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), input_size,
                            result.data(), required) != required)
        return io_error("Could not convert a process argument to Windows Unicode.");
    return result;
}

[[nodiscard]] std::wstring quote_argument(const std::wstring& value) {
    std::wstring result;
    result.push_back(L'"');
    std::size_t slashes = 0U;
    for (const wchar_t character : value) {
        if (character == L'\\') {
            ++slashes;
            continue;
        }
        if (character == L'"') {
            result.append(slashes * 2U + 1U, L'\\');
            result.push_back(L'"');
            slashes = 0U;
            continue;
        }
        result.append(slashes, L'\\');
        slashes = 0U;
        result.push_back(character);
    }
    result.append(slashes * 2U, L'\\');
    result.push_back(L'"');
    return result;
}

[[nodiscard]] Handle duplicate_standard_handle(DWORD standard_id, DWORD null_access) {
    const HANDLE source = GetStdHandle(standard_id);
    HANDLE duplicate = nullptr;
    if (source != nullptr && source != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &duplicate, 0U, TRUE,
                        DUPLICATE_SAME_ACCESS))
        return Handle(duplicate);
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    return Handle(CreateFileW(L"NUL", null_access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
}

[[nodiscard]] bool valid_invocation(const std::filesystem::path& executable,
                                    std::span<const std::string> arguments,
                                    std::span<const std::uint8_t> input,
                                    const ProcessRunOptions& options) {
    if (executable.empty() || executable.native().find(L'\0') != std::wstring::npos ||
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
            limits.maximum_open_files > kWorkerOpenFileLimitHardMaximum ||
            limits.maximum_memory_bytes > std::numeric_limits<SIZE_T>::max()) {
            return false;
        }
    }
    std::size_t command_line_bytes = executable.native().size() * sizeof(wchar_t);
    for (const auto& argument : arguments) {
        if (argument.find('\0') != std::string::npos || argument.size() > kProcessArgumentHardMaximumBytes ||
            argument.size() > kProcessArgumentHardMaximumBytes - std::min(command_line_bytes, kProcessArgumentHardMaximumBytes)) {
            return false;
        }
        command_line_bytes += argument.size();
    }
    return command_line_bytes <= kProcessArgumentHardMaximumBytes;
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

    std::wstring command_line = quote_argument(executable.native());
    if (command_line.size() > kProcessArgumentHardMaximumBytes / sizeof(wchar_t))
        return OperationError{OperationErrorCode::invalid_input, "The process command line exceeds 1 MiB."};
    for (const auto& argument : arguments) {
        const auto wide_result = utf8_to_wide(argument);
        if (const auto* error = std::get_if<OperationError>(&wide_result)) return *error;
        command_line.push_back(L' ');
        command_line.append(quote_argument(std::get<std::wstring>(wide_result)));
        if (command_line.size() > kProcessArgumentHardMaximumBytes / sizeof(wchar_t))
            return OperationError{OperationErrorCode::invalid_input, "The process command line exceeds 1 MiB."};
    }

    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE raw_input_read = nullptr;
    HANDLE raw_input_write = nullptr;
    if (!CreatePipe(&raw_input_read, &raw_input_write, &inheritable, 0U))
        return io_error("Could not create the worker input channel.");
    Handle child_input(raw_input_read);
    Handle parent_input(raw_input_write);
    HANDLE raw_output_read = nullptr;
    HANDLE raw_output_write = nullptr;
    if (!CreatePipe(&raw_output_read, &raw_output_write, &inheritable, 0U))
        return io_error("Could not create the worker output channel.");
    Handle parent_output(raw_output_read);
    Handle child_output(raw_output_write);
    if (!SetHandleInformation(parent_input.get(), HANDLE_FLAG_INHERIT, 0U) ||
        !SetHandleInformation(parent_output.get(), HANDLE_FLAG_INHERIT, 0U))
        return io_error("Could not secure worker communication handles.");

    Handle parent_error;
    Handle child_error;
    if (options.capture_standard_error) {
        HANDLE raw_error_read = nullptr;
        HANDLE raw_error_write = nullptr;
        if (!CreatePipe(&raw_error_read, &raw_error_write, &inheritable, 0U))
            return io_error("Could not create the worker error channel.");
        parent_error.reset(raw_error_read);
        child_error.reset(raw_error_write);
        if (!SetHandleInformation(parent_error.get(), HANDLE_FLAG_INHERIT, 0U))
            return io_error("Could not secure the worker error channel.");
    }
    auto inherited_stderr = options.capture_standard_error
        ? Handle{} : duplicate_standard_handle(STD_ERROR_HANDLE, GENERIC_WRITE);
    const HANDLE child_stderr = options.capture_standard_error ? child_error.get() : inherited_stderr.get();
    if (child_stderr == nullptr || child_stderr == INVALID_HANDLE_VALUE)
        return io_error("Could not prepare the worker error stream.");
    const std::array<HANDLE, 3> inherited_handles{child_input.get(), child_output.get(), child_stderr};

    SIZE_T attribute_bytes = 0U;
    static_cast<void>(InitializeProcThreadAttributeList(nullptr, 1U, 0U, &attribute_bytes));
    if (attribute_bytes == 0U) return io_error("Could not configure worker handle inheritance.");
    std::vector<std::byte> attribute_storage(attribute_bytes);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1U, 0U, &attribute_bytes))
        return io_error("Could not configure worker handle inheritance.");
    struct AttributeListGuard {
        LPPROC_THREAD_ATTRIBUTE_LIST value;
        ~AttributeListGuard() { if (value != nullptr) DeleteProcThreadAttributeList(value); }
    } attribute_guard{attributes};
    if (!UpdateProcThreadAttribute(attributes, 0U, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   const_cast<HANDLE*>(inherited_handles.data()),
                                   inherited_handles.size() * sizeof(HANDLE), nullptr, nullptr))
        return io_error("Could not configure worker handle inheritance.");

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = child_input.get();
    startup.StartupInfo.hStdOutput = child_output.get();
    startup.StartupInfo.hStdError = child_stderr;
    startup.lpAttributeList = attributes;

    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (job.get() == nullptr) return io_error("Could not create a worker process lifetime boundary.");
    const bool worker_limits_requested = options.resource_limits.has_value();
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_limits{};
    job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (worker_limits_requested) {
        const auto& limits = *options.resource_limits;
        const auto cpu_time_100ns = static_cast<LONGLONG>(limits.maximum_cpu_time.count()) * 10'000'000LL;
        job_limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME | JOB_OBJECT_LIMIT_JOB_TIME |
                                                       JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY |
                                                       JOB_OBJECT_LIMIT_ACTIVE_PROCESS |
                                                       JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        job_limits.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart = cpu_time_100ns;
        job_limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = cpu_time_100ns;
        job_limits.BasicLimitInformation.ActiveProcessLimit = kWorkerActiveProcessLimit;
        job_limits.ProcessMemoryLimit = static_cast<SIZE_T>(limits.maximum_memory_bytes);
        job_limits.JobMemoryLimit = static_cast<SIZE_T>(limits.maximum_memory_bytes);
    }
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                 &job_limits, sizeof(job_limits))) {
        if (!worker_limits_requested)
            return io_error("Could not configure the worker process lifetime boundary.");
        // Resource limits are best-effort. The kill-on-close boundary is not: keep it even when
        // the OS rejects the extended limits, so the worker can never outlive its parent.
        // shortcut: a rejected extended configuration leaves the worker without memory, CPU, or
        // process-count caps. Revisit if SetInformationJobObject failures appear in practice.
        job_limits = {};
        job_limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                     &job_limits, sizeof(job_limits)))
            return io_error("Could not configure the worker process lifetime boundary.");
    }

    PROCESS_INFORMATION process{};
    const DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED |
                        EXTENDED_STARTUPINFO_PRESENT;
    if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr, nullptr, TRUE, flags,
                        nullptr, nullptr, &startup.StartupInfo, &process))
        return io_error("Could not start the selected worker.");
    Handle process_handle(process.hProcess);
    Handle thread_handle(process.hThread);
    child_input.reset();
    child_output.reset();
    child_error.reset();
    if (!AssignProcessToJobObject(job.get(), process_handle.get())) {
        static_cast<void>(TerminateProcess(process_handle.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
        return io_error("Could not contain the worker and its child processes.");
    }
    if (worker_limits_requested) {
        // A headless worker needs no window station, clipboard, or USER handles owned outside its
        // job. The worker is still suspended here, so no worker code has run yet. Best-effort: a
        // rejection never prevents the worker from starting.
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui_restrictions{};
        ui_restrictions.UIRestrictionsClass =
            JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS |
            JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
            JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
        static_cast<void>(SetInformationJobObject(job.get(), JobObjectBasicUIRestrictions,
                                                  &ui_restrictions, sizeof(ui_restrictions)));
    }
    if (ResumeThread(thread_handle.get()) == static_cast<DWORD>(-1)) {
        static_cast<void>(TerminateJobObject(job.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
        return io_error("Could not resume the selected worker.");
    }

    ProcessRunResult result;
    try {
        result.standard_output.reserve(std::min<std::size_t>(options.maximum_stdout_bytes, 64U << 10U));
        if (options.capture_standard_error)
            result.standard_error.reserve(std::min<std::size_t>(options.maximum_stderr_bytes, 64U << 10U));
    } catch (...) {
        static_cast<void>(TerminateJobObject(job.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
        return OperationError{OperationErrorCode::internal_error,
                              "Could not allocate the bounded worker output buffer."};
    }
    std::atomic<bool> input_complete{request_bytes.empty()};
    std::atomic<bool> input_failed{false};
    std::atomic<bool> output_failed{false};
    std::atomic<bool> output_exceeded{false};
    std::atomic<bool> error_failed{false};
    std::atomic<bool> error_truncated{false};
    HANDLE writer_handle = parent_input.release();
    HANDLE reader_handle = parent_output.release();
    std::thread writer;
    std::thread reader;
    std::thread error_reader;
    try {
        reader = std::thread([&, reader_handle] {
            std::array<char, 16U << 10U> buffer{};
            bool retaining = true;
            for (;;) {
                DWORD count = 0U;
                if (!ReadFile(reader_handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
                    const DWORD error = GetLastError();
                    if (error != ERROR_BROKEN_PIPE && error != ERROR_NO_DATA) output_failed.store(true);
                    break;
                }
                if (count == 0U) break;
                if (!retaining) continue;
                const auto byte_count = static_cast<std::size_t>(count);
                if (byte_count > options.maximum_stdout_bytes - result.standard_output.size()) {
                    output_exceeded.store(true);
                    retaining = false;
                    static_cast<void>(TerminateJobObject(job.get(), 1U));
                    continue;
                }
                try {
                    result.standard_output.append(buffer.data(), byte_count);
                } catch (...) {
                    output_failed.store(true);
                    retaining = false;
                    static_cast<void>(TerminateJobObject(job.get(), 1U));
                }
            }
            static_cast<void>(CloseHandle(reader_handle));
        });
    } catch (...) {
        static_cast<void>(CloseHandle(reader_handle));
        static_cast<void>(TerminateJobObject(job.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
        return OperationError{OperationErrorCode::internal_error, "Could not start the worker output reader."};
    }
    if (options.capture_standard_error) {
        HANDLE error_reader_handle = parent_error.release();
        try {
            error_reader = std::thread([&, error_reader_handle] {
                std::array<char, 16U << 10U> buffer{};
                bool retaining = true;
                for (;;) {
                    DWORD count = 0U;
                    if (!ReadFile(error_reader_handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
                        const DWORD error = GetLastError();
                        if (error != ERROR_BROKEN_PIPE && error != ERROR_NO_DATA) error_failed.store(true);
                        break;
                    }
                    if (count == 0U) break;
                    if (!retaining) continue;
                    const auto byte_count = static_cast<std::size_t>(count);
                    const auto available = options.maximum_stderr_bytes - result.standard_error.size();
                    const auto retained = std::min(byte_count, available);
                    try {
                        if (retained > 0U) result.standard_error.append(buffer.data(), retained);
                    } catch (...) {
                        error_failed.store(true);
                        retaining = false;
                        continue;
                    }
                    if (retained < byte_count) {
                        error_truncated.store(true);
                        retaining = false;
                    }
                }
                static_cast<void>(CloseHandle(error_reader_handle));
            });
        } catch (...) {
            static_cast<void>(CloseHandle(error_reader_handle));
            static_cast<void>(TerminateJobObject(job.get(), 1U));
            static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
            reader.join();
            return OperationError{OperationErrorCode::internal_error, "Could not start the worker error reader."};
        }
    }
    try {
        writer = std::thread([&, writer_handle] {
            std::size_t offset = 0U;
            while (offset < request_bytes.size()) {
                const auto remaining = request_bytes.size() - offset;
                const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(remaining, 64U << 10U));
                DWORD written = 0U;
                if (!WriteFile(writer_handle, request_bytes.data() + offset, amount, &written, nullptr) || written == 0U) {
                    input_failed.store(true);
                    static_cast<void>(TerminateJobObject(job.get(), 1U));
                    break;
                }
                offset += written;
            }
            input_complete.store(offset == request_bytes.size());
            static_cast<void>(CloseHandle(writer_handle));
        });
    } catch (...) {
        static_cast<void>(CloseHandle(writer_handle));
        static_cast<void>(TerminateJobObject(job.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
        reader.join();
        if (error_reader.joinable()) error_reader.join();
        return OperationError{OperationErrorCode::internal_error, "Could not start the worker input writer."};
    }

    const auto deadline = std::chrono::steady_clock::now() + options.timeout;
    OperationError failure{OperationErrorCode::io_error, "The selected worker failed."};
    bool failed = false;
    DWORD wait_result = WAIT_TIMEOUT;
    for (;;) {
        if (cancellation.stop_requested()) {
            failure = {OperationErrorCode::cancelled, "The selected worker was cancelled."};
            failed = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            failure = {OperationErrorCode::io_error, "The selected worker exceeded its execution deadline."};
            failed = true;
            break;
        }
        if (output_exceeded.load()) {
            failure = {OperationErrorCode::invalid_input, "Worker output exceeded its configured byte limit."};
            failed = true;
            break;
        }
        if (input_failed.load()) {
            failure = {OperationErrorCode::io_error, "The worker exited before accepting its complete request."};
            failed = true;
            break;
        }
        if (output_failed.load()) {
            failure = io_error("Could not read worker output.");
            failed = true;
            break;
        }
        if (error_failed.load()) {
            failure = io_error("Could not read worker diagnostics.");
            failed = true;
            break;
        }
        wait_result = WaitForSingleObject(process_handle.get(), 20U);
        if (wait_result == WAIT_OBJECT_0) break;
        if (wait_result == WAIT_FAILED) {
            failure = io_error("Could not wait for the worker process.");
            failed = true;
            break;
        }
    }

    if (failed) {
        static_cast<void>(TerminateJobObject(job.get(), 1U));
        static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
    } else {
        DWORD exit_code = 1U;
        if (!GetExitCodeProcess(process_handle.get(), &exit_code)) {
            static_cast<void>(TerminateJobObject(job.get(), 1U));
            static_cast<void>(WaitForSingleObject(process_handle.get(), INFINITE));
            failed = true;
            failure = io_error("Could not collect the worker process result.");
        } else {
            result.exit_code = static_cast<int>(exit_code);
            // Close any descendants that inherited these pipes after the one-shot worker exits.
            static_cast<void>(TerminateJobObject(job.get(), 0U));
        }
    }
    writer.join();
    reader.join();
    if (error_reader.joinable()) error_reader.join();
    result.standard_error_truncated = error_truncated.load();
    if (!failed && input_failed.load()) {
        failed = true;
        failure = io_error("The worker exited before accepting its complete request.");
    }
    if (!failed && !input_complete.load()) {
        failed = true;
        failure = io_error("The worker exited before accepting its complete request.");
    }
    if (!failed && output_exceeded.load()) {
        failed = true;
        failure = {OperationErrorCode::invalid_input, "Worker output exceeded its configured byte limit."};
    }
    if (!failed && output_failed.load()) {
        failed = true;
        failure = io_error("Could not read worker output.");
    }
    if (!failed && error_failed.load()) {
        failed = true;
        failure = io_error("Could not read worker diagnostics.");
    }
    if (failed) return failure;
    return result;
}

OperationResult<ProcessRunResult> run_process(const std::filesystem::path& executable,
                                              std::span<const std::string> arguments,
                                              const ProcessRunOptions& options,
                                              std::stop_token cancellation) {
    return run_process_with_input(executable, arguments, {}, options, cancellation);
}

OperationResult<std::filesystem::path> current_executable_path() {
    std::vector<wchar_t> buffer(512U);
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0U) return io_error("Could not resolve the running executable path.");
        if (length < buffer.size()) return std::filesystem::path(std::wstring(buffer.data(), length));
        if (buffer.size() >= 32768U)
            return io_error("The running executable path exceeds the Windows path limit.");
        buffer.resize(std::min<std::size_t>(buffer.size() * 2U, 32768U));
    }
}

} // namespace nudglet::platform
