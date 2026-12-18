// SPDX-License-Identifier: GPL-3.0-only
#include "audio_transcriber_command.h"

#include "nudglet/diagnostics/whisper_cpp_audio_transcription_provider.h"

#include <CLI/CLI.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#if defined(_WIN32)
#include <io.h>
#include <sys/stat.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using namespace nudglet::diagnostics;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<std::string> read_audio_file(const std::filesystem::path& path,
                                                          std::size_t maximum_bytes) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool valid_handle = GetFileType(handle) == FILE_TYPE_DISK &&
                              GetFileInformationByHandle(handle, &info) != 0 &&
                              (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                              GetFileSizeEx(handle, &size) != 0 && size.QuadPart > 0 &&
                              static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid_handle) {
        CloseHandle(handle);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(handle);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read_count = 0U;
        if (ReadFile(handle, bytes.data() + offset, count, &read_count, nullptr) == 0 || read_count == 0U) {
            CloseHandle(handle);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    DWORD trailing_count = 0U;
    const bool no_growth = ReadFile(handle, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    CloseHandle(handle);
    return no_growth ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        return std::nullopt;
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uint64_t>(info.st_size) > maximum_bytes) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(info.st_size));
    } catch (...) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto read_count = ::read(descriptor, bytes.data() + offset, count);
        if (read_count < 0 && errno == EINTR) {
            continue;
        }
        if (read_count <= 0) {
            ::close(descriptor);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after_read {};
    const bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after_read) == 0 &&
                           after_read.st_size == info.st_size && after_read.st_ino == info.st_ino &&
                           after_read.st_dev == info.st_dev;
    ::close(descriptor);
    return unchanged ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#endif
}

[[nodiscard]] bool write_new_output(const std::filesystem::path& path, std::string_view content) {
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    bool success = GetFileType(handle) == FILE_TYPE_DISK &&
                   GetFileInformationByHandle(handle, &info) != 0 &&
                   (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U;
    std::size_t offset = 0U;
    while (success && offset < content.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, 1U << 20U));
        DWORD written = 0U;
        success = WriteFile(handle, content.data() + offset, count, &written, nullptr) != 0 && written > 0U;
        offset += static_cast<std::size_t>(written);
    }
    success = success && FlushFileBuffers(handle) != 0;
    LARGE_INTEGER beginning{};
    success = success && SetFilePointerEx(handle, beginning, nullptr, FILE_BEGIN) != 0;
    offset = 0U;
    std::array<char, 1U << 20U> verification{};
    while (success && offset < content.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, verification.size()));
        DWORD read_count = 0U;
        success = ReadFile(handle, verification.data(), count, &read_count, nullptr) != 0 && read_count == count &&
                  std::memcmp(verification.data(), content.data() + offset, count) == 0;
        offset += static_cast<std::size_t>(read_count);
    }
    LARGE_INTEGER persisted_size{};
    char trailing{};
    DWORD trailing_count = 0U;
    success = success && GetFileSizeEx(handle, &persisted_size) != 0 &&
              persisted_size.QuadPart == static_cast<LONGLONG>(content.size()) &&
              ReadFile(handle, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(handle);
    return success;
#else
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
        return false;
    }
    struct stat info {};
    bool success = ::fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == 0;
    std::size_t offset = 0U;
    while (success && offset < content.size()) {
        const auto remaining = content.size() - offset;
        const auto chunk = std::min<std::size_t>(remaining, 1U << 20U);
        const auto written = ::write(descriptor, content.data() + offset, chunk);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            success = false;
            break;
        }
        if (written == 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (success) {
        success = ::fsync(descriptor) == 0 && ::lseek(descriptor, 0, SEEK_SET) == 0;
    }
    offset = 0U;
    std::array<char, 1U << 20U> verification{};
    while (success && offset < content.size()) {
        const auto count = std::min<std::size_t>(content.size() - offset, verification.size());
        const auto read_count = ::read(descriptor, verification.data(), count);
        if (read_count < 0 && errno == EINTR) {
            continue;
        }
        success = read_count == static_cast<ssize_t>(count) &&
                  std::memcmp(verification.data(), content.data() + offset, count) == 0;
        if (read_count > 0) {
            offset += static_cast<std::size_t>(read_count);
        }
    }
    struct stat persisted_info {};
    char trailing{};
    ssize_t trailing_count = 0;
    if (success) {
        do {
            trailing_count = ::read(descriptor, &trailing, 1U);
        } while (trailing_count < 0 && errno == EINTR);
        success = trailing_count == 0 && ::fstat(descriptor, &persisted_info) == 0 &&
                  S_ISREG(persisted_info.st_mode) && persisted_info.st_size == static_cast<off_t>(content.size()) &&
                  persisted_info.st_ino == info.st_ino && persisted_info.st_dev == info.st_dev;
    }
    if (::close(descriptor) != 0) {
        success = false;
    }
    return success;
#endif
}

[[nodiscard]] std::optional<AudioTranscriptionOutputFormat> parse_format(std::string_view value) {
    if (value == "text") {
        return AudioTranscriptionOutputFormat::plain_text;
    }
    if (value == "srt") {
        return AudioTranscriptionOutputFormat::srt;
    }
    if (value == "vtt") {
        return AudioTranscriptionOutputFormat::webvtt;
    }
    if (value == "json") {
        return AudioTranscriptionOutputFormat::searchable_json;
    }
    return std::nullopt;
}

void print_failure(const nudglet::OperationError& error, int& exit_code) {
    std::cerr << "Audio transcription failed (" << nudglet::to_string(error.code) << "): "
              << error.message << '\n';
    exit_code = error.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

void print_coverage(const AudioTranscriptionCoverage& coverage) {
    if (!coverage.known || !coverage.duration_ms.has_value() || !coverage.covered_ms.has_value()) {
        std::cerr << "Coverage: unavailable; completion is " << (coverage.partial ? "partial" : "unverified") << ".\n";
        return;
    }
    std::cerr << "Coverage: " << *coverage.covered_ms << " of " << *coverage.duration_ms << " ms; "
              << (coverage.partial ? "partial" : "complete");
    if (coverage.estimated_from_transcript_segments) {
        std::cerr << " (estimated from transcript timestamps)";
    }
    std::cerr << ".\n";
}

struct AudioTranscriberCliState {
    std::string input_path;
    std::string model_path;
    std::string media_type{"audio/wav"};
    std::string language{"auto"};
    std::string format{"json"};
    std::string output_path;
    std::size_t maximum_input_bytes{64U << 20U};
    std::size_t maximum_decoded_audio_mib{192U};
    std::uint64_t maximum_duration_seconds{30U * 60U};
    std::uint64_t maximum_model_gib{4U};
    std::uint32_t thread_count{4U};
    bool diarize_speakers{};
};

} // namespace

void register_audio_transcriber_commands(CLI::App* app, int& operation_exit_code) {
    if (app == nullptr) {
        return;
    }
    auto* audio_command = app->add_subcommand("audio", "Transcribe a selected local audio recording.");
    audio_command->require_subcommand(1);
    auto* transcribe_command = audio_command->add_subcommand(
        "transcribe", "Run local Whisper.cpp recognition on a selected recording.");

    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AudioTranscriberCliState>();

    transcribe_command->add_option("input", state->input_path, "Selected local audio file.")->required();
    transcribe_command->add_option("--model", state->model_path,
                                   "Path to an already downloaded local whisper.cpp model.")->required();
    transcribe_command->add_option("--media-type", state->media_type,
                                   "Explicit audio type: audio/wav, audio/mpeg, audio/ogg, audio/opus, audio/flac, audio/aac, audio/mp4, or audio/webm.")
        ->default_val("audio/wav");
    transcribe_command->add_option("--language", state->language,
                                   "Language tag to recognize, such as en or en-US; use auto for detection.")
        ->default_val("auto");
    transcribe_command->add_option("--format", state->format, "Transcript output: text, srt, vtt, or json.")
        ->default_val("json");
    transcribe_command->add_option("--output", state->output_path,
                                   "Write the transcript to a new file; an existing file is never replaced.");
    transcribe_command->add_option("--maximum-input-bytes", state->maximum_input_bytes,
                                   "Maximum input file size in bytes.")
        ->check(CLI::Range(std::size_t{1U}, kAudioTranscriberHardMaximumInputBytes))
        ->default_val(64U << 20U);
    transcribe_command->add_option("--maximum-decoded-audio-mib", state->maximum_decoded_audio_mib,
                                   "Maximum mono 16 kHz decoded audio buffer size in MiB.")
        ->check(CLI::Range(std::size_t{1U}, kWhisperCppHardMaximumDecodedAudioBytes >> 20U))
        ->default_val(192U);
    transcribe_command->add_option("--maximum-duration-seconds", state->maximum_duration_seconds,
                                   "Maximum decoded recording duration in seconds.")
        ->check(CLI::Range(std::uint64_t{1U}, kWhisperCppHardMaximumDurationMs / 1'000U))
        ->default_val(30U * 60U);
    transcribe_command->add_option("--maximum-model-gib", state->maximum_model_gib,
                                   "Maximum local model size in GiB.")
        ->check(CLI::Range(std::uint64_t{1U}, kWhisperCppHardMaximumModelBytes >> 30U))
        ->default_val(4U);
    transcribe_command->add_option("--threads", state->thread_count, "Bounded CPU thread count for local recognition.")
        ->check(CLI::Range(std::uint32_t{1U}, kWhisperCppHardMaximumThreads))
        ->default_val(4U);
    transcribe_command->add_flag("--diarize", state->diarize_speakers,
        "Assign approximate local acoustic speaker labels to transcript segments where evidence is sufficient.");

    transcribe_command->callback([state, &operation_exit_code]() {
        auto& input_path = state->input_path;
        auto& model_path = state->model_path;
        auto& media_type = state->media_type;
        auto& language = state->language;
        auto& format = state->format;
        auto& output_path = state->output_path;
        auto& maximum_input_bytes = state->maximum_input_bytes;
        auto& maximum_decoded_audio_mib = state->maximum_decoded_audio_mib;
        auto& maximum_duration_seconds = state->maximum_duration_seconds;
        auto& maximum_model_gib = state->maximum_model_gib;
        auto& thread_count = state->thread_count;
        auto& diarize_speakers = state->diarize_speakers;
        const auto selected_format = parse_format(format);
        if (!selected_format.has_value()) {
            print_failure({nudglet::OperationErrorCode::invalid_input,
                           "Format must be text, srt, vtt, or json."}, operation_exit_code);
            return;
        }
        const auto audio = read_audio_file(path_from_utf8(input_path), maximum_input_bytes);
        if (!audio.has_value()) {
            print_failure({nudglet::OperationErrorCode::invalid_input,
                           "The selected audio file is unavailable, empty, or exceeds the input limit."},
                          operation_exit_code);
            return;
        }

        WhisperCppAudioTranscriptionProviderOptions provider_options;
        provider_options.model_path = path_from_utf8(model_path);
        provider_options.maximum_model_bytes = maximum_model_gib << 30U;
        provider_options.maximum_decoded_audio_bytes = maximum_decoded_audio_mib << 20U;
        provider_options.maximum_duration_ms = maximum_duration_seconds * 1'000U;
        provider_options.thread_count = thread_count;
        auto provider_result = make_whisper_cpp_audio_transcription_provider(std::move(provider_options));
        if (const auto* error = std::get_if<nudglet::OperationError>(&provider_result)) {
            print_failure(*error, operation_exit_code);
            return;
        }
        auto provider = std::move(std::get<std::unique_ptr<WhisperCppAudioTranscriptionProvider>>(provider_result));

        AudioTranscriberOptions options;
        options.media_type = media_type;
        options.language = language;
        options.output_format = *selected_format;
        options.request_speaker_separation = diarize_speakers;
        options.maximum_input_bytes = maximum_input_bytes;
        options.maximum_output_bytes = kAudioTranscriberHardMaximumOutputBytes;
        options.maximum_text_bytes = kAudioTranscriberHardMaximumTextBytes;
        options.report_progress = [](double fraction, std::string_view stage) {
            const auto percentage = static_cast<int>(std::clamp(fraction, 0.0, 1.0) * 100.0);
            std::cerr << "\r" << stage << ": " << std::setw(3) << percentage << '%' << std::flush;
            if (percentage == 100) {
                std::cerr << '\n';
            }
        };
        auto report_result = transcribe_audio(*audio, provider.get(), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&report_result)) {
            std::cerr << '\n';
            print_failure(*error, operation_exit_code);
            return;
        }
        const auto& report = std::get<AudioTranscriptionReport>(report_result);
        if (output_path.empty()) {
            std::cout.write(report.formatted_output_utf8.data(),
                            static_cast<std::streamsize>(report.formatted_output_utf8.size()));
            if (!std::cout) {
                print_failure({nudglet::OperationErrorCode::io_error,
                               "The transcript could not be written to standard output."}, operation_exit_code);
                return;
            }
        } else if (!write_new_output(path_from_utf8(output_path), report.formatted_output_utf8)) {
            print_failure({nudglet::OperationErrorCode::io_error,
                           "The transcript could not be written to a new output file."}, operation_exit_code);
            return;
        }
        std::cerr << "Provider: " << report.provider.display_name << " (" << report.provider.service_name
                  << "); processing location: " << report.provider.processing_location
                  << "; network access: disabled; speaker labels: ";
        if (report.speaker_ids_available) {
            std::cerr << "acoustic segment groupings assigned (approximate; review before relying on them)";
        } else if (report.speaker_separation_requested) {
            std::cerr << "requested, but no segment met the assignment confidence threshold";
        } else {
            std::cerr << "not requested";
        }
        std::cerr << ".\n";
        std::cerr << "Requested language: " << report.requested_language;
        if (report.detected_language.has_value()) {
            std::cerr << "; detected language: " << *report.detected_language;
        }
        std::cerr << ".\n";
        print_coverage(report.coverage);
        if (report.coverage.partial) {
            operation_exit_code = std::max(operation_exit_code, 1);
        }
    });
}
