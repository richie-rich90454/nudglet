// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/process.h"
#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_protocol.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/resource.h>
#endif

namespace {

using namespace std::chrono_literals;

int worker_mode(int argc, char** argv) {
    if (argc < 2) return -1;
    const std::string mode(argv[1]);
    if (mode == "--worker-argv-check") {
        return argc == 4 && std::string(argv[2]) == "two words" &&
                       std::string(argv[3]) == "literal;$(no-shell)" ? 0 : 31;
    }
    if (mode == "--worker-concurrent-echo") {
        constexpr std::size_t prefix_size = 512U << 10U;
        std::array<char, 16U << 10U> block{};
        block.fill('P');
        for (std::size_t remaining = prefix_size; remaining > 0U;) {
            const auto amount = std::min(remaining, block.size());
            std::cout.write(block.data(), static_cast<std::streamsize>(amount));
            if (!std::cout) return 32;
            remaining -= amount;
        }
        std::cout.flush();
        std::array<char, 8U << 10U> input{};
        for (;;) {
            std::cin.read(input.data(), static_cast<std::streamsize>(input.size()));
            const auto count = std::cin.gcount();
            if (count > 0) {
                std::cout.write(input.data(), count);
                if (!std::cout) return 33;
            }
            if (std::cin.eof()) break;
            if (!std::cin) return 34;
        }
        std::cout.flush();
        return std::cout ? 0 : 35;
    }
    if (mode == "--worker-early-exit") return 37;
    if (mode == "--worker-stderr") {
        std::cout << "{\"status\":\"ok\"}\n";
        std::cerr << "fixture diagnostic";
        return std::cout && std::cerr ? 0 : 38;
    }
    if (mode == "--worker-stderr-overflow") {
        std::cout << "stdout remains separate\n";
        std::array<char, 16U << 10U> block{};
        block.fill('E');
        std::cerr.write(block.data(), static_cast<std::streamsize>(block.size()));
        return std::cout && std::cerr ? 0 : 39;
    }
    if (mode == "--worker-sleep") {
        std::this_thread::sleep_for(10s);
        return 0;
    }
    if (mode == "--worker-overflow") {
        std::array<char, 16U << 10U> block{};
        block.fill('O');
        for (int index = 0; index < 64; ++index) {
            std::cout.write(block.data(), static_cast<std::streamsize>(block.size()));
            std::cout.flush();
            if (!std::cout) return 0;
        }
        return 0;
    }
    if (mode == "--worker-protocol-success" || mode == "--worker-protocol-nonzero" ||
        mode == "--worker-protocol-resource-limits") {
        std::vector<std::uint8_t> request_bytes;
        std::array<char, 16U << 10U> block{};
        for (;;) {
            std::cin.read(block.data(), static_cast<std::streamsize>(block.size()));
            const auto count = std::cin.gcount();
            if (count > 0) {
                const auto amount = static_cast<std::size_t>(count);
                if (amount > nudglet::platform::kProcessInputHardMaximumBytes - request_bytes.size()) return 43;
                const auto* first = reinterpret_cast<const std::uint8_t*>(block.data());
                request_bytes.insert(request_bytes.end(), first, first + amount);
            }
            if (std::cin.eof()) break;
            if (!std::cin) return 44;
        }

        nudglet::workers::WorkerFrameDecoder decoder;
        const auto decoded = decoder.feed(request_bytes);
        const auto* messages = std::get_if<std::vector<nudglet::workers::WorkerMessage>>(&decoded);
        if (messages == nullptr || decoder.buffered_bytes() != 0U || messages->size() != 2U ||
            (*messages)[0].type != nudglet::workers::WorkerMessageType::hello ||
            (*messages)[1].type != nudglet::workers::WorkerMessageType::request ||
            (*messages)[0].request_id != (*messages)[1].request_id) {
            return 45;
        }

        std::vector<std::uint8_t> response_bytes;
        const auto append = [&response_bytes](nudglet::workers::WorkerMessage message) {
            const auto encoded = nudglet::workers::encode_worker_frame(message);
            const auto* frame = std::get_if<std::vector<std::uint8_t>>(&encoded);
            if (frame == nullptr) return false;
            response_bytes.insert(response_bytes.end(), frame->begin(), frame->end());
            return true;
        };
        const auto& request_id = (*messages)[1].request_id;
        std::string result_payload = "{\"status\":\"ok\"}";
        if (mode == "--worker-protocol-resource-limits") {
#if defined(_WIN32)
            BOOL in_job = FALSE;
            if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) || !in_job) return 49;
            result_payload = "{\"limits\":\"job\"}";
#else
            struct rlimit address_space {};
            struct rlimit cpu_time {};
            struct rlimit file_size {};
            struct rlimit open_files {};
#if defined(RLIMIT_AS)
            constexpr int memory_resource = RLIMIT_AS;
#else
            constexpr int memory_resource = RLIMIT_DATA;
#endif
            if (::getrlimit(memory_resource, &address_space) != 0 || ::getrlimit(RLIMIT_CPU, &cpu_time) != 0 ||
                ::getrlimit(RLIMIT_FSIZE, &file_size) != 0 || ::getrlimit(RLIMIT_NOFILE, &open_files) != 0 ||
                address_space.rlim_cur > static_cast<rlim_t>(2ULL << 30U) ||
                cpu_time.rlim_cur > static_cast<rlim_t>(15U) ||
                file_size.rlim_cur > static_cast<rlim_t>(1ULL << 30U) ||
                open_files.rlim_cur > static_cast<rlim_t>(256U)) return 49;
            result_payload = "{\"limits\":\"rlimit\"}";
#endif
        }
        if (!append({nudglet::workers::kWorkerProtocolVersion, nudglet::workers::WorkerMessageType::hello,
                     request_id, "{\"worker\":\"fixture\"}"}) ||
            !append({nudglet::workers::kWorkerProtocolVersion, nudglet::workers::WorkerMessageType::progress,
                     request_id, "{\"percent\":100}"}) ||
            !append({nudglet::workers::kWorkerProtocolVersion, nudglet::workers::WorkerMessageType::result,
                     request_id, result_payload})) {
            return 46;
        }
        std::cout.write(reinterpret_cast<const char*>(response_bytes.data()),
                        static_cast<std::streamsize>(response_bytes.size()));
        std::cout.flush();
        if (!std::cout) return 47;
        return mode == "--worker-protocol-nonzero" ? 48 : 0;
    }
    return -1;
}

bool expect(bool condition, const char* message) {
    if (!condition) std::cerr << "worker process exchange test failed: " << message << '\n';
    return condition;
}

template <typename T> bool is_error(const nudglet::OperationResult<T>& result, nudglet::OperationErrorCode expected) {
    const auto* error = std::get_if<nudglet::OperationError>(&result);
    return error != nullptr && error->code == expected;
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    static_cast<void>(::_setmode(::_fileno(stdin), _O_BINARY));
    static_cast<void>(::_setmode(::_fileno(stdout), _O_BINARY));
#endif
    const int helper_result = worker_mode(argc, argv);
    if (helper_result >= 0) return helper_result;

    using namespace nudglet;
    using namespace nudglet::platform;
    const auto executable_result = current_executable_path();
    if (!expect(std::holds_alternative<std::filesystem::path>(executable_result),
                "resolve test executable")) return 1;
    const auto& executable = std::get<std::filesystem::path>(executable_result);
    ProcessRunOptions options;
    options.timeout = 15s;

    {
        const std::vector<std::string> arguments{"--worker-argv-check", "two words", "literal;$(no-shell)"};
        const auto result = run_process_with_input(executable, arguments, {}, options);
        if (!expect(std::holds_alternative<ProcessRunResult>(result) &&
                        std::get<ProcessRunResult>(result).exit_code == 0,
                    "keep argv separate without shell interpretation")) return 2;
    }
    {
        ProcessRunOptions capture_options = options;
        capture_options.capture_standard_error = true;
        capture_options.maximum_stdout_bytes = 1024U;
        capture_options.maximum_stderr_bytes = 1024U;
        const std::vector<std::string> arguments{"--worker-stderr"};
        const auto result = run_process_with_input(executable, arguments, {}, capture_options);
        if (!expect(std::holds_alternative<ProcessRunResult>(result),
                    "capture standard error separately from standard output")) return 15;
        const auto& captured = std::get<ProcessRunResult>(result);
        if (!expect(captured.standard_output == "{\"status\":\"ok\"}\n" &&
                        captured.standard_error == "fixture diagnostic" && !captured.standard_error_truncated,
                    "preserve independent process output streams")) return 16;

        capture_options.maximum_stderr_bytes = 100U;
        const std::vector<std::string> overflow_arguments{"--worker-stderr-overflow"};
        const auto overflow = run_process_with_input(executable, overflow_arguments, {}, capture_options);
        if (!expect(std::holds_alternative<ProcessRunResult>(overflow),
                    "drain standard error after its capture bound")) return 17;
        const auto& bounded = std::get<ProcessRunResult>(overflow);
        if (!expect(bounded.standard_output == "stdout remains separate\n" &&
                        bounded.standard_error.size() == 100U && bounded.standard_error_truncated,
                    "bound captured diagnostics without blocking the child")) return 18;
    }
    {
        std::vector<std::uint8_t> request(1U << 20U);
        for (std::size_t index = 0; index < request.size(); ++index)
            request[index] = static_cast<std::uint8_t>((index * 37U) & 0xffU);
        const std::vector<std::string> arguments{"--worker-concurrent-echo"};
        options.maximum_stdout_bytes = (2U << 20U);
        const auto result = run_process_with_input(executable, arguments, request, options);
        if (!expect(std::holds_alternative<ProcessRunResult>(result),
                    "simultaneously send a bounded request and drain early stdout")) return 3;
        const auto& output = std::get<ProcessRunResult>(result).standard_output;
        constexpr std::size_t prefix_size = 512U << 10U;
        if (!expect(output.size() == prefix_size + request.size(), "capture complete worker response")) return 4;
        if (!expect(output.compare(0U, prefix_size, std::string(prefix_size, 'P')) == 0,
                    "preserve stdout produced before request consumption")) return 5;
        if (!expect(std::equal(request.begin(), request.end(),
                               reinterpret_cast<const std::uint8_t*>(output.data() + prefix_size)),
                    "preserve binary request bytes")) return 6;
    }
    {
        std::vector<std::uint8_t> request(kProcessInputHardMaximumBytes, 0x41U);
        const std::vector<std::string> arguments{"--worker-early-exit"};
        const auto result = run_process_with_input(executable, arguments, request, options);
        if (!expect(is_error(result, OperationErrorCode::io_error), "detect worker early exit during input")) return 7;
    }
    {
        const std::vector<std::string> arguments{"--worker-overflow"};
        options.maximum_stdout_bytes = 1024U;
        const auto result = run_process_with_input(executable, arguments, {}, options);
        if (!expect(is_error(result, OperationErrorCode::invalid_input), "enforce captured stdout bound")) return 8;
    }
    {
        const std::vector<std::string> arguments{"--worker-sleep"};
        options.maximum_stdout_bytes = 1024U;
        options.timeout = 100ms;
        const auto result = run_process_with_input(executable, arguments, {}, options);
        const auto* error = std::get_if<OperationError>(&result);
        if (!expect(error != nullptr && error->code == OperationErrorCode::io_error &&
                        error->message.find("deadline") != std::string::npos,
                    "enforce bounded execution deadline")) return 9;
    }
    {
        std::stop_source cancellation;
        std::thread requester([&cancellation] {
            std::this_thread::sleep_for(100ms);
            cancellation.request_stop();
        });
        const std::vector<std::string> arguments{"--worker-sleep"};
        options.timeout = 15s;
        const auto result = run_process_with_input(executable, arguments, {}, options, cancellation.get_token());
        requester.join();
        if (!expect(is_error(result, OperationErrorCode::cancelled), "terminate and reap on cancellation")) return 10;
    }
    {
        const std::vector<std::string> arguments{"--worker-concurrent-echo"};
        options.maximum_stdout_bytes = 512U << 10U;
        const auto result = run_process_with_input(executable, arguments, {}, options);
        if (!expect(std::holds_alternative<ProcessRunResult>(result) &&
                        std::get<ProcessRunResult>(result).standard_output.size() == (512U << 10U),
                    "deliver EOF for an empty request and drain output")) return 11;
    }
    {
        const std::vector<std::string> arguments{"--worker-protocol-success"};
        const auto response = run_worker_request(executable, arguments, "process-job", "{\"operation\":\"inspect\"}",
                                                 options);
        const auto* value = std::get_if<workers::WorkerExchangeResponse>(&response);
        if (!expect(value != nullptr, "run a versioned worker request through the process adapter")) return 12;
        if (!expect(value->terminal_type == workers::WorkerMessageType::result &&
                        value->terminal_payload_json == "{\"status\":\"ok\"}" &&
                        value->progress_payloads_json.size() == 1U &&
                        value->progress_payloads_json[0] == "{\"percent\":100}",
                    "validate and return progress and terminal worker payloads")) return 13;
    }
    {
        const std::vector<std::string> arguments{"--worker-protocol-nonzero"};
        const auto response = run_worker_request(executable, arguments, "process-job", "{\"operation\":\"inspect\"}",
                                                 options);
        if (!expect(is_error(response, OperationErrorCode::io_error),
                    "reject a successful worker result when the process exits unsuccessfully")) return 14;
    }
    {
        const std::vector<std::string> arguments{"--worker-protocol-resource-limits"};
        options.timeout = 15s;
        const auto response = run_worker_request(executable, arguments, "resource-job", "{}", options);
        const auto* value = std::get_if<workers::WorkerExchangeResponse>(&response);
        if (!expect(value != nullptr && value->terminal_type == workers::WorkerMessageType::result,
                    "launch workers with platform resource limits")) return 19;
#if defined(_WIN32)
        if (!expect(value->terminal_payload_json == "{\"limits\":\"job\"}",
                    "place the child worker in a resource-limited job object")) return 20;
#else
        if (!expect(value->terminal_payload_json == "{\"limits\":\"rlimit\"}",
                    "apply memory, CPU, file-size, and descriptor rlimits before exec")) return 20;
#endif
    }
    return 0;
}
