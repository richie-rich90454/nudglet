// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "audio_transcriber_workspace.h"

#include "nudglet/diagnostics/audio_transcriber.h"
#include "nudglet/diagnostics/whisper_cpp_audio_transcription_provider.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace transcription = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kSegmentsPerPage = 32U;
constexpr std::size_t kMaximumSearchResults = 1'000U;
constexpr std::size_t kMaximumDisplayedTextPerSegment = 720U;
constexpr std::size_t kIoChunkBytes = 1U << 20U;

enum class Action {
    choose_audio,
    choose_model,
    choose_destination,
    transcribe,
    search,
    save,
    clear_result,
    cancel,
    previous_page,
    next_page,
};

enum class CompletionKind { transcription, search, save };
enum class ViewKind { none, segments, search_hits };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::transcription};
    bool success{};
    std::string status;
    std::string summary;
    std::optional<transcription::AudioTranscriptionReport> report;
    std::vector<transcription::AudioTranscriptionSearchHit> hits;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 2'048U,
                                       bool preserve_newlines = false) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 13U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && output.size() < limit;) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() > limit - output.size()) {
                    stop = true;
                    break;
                }
                output.append(replacement);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (stop) break;
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (input[offset] == '\n' && preserve_newlines) {
            output.push_back('\n');
            ++offset;
        } else if (input[offset] == '\n' || input[offset] == '\r') {
            output.append(input[offset] == '\n' ? "\\n" : "\\r");
            ++offset;
        } else if (byte < 0x20U || byte == 0x7FU || input[offset] == '\t') {
            output.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            if (limit - output.size() < 4U) break;
            output.append("\\x40");
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t length{};
            if (byte >= 0xC2U && byte <= 0xDFU) length = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) length = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) length = 4U;
            bool valid = length != 0U && input.size() - offset >= length;
            for (std::size_t index = 1U; valid && index < length; ++index) {
                const auto continuation = static_cast<unsigned char>(input[offset + index]);
                valid = (continuation & 0xC0U) == 0x80U;
            }
            if (valid && length == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && length == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && output.size() + length <= limit) {
                output.append(input.substr(offset, length));
                offset += length;
            } else {
                if (limit - output.size() < 4U) break;
                constexpr char digits[] = "0123456789ABCDEF";
                output.append("\\x");
                output.push_back(digits[byte >> 4U]);
                output.push_back(digits[byte & 0x0FU]);
                ++offset;
            }
        } else {
            output.push_back(input[offset++]);
        }
    }
    if (offset < input.size() && limit - output.size() >= 3U) output.append("...");
    return output;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string basename_display(const std::filesystem::path& path) {
    try {
        return safe_display(path_to_utf8(path.filename()), 512U);
    } catch (const std::exception&) {
        return "[selected file]";
    }
}

[[nodiscard]] std::optional<std::filesystem::path> path_from_input(const Fl_Input& input,
                                                                    std::string& error) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') {
        error = "Choose the required local file first.";
        return std::nullopt;
    }
    if (std::string_view(raw).size() > kMaximumPathBytes) {
        error = "The selected path exceeds 16 KiB.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(raw);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.rfind(L"\\\\", 0U) == 0U) return true;
    const auto root = path.root_path();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

using ProgressSink = std::function<void(double, std::string_view)>;

void emit_progress(const ProgressSink& progress, double fraction, std::string_view stage) noexcept {
    if (!progress) return;
    try {
        progress(fraction, stage);
    } catch (...) {
        // UI progress updates never affect the file read, recognition, or verified write operation.
    }
}

[[nodiscard]] std::optional<std::string> read_audio_file(const std::filesystem::path& path,
                                                          std::size_t maximum_bytes,
                                                          std::stop_token cancellation,
                                                          std::string& error,
                                                          const ProgressSink& progress) {
    if (is_remote_path(path)) {
        error = "UNC paths and mapped network drives are not accepted; choose a local recording.";
        return std::nullopt;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "The selected audio file could not be opened locally.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) != 0 &&
                       (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        error = "Choose a non-empty ordinary audio file within the selected input limit; links and folders are rejected.";
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        error = "There is not enough memory for the bounded audio input.";
        return std::nullopt;
    }
    std::size_t position = 0U;
    while (position < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            error = "Audio file reading was cancelled.";
            return std::nullopt;
        }
        const DWORD request = static_cast<DWORD>(std::min(kIoChunkBytes, bytes.size() - position));
        DWORD count = 0U;
        if (ReadFile(file, bytes.data() + position, request, &count, nullptr) == 0 || count == 0U) {
            CloseHandle(file);
            error = "The audio file changed or could not be read completely.";
            return std::nullopt;
        }
        position += static_cast<std::size_t>(count);
        emit_progress(progress, 0.02 * static_cast<double>(position) / static_cast<double>(bytes.size()),
                      "Reading audio locally");
    }
    char trailing{};
    DWORD trailing_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
                        GetFileInformationByHandle(file, &after) != 0 &&
                        after.dwVolumeSerialNumber == before.dwVolumeSerialNumber &&
                        after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow &&
                        after.nFileSizeHigh == before.nFileSizeHigh && after.nFileSizeLow == before.nFileSizeLow &&
                        after.ftLastWriteTime.dwHighDateTime == before.ftLastWriteTime.dwHighDateTime &&
                        after.ftLastWriteTime.dwLowDateTime == before.ftLastWriteTime.dwLowDateTime;
    CloseHandle(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Audio file reading was cancelled."
                                              : "The audio file changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        error = "The selected audio file could not be opened locally; symbolic links are not accepted.";
        return std::nullopt;
    }
    struct stat before {};
    if (::fstat(file, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(file);
        error = "Choose a non-empty ordinary audio file within the selected input limit.";
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(file);
        error = "There is not enough memory for the bounded audio input.";
        return std::nullopt;
    }
    std::size_t position = 0U;
    while (position < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(file);
            error = "Audio file reading was cancelled.";
            return std::nullopt;
        }
        const auto request = std::min(kIoChunkBytes, bytes.size() - position);
        const auto count = ::read(file, bytes.data() + position, request);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(file);
            error = "The audio file changed or could not be read completely.";
            return std::nullopt;
        }
        position += static_cast<std::size_t>(count);
        emit_progress(progress, 0.02 * static_cast<double>(position) / static_cast<double>(bytes.size()),
                      "Reading audio locally");
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(file, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool stable = trailing_count == 0 && ::fstat(file, &after) == 0 && S_ISREG(after.st_mode) &&
                        after.st_size == before.st_size && after.st_dev == before.st_dev &&
                        after.st_ino == before.st_ino && after.st_mtime == before.st_mtime;
    ::close(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Audio file reading was cancelled."
                                              : "The audio file changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#endif
}

[[nodiscard]] std::string_view output_extension(transcription::AudioTranscriptionOutputFormat format) {
    switch (format) {
    case transcription::AudioTranscriptionOutputFormat::plain_text: return ".txt";
    case transcription::AudioTranscriptionOutputFormat::srt: return ".srt";
    case transcription::AudioTranscriptionOutputFormat::webvtt: return ".vtt";
    case transcription::AudioTranscriptionOutputFormat::searchable_json: return ".json";
    }
    return {};
}

[[nodiscard]] std::string_view output_format_name(transcription::AudioTranscriptionOutputFormat format) {
    switch (format) {
    case transcription::AudioTranscriptionOutputFormat::plain_text: return "Plain text (no timestamps)";
    case transcription::AudioTranscriptionOutputFormat::srt: return "SRT subtitles (timestamps)";
    case transcription::AudioTranscriptionOutputFormat::webvtt: return "WebVTT subtitles (timestamps)";
    case transcription::AudioTranscriptionOutputFormat::searchable_json: return "Searchable JSON (timestamps + metadata)";
    }
    return "Unsupported format";
}

[[nodiscard]] std::string timestamp(std::uint64_t milliseconds) {
    const auto hours = milliseconds / 3'600'000ULL;
    const auto minutes = (milliseconds / 60'000ULL) % 60ULL;
    const auto seconds = (milliseconds / 1'000ULL) % 60ULL;
    const auto millis = milliseconds % 1'000ULL;
    std::array<char, 64U> buffer{};
    const int size = std::snprintf(buffer.data(), buffer.size(), "%02llu:%02llu:%02llu.%03llu",
        static_cast<unsigned long long>(hours), static_cast<unsigned long long>(minutes),
        static_cast<unsigned long long>(seconds), static_cast<unsigned long long>(millis));
    return size > 0 ? std::string(buffer.data(), static_cast<std::size_t>(size)) : "??:??:??.???";
}

[[nodiscard]] bool same_existing_file(const std::filesystem::path& left,
                                      const std::filesystem::path& right,
                                      bool& same, std::string& error) {
    std::error_code status;
    same = std::filesystem::equivalent(left, right, status);
    if (!status) return true;
    if (status == std::errc::no_such_file_or_directory) {
        same = false;
        return true;
    }
    error = "The selected output could not be safely compared with the private source files.";
    return false;
}

[[nodiscard]] bool write_new_verified_file(const std::filesystem::path& audio_path,
                                           const std::filesystem::path& model_path,
                                           const std::filesystem::path& output_path,
                                           std::string_view content, std::stop_token cancellation,
                                           std::string& error, const ProgressSink& progress) {
    if (cancellation.stop_requested()) {
        error = "Saving was cancelled before a new file was created.";
        return false;
    }
    if (content.size() > transcription::kAudioTranscriberHardMaximumOutputBytes ||
        output_path.filename().empty() || is_remote_path(output_path)) {
        error = "Choose a local filename with content within the supported output limit.";
        return false;
    }
    std::error_code fs_error;
    const auto parent = output_path.parent_path().empty() ? std::filesystem::path(".") : output_path.parent_path();
    if (!std::filesystem::is_directory(parent, fs_error) || fs_error) {
        error = "The output folder must already exist and be a directory.";
        return false;
    }
    bool same{};
    if (!same_existing_file(audio_path, output_path, same, error) || same) {
        if (same) error = "The transcript output cannot replace the selected audio file.";
        return false;
    }
    if (!same_existing_file(model_path, output_path, same, error) || same) {
        if (same) error = "The transcript output cannot replace the selected model file.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(output_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "The output file already exists; choose a new destination."
            : "Could not create the new transcript file.";
        return false;
    }
    bool success = true;
    std::size_t position = 0U;
    while (success && position < content.size()) {
        if (cancellation.stop_requested()) {
            error = "Saving was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min(kIoChunkBytes, content.size() - position));
        DWORD written = 0U;
        success = WriteFile(file, content.data() + position, request, &written, nullptr) != 0 && written > 0U;
        if (!success) error = "The complete transcript could not be written.";
        position += static_cast<std::size_t>(written);
        if (success) emit_progress(progress, 0.70 + 0.15 * static_cast<double>(position) /
                                   static_cast<double>(std::max<std::size_t>(content.size(), 1U)),
                                   "Writing new transcript");
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Saving was cancelled; the incomplete new file will be removed."
                                              : "The transcript could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    success = success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) != 0;
    std::size_t verified = 0U;
    std::array<char, kIoChunkBytes> readback{};
    while (success && verified < content.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min(readback.size(), content.size() - verified));
        DWORD read = 0U;
        success = ReadFile(file, readback.data(), request, &read, nullptr) != 0 && read == request &&
                  std::equal(readback.begin(), readback.begin() + read,
                             content.begin() + static_cast<std::ptrdiff_t>(verified));
        if (!success) error = "Transcript read-back verification did not match the generated output.";
        verified += static_cast<std::size_t>(read);
        if (success) emit_progress(progress, 0.85 + 0.14 * static_cast<double>(verified) /
                                   static_cast<double>(std::max<std::size_t>(content.size(), 1U)),
                                   "Verifying saved transcript");
    }
    LARGE_INTEGER persisted_size{};
    char trailing{};
    DWORD trailing_count = 0U;
    success = success && GetFileSizeEx(file, &persisted_size) != 0 &&
              persisted_size.QuadPart == static_cast<LONGLONG>(content.size()) &&
              ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
        if (error.empty()) error = "Transcript read-back verification failed; the incomplete new file was removed.";
    }
    const bool closed = CloseHandle(file) != 0;
    if (!closed && success) {
        success = false;
        error = "The verified transcript file could not be closed cleanly.";
    }
    if (success) emit_progress(progress, 1.0, "Transcript saved and read-back verified");
    return success;
#else
    int flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(output_path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0) {
        error = errno == EEXIST ? "The output file already exists; choose a new destination."
                                : "Could not create the new transcript file.";
        return false;
    }
    struct stat created {};
    const bool have_created_identity = ::fstat(file, &created) == 0;
    bool success = have_created_identity && S_ISREG(created.st_mode) && created.st_size == 0;
    if (!success) error = "The new transcript destination is not an ordinary file.";
    std::size_t position = 0U;
    while (success && position < content.size()) {
        if (cancellation.stop_requested()) {
            error = "Saving was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const auto request = std::min(kIoChunkBytes, content.size() - position);
        const auto written = ::write(file, content.data() + position, request);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete transcript could not be written.";
            success = false;
            break;
        }
        position += static_cast<std::size_t>(written);
        emit_progress(progress, 0.70 + 0.15 * static_cast<double>(position) /
                      static_cast<double>(std::max<std::size_t>(content.size(), 1U)),
                      "Writing new transcript");
    }
    if (success && cancellation.stop_requested()) {
        error = "Saving was cancelled; the incomplete new file will be removed.";
        success = false;
    }
    if (success && (::fsync(file) != 0 || ::lseek(file, 0, SEEK_SET) != 0)) {
        error = "The transcript could not be flushed and prepared for read-back verification.";
        success = false;
    }
    std::size_t verified = 0U;
    std::array<char, kIoChunkBytes> readback{};
    while (success && verified < content.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the incomplete new file will be removed.";
            success = false;
            break;
        }
        const auto request = std::min(readback.size(), content.size() - verified);
        const auto count = ::read(file, readback.data(), request);
        if (count < 0 && errno == EINTR) continue;
        success = count == static_cast<ssize_t>(request) &&
                  std::equal(readback.begin(), readback.begin() + count,
                             content.begin() + static_cast<std::ptrdiff_t>(verified));
        if (!success) {
            error = "Transcript read-back verification did not match the generated output.";
            break;
        }
        verified += static_cast<std::size_t>(count);
        emit_progress(progress, 0.85 + 0.14 * static_cast<double>(verified) /
                      static_cast<double>(std::max<std::size_t>(content.size(), 1U)),
                      "Verifying saved transcript");
    }
    char trailing{};
    ssize_t trailing_count = 0;
    if (success) {
        do {
            trailing_count = ::read(file, &trailing, 1U);
        } while (trailing_count < 0 && errno == EINTR);
        struct stat after {};
        success = trailing_count == 0 && ::fstat(file, &after) == 0 && S_ISREG(after.st_mode) &&
                  after.st_size == static_cast<off_t>(content.size()) && after.st_dev == created.st_dev &&
                  after.st_ino == created.st_ino;
        if (!success) error = "Transcript read-back verification did not match the complete new file.";
    }
    const bool close_success = ::close(file) == 0;
    success = success && close_success;
    if (!close_success && error.empty()) error = "The transcript file could not be closed cleanly.";
    if (!success) {
        struct stat current {};
        if (have_created_identity && ::lstat(output_path.c_str(), &current) == 0 && current.st_dev == created.st_dev &&
            current.st_ino == created.st_ino) {
            (void)::unlink(output_path.c_str());
        }
        if (error.empty()) error = "Transcript save failed; the incomplete new file was removed.";
        return false;
    }
    emit_progress(progress, 1.0, "Transcript saved and read-back verified");
    return true;
#endif
}

[[nodiscard]] bool parse_input_mib(const Fl_Input& input, std::size_t& bytes) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t mib{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), mib);
    if (error != std::errc{} || end != text.data() + text.size() || mib == 0U ||
        mib > (transcription::kAudioTranscriberHardMaximumInputBytes >> 20U)) return false;
    bytes = static_cast<std::size_t>(mib) << 20U;
    return true;
}

[[nodiscard]] std::optional<transcription::AudioTranscriptionOutputFormat>
selected_output_format(const Fl_Choice& choice) {
    switch (choice.value()) {
    case 0: return transcription::AudioTranscriptionOutputFormat::plain_text;
    case 1: return transcription::AudioTranscriptionOutputFormat::srt;
    case 2: return transcription::AudioTranscriptionOutputFormat::webvtt;
    case 3: return transcription::AudioTranscriptionOutputFormat::searchable_json;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::string coverage_summary(const transcription::AudioTranscriptionCoverage& coverage) {
    std::string summary = "Coverage: ";
    if (coverage.known && coverage.duration_ms.has_value() && coverage.covered_ms.has_value()) {
        summary.append(std::to_string(*coverage.covered_ms)).append(" of ")
               .append(std::to_string(*coverage.duration_ms)).append(" ms (");
        if (coverage.covered_fraction.has_value()) {
            summary.append(std::to_string(static_cast<int>(std::round(*coverage.covered_fraction * 100.0))))
                   .append("% covered; ");
        }
        summary.append(coverage.partial ? "partial" : "reported complete");
        if (coverage.uncovered_ms.has_value()) {
            summary.append("; uncovered ").append(std::to_string(*coverage.uncovered_ms)).append(" ms");
        }
        if (coverage.estimated_from_transcript_segments) summary.append(", estimated from transcript timestamps");
        summary.push_back(')');
    } else {
        summary.append(coverage.partial ? "partial; duration or processed range is unavailable"
            : coverage.provider_reported_complete
                ? "duration or processed range is unavailable; provider reported complete"
                : "not quantified; provider completion is unverified");
    }
    summary.append(". Provider reported complete: ").append(coverage.provider_reported_complete ? "yes" : "no").append(".");
    return summary;
}

[[nodiscard]] std::string transcript_summary(const transcription::AudioTranscriptionReport& report,
                                             std::string_view audio_name,
                                             std::string_view model_name) {
    std::string summary = "Source: ";
    summary.append(safe_display(audio_name, 512U));
    summary.append("\nProvider: ").append(safe_display(report.provider.display_name, 256U));
    summary.append("; service: ").append(safe_display(report.provider.service_name, 256U));
    summary.append("; processing: ").append(safe_display(report.provider.processing_location, 256U));
    summary.append("\nModel: ").append(safe_display(model_name, 512U));
    summary.append("\nNetwork access: ").append(report.provider.network_access ? "declared" : "disabled");
    summary.append("; retention: ").append(safe_display(report.provider.retention_statement, 512U));
    summary.append("\nRequested language: ").append(safe_display(report.requested_language, 64U));
    summary.append("; detected language: ").append(report.detected_language.has_value()
        ? safe_display(*report.detected_language, 64U) : "unavailable");
    summary.append("\nMedia type: ").append(safe_display(report.media_type, 64U));
    summary.append("; format: ").append(output_format_name(report.output_format));
    summary.append("\nSegments: ").append(std::to_string(report.segments.size()));
    summary.append("; speaker labels: ");
    if (report.speaker_ids_available) {
        summary.append("acoustic segment groupings assigned; review the approximate labels");
    } else if (report.speaker_separation_requested) {
        summary.append("requested, but no segment met the assignment confidence threshold");
    } else if (report.provider.supports_speaker_separation) {
        summary.append("not requested");
    } else {
        summary.append("unsupported by this provider");
    }
    summary.append("\nAudio read: ").append(std::to_string(report.input_bytes)).append(" bytes; transcript: ")
           .append(std::to_string(report.transcript_text_bytes)).append(" text bytes; output: ")
           .append(std::to_string(report.output_bytes)).append(" bytes.");
    summary.append("\n").append(coverage_summary(report.coverage));
    return summary;
}

[[nodiscard]] std::string transcription_error_text(const nudglet::OperationError& error) {
    switch (error.code) {
    case nudglet::OperationErrorCode::not_found:
        return "The selected model is unavailable, is not an ordinary local file, or exceeds the 4 GiB model limit. Choose an already-downloaded local Whisper model.";
    case nudglet::OperationErrorCode::unsupported:
        return "Unsupported request: check the selected media type, whether this build has a matching FFmpeg decoder, and whether the language tag is supported by Whisper.";
    case nudglet::OperationErrorCode::invalid_input:
        return "The audio or transcript request is invalid or exceeds a configured input, decoded-audio, duration, segment, text, or output limit; confirm the selected media type matches the recording.";
    default:
        return error.message;
    }
}

} // namespace

class AudioTranscriberWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent), engine_available_(transcription::whisper_cpp_backend_available()) {
        build_ui();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_transcript("Transcription settings changed. Run Transcribe to create a fresh result.");
        self->set_status("Settings changed; the previous transcript and destination were cleared.");
        self->set_controls(true);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        double fraction{};
        std::string stage;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
            fraction = self->progress_fraction_;
            stage = self->progress_stage_;
        }
        self->progress_->value(static_cast<float>(fraction * 100.0));
        if (self->busy_) {
            self->set_status(stage.empty() ? "Working locally…" : stage);
        }
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->apply_completion(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 16;
        const int full = std::max(120, width - 32);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Audio Transcriber");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "Audio Transcriber");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 48,
            "Private local Whisper.cpp only; no external provider or network requests. Select an already-downloaded model; none is fetched here. Optional speaker labels are approximate segment-level groupings from local acoustic features, not identity.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        auto* provider_caption = new Fl_Box(left, y + 88, 76, 26, "Provider");
        provider_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        provider_choice_ = new Fl_Choice(left + 76, y + 88, 236, 26);
        provider_choice_->add("Local Whisper.cpp (on this device)");
        provider_choice_->value(0);
        provider_note_ = new Fl_Box(left + 324, y + 86, std::max(100, full - 324), 32,
            engine_available_
                ? "Local only. Caps: audio 64 MiB default/256 max, model 4 GiB, decoded 192 MiB, 30 min, output 16 MiB."
                : "Local engine unavailable in this build; transcription is disabled. No external provider is configured.");
        provider_note_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        provider_note_->labelsize(11);

        audio_path_ = new Fl_Input(left + 98, y + 122, std::max(100, full - 218), 26, "Audio file");
        audio_path_->align(FL_ALIGN_LEFT);
        audio_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_audio_ = add_button(left + full - 112, y + 122, 112, "Choose audio…", Action::choose_audio);
        model_path_ = new Fl_Input(left + 98, y + 152, std::max(100, full - 218), 26, "Local model");
        model_path_->align(FL_ALIGN_LEFT);
        model_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_model_ = add_button(left + full - 112, y + 152, 112, "Choose model…", Action::choose_model);

        auto* language_caption = new Fl_Box(left, y + 184, 62, 25, "Language");
        language_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        language_ = new Fl_Input(left + 62, y + 184, 104, 25);
        language_->value("auto");
        language_->maximum_size(64);
        auto* media_caption = new Fl_Box(left + 176, y + 184, 72, 25, "Media type");
        media_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        media_type_ = new Fl_Choice(left + 248, y + 184, 144, 25);
        media_type_->add("audio/wav");
        media_type_->add("audio/mpeg");
        media_type_->add("audio/ogg");
        media_type_->add("audio/opus");
        media_type_->add("audio/flac");
        media_type_->add("audio/aac");
        media_type_->add("audio/mp4");
        media_type_->add("audio/webm");
        media_type_->value(0);
        auto* format_caption = new Fl_Box(left + 402, y + 184, 54, 25, "Output");
        format_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        output_format_ = new Fl_Choice(left + 456, y + 184, 244, 25);
        output_format_->add("Plain text (no timestamps)");
        output_format_->add("SRT subtitles (timestamps)");
        output_format_->add("WebVTT subtitles (timestamps)");
        output_format_->add("Searchable JSON (timestamps + metadata)");
        output_format_->value(3);
        auto* input_cap_caption = new Fl_Box(left + 712, y + 184, 102, 25, "Max input MiB");
        input_cap_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        input_cap_ = new Fl_Int_Input(left + 814, y + 184, 62, 25);
        input_cap_->value("64");
        for (auto* widget : {static_cast<Fl_Widget*>(provider_choice_), static_cast<Fl_Widget*>(audio_path_),
                             static_cast<Fl_Widget*>(model_path_),
                             static_cast<Fl_Widget*>(language_), static_cast<Fl_Widget*>(media_type_),
                             static_cast<Fl_Widget*>(output_format_), static_cast<Fl_Widget*>(input_cap_)}) {
            widget->callback(input_changed_callback, this);
        }

        speaker_separation_ = new Fl_Check_Button(left, y + 212, 560, 24,
            "Assign approximate local speaker labels by acoustic features");
        speaker_separation_->value(0);

        transcribe_button_ = add_button(left, y + 242, 154, "Transcribe locally", Action::transcribe, true);
        cancel_button_ = add_button(left + 164, y + 242, 92, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        clear_button_ = add_button(left + 264, y + 242, 74, "Clear result", Action::clear_result);
        progress_ = new Fl_Progress(left + 350, y + 245, std::max(100, full - 350), 20);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 269, full, 24,
            engine_available_ ? "Choose a local recording and an existing local model to begin."
                              : "Unsupported here: optional whisper.cpp was not included in this build.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        search_ = new Fl_Input(left + 86, y + 296, std::max(100, full - 202), 26, "Search text");
        search_->align(FL_ALIGN_LEFT);
        search_->maximum_size(4'096);
        search_button_ = add_button(left + full - 106, y + 296, 106, "Search transcript", Action::search);
        search_button_->deactivate();
        auto* result_heading = new Fl_Box(left, y + 326, full, 22,
            "Transcript segments — timestamps shown for review; acoustic speaker labels are optional estimates");
        result_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        result_heading->labelfont(FL_BOLD);
        segments_ = new Fl_Hold_Browser(left, y + 350, full, std::max(80, height - 538));
        segments_->textsize(11);

        previous_ = add_button(left, y + height - 184, 96, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 104, y + height - 184, 240, 28, "No transcript loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 352, y + height - 184, 96, "Next", Action::next_page);

        destination_ = new Fl_Input(left + 100, y + height - 150, std::max(100, full - 212), 26,
                                    "New transcript");
        destination_->align(FL_ALIGN_LEFT);
        destination_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_destination_ = add_button(left + full - 104, y + height - 150, 104,
                                          "Choose…", Action::choose_destination);
        save_button_ = add_button(left, y + height - 116, 154, "Save and verify", Action::save, true);
        save_button_->deactivate();
        summary_ = new Fl_Multiline_Output(left + 164, y + height - 116, std::max(120, full - 164), 104,
                                           "Transcription report");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No recording has been transcribed.");

        page_->end();
        parent_->end();
        set_controls(true);
        clear_transcript(engine_available_ ? "No recording has been transcribed."
                                           : "Local recognition is unsupported in this build because whisper.cpp is unavailable.");
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_status(std::string_view text) {
        const auto value = safe_display(text, 350U);
        status_->copy_label(value.c_str());
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(audio_path_), static_cast<Fl_Widget*>(model_path_),
                             static_cast<Fl_Widget*>(language_), static_cast<Fl_Widget*>(media_type_),
                             static_cast<Fl_Widget*>(output_format_), static_cast<Fl_Widget*>(input_cap_),
                             static_cast<Fl_Widget*>(speaker_separation_),
                             static_cast<Fl_Widget*>(choose_audio_), static_cast<Fl_Widget*>(choose_model_),
                             static_cast<Fl_Widget*>(transcribe_button_), static_cast<Fl_Widget*>(clear_button_),
                             static_cast<Fl_Widget*>(search_),
                             static_cast<Fl_Widget*>(search_button_), static_cast<Fl_Widget*>(destination_),
                             static_cast<Fl_Widget*>(previous_),
                             static_cast<Fl_Widget*>(next_), static_cast<Fl_Widget*>(choose_destination_),
                             static_cast<Fl_Widget*>(save_button_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_button_->activate();
            return;
        }
        cancel_button_->deactivate();
        transcribe_button_->activate();
        if (!engine_available_) transcribe_button_->deactivate();
        search_button_->activate();
        choose_destination_->activate();
        save_button_->activate();
        if (!report_.has_value()) {
            search_button_->deactivate();
            choose_destination_->deactivate();
            save_button_->deactivate();
        } else {
            const char* destination = destination_->value();
            if (destination == nullptr || destination[0] == '\0') save_button_->deactivate();
        }
        update_navigation();
    }

    [[nodiscard]] std::size_t item_count() const {
        if (view_kind_ == ViewKind::segments && report_.has_value()) return report_->segments.size();
        if (view_kind_ == ViewKind::search_hits) return search_hits_.size();
        return 0U;
    }

    void update_navigation() {
        const auto count = item_count();
        if (count == 0U) {
            previous_->deactivate();
            next_->deactivate();
            page_label_->copy_label(view_kind_ == ViewKind::none ? "No transcript loaded" : "No segments found");
            return;
        }
        const auto pages = (count + kSegmentsPerPage - 1U) / kSegmentsPerPage;
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
                                  std::to_string(pages) + "  —  " + std::to_string(count) + " segment(s)";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void clear_transcript(std::string_view message) {
        report_.reset();
        transcription_summary_.clear();
        search_hits_.clear();
        search_->value("");
        view_kind_ = ViewKind::none;
        page_index_ = 0U;
        segments_->clear();
        destination_->value("");
        summary_->value(safe_display(message, 4'096U, true).c_str());
        progress_->value(0.0F);
        update_navigation();
        if (transcribe_button_ != nullptr) set_controls(true);
    }

    void choose_input(bool model) {
        Fl_Native_File_Chooser chooser;
        chooser.title(model ? "Select an already-downloaded local Whisper.cpp model"
                            : "Select a local audio recording");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter(model ? "Whisper model files\t*.{bin,gguf}\nAll files\t*"
                            : "Audio recordings\t*.{wav,wave,mp3,ogg,opus,flac,aac,m4a,mp4,webm}\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The chosen file path is empty or exceeds 16 KiB.");
            return;
        }
        (model ? model_path_ : audio_path_)->value(selected.c_str());
        bool media_inferred = false;
        if (!model) {
            try {
                auto extension = std::filesystem::u8path(selected).extension().string();
                std::transform(extension.begin(), extension.end(), extension.begin(), [](char value) {
                    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
                });
                int media_index = -1;
                if (extension == ".wav" || extension == ".wave") media_index = 0;
                else if (extension == ".mp3") media_index = 1;
                else if (extension == ".ogg") media_index = 2;
                else if (extension == ".opus") media_index = 3;
                else if (extension == ".flac") media_index = 4;
                else if (extension == ".aac") media_index = 5;
                else if (extension == ".m4a" || extension == ".mp4") media_index = 6;
                else if (extension == ".webm") media_index = 7;
                if (media_index >= 0) {
                    media_type_->value(media_index);
                    media_inferred = true;
                }
            } catch (const std::exception&) {
                media_inferred = false;
            }
        }
        clear_transcript(model ? "The selected local model changed. Run Transcribe to create a fresh result."
                               : "The selected recording changed. Run Transcribe to create a fresh result.");
        set_status(model ? "Selected model path; this page never downloads models."
            : media_inferred
                ? "Selected recording; media type was suggested from its filename. Confirm it matches the actual file. Audio stays in this process unless you explicitly save the transcript."
                : "Selected recording; choose the matching media type. Audio stays in this process unless you explicitly save the transcript.");
        set_controls(true);
    }

    [[nodiscard]] std::string media_type_value() const {
        const char* value = media_type_->text();
        return value == nullptr ? std::string{} : std::string(value);
    }

    void transcribe() {
        if (!engine_available_) {
            set_status("Unsupported in this build: local whisper.cpp recognition is unavailable.");
            return;
        }
        std::string path_error;
        auto audio_path = path_from_input(*audio_path_, path_error);
        if (!audio_path.has_value()) {
            set_status(path_error);
            return;
        }
        auto model_path = path_from_input(*model_path_, path_error);
        if (!model_path.has_value()) {
            set_status(path_error);
            return;
        }
        if (is_remote_path(*audio_path) || is_remote_path(*model_path)) {
            set_status("UNC paths and mapped network drives are unsupported; choose local audio and model files.");
            return;
        }
        std::size_t maximum_input_bytes{};
        if (!parse_input_mib(*input_cap_, maximum_input_bytes)) {
            set_status("Maximum input size must be a whole number from 1 to 256 MiB.");
            return;
        }
        const auto format = selected_output_format(*output_format_);
        if (!format.has_value()) {
            set_status("Choose one of the supported transcript output formats.");
            return;
        }
        const auto language = std::string(language_->value() == nullptr ? "" : language_->value());
        if (language.empty() || language.size() > 64U) {
            set_status("Enter a language tag of at most 64 bytes, or use auto.");
            return;
        }
        const auto media_type = media_type_value();
        const bool request_speaker_separation = speaker_separation_->value() != 0;
        const auto audio_name = basename_display(*audio_path);
        const auto model_name = basename_display(*model_path);
        clear_transcript("Transcription is starting…");
        launch([this, audio_path = *audio_path, model_path = *model_path, maximum_input_bytes,
                request_speaker_separation,
                format = *format, language, media_type, audio_name, model_name](std::stop_token token) {
            const auto progress = [this](double fraction, std::string_view stage) {
                publish_progress(fraction, stage);
            };
            publish_progress(0.0, "Reading audio locally");
            std::string error_text;
            auto audio = read_audio_file(audio_path, maximum_input_bytes, token, error_text, progress);
            if (!audio.has_value()) {
                return Completion{CompletionKind::transcription, false, std::move(error_text), {}, {}, {}};
            }
            if (token.stop_requested()) {
                return Completion{CompletionKind::transcription, false, "Transcription was cancelled.", {}, {}, {}};
            }
            publish_progress(0.02, "Preparing the selected local model");
            transcription::WhisperCppAudioTranscriptionProviderOptions provider_options;
            provider_options.model_path = model_path;
            provider_options.maximum_model_bytes = 4ULL << 30U;
            provider_options.maximum_decoded_audio_bytes = 192U << 20U;
            provider_options.maximum_duration_ms = 30ULL * 60ULL * 1'000ULL;
            provider_options.thread_count = std::clamp(std::thread::hardware_concurrency(), 1U, 8U);
            auto provider_result = transcription::make_whisper_cpp_audio_transcription_provider(
                std::move(provider_options));
            if (const auto* error = std::get_if<nudglet::OperationError>(&provider_result)) {
                return Completion{CompletionKind::transcription, false,
                    "The selected model is unavailable, not an ordinary local file, or invalid; choose an existing Whisper model up to 4 GiB.",
                    {}, {}, {}};
            }
            auto provider = std::move(
                std::get<std::unique_ptr<transcription::WhisperCppAudioTranscriptionProvider>>(provider_result));
            if (provider->disclosure().network_access ||
                provider->disclosure().kind != transcription::AudioTranscriptionProviderKind::local) {
                return Completion{CompletionKind::transcription, false,
                    "The selected adapter did not meet the local-only provider disclosure.", {}, {}, {}};
            }
            transcription::AudioTranscriberOptions options;
            options.media_type = media_type;
            options.language = language;
            options.output_format = format;
            options.maximum_input_bytes = maximum_input_bytes;
            options.maximum_output_bytes = 16U << 20U;
            options.maximum_text_bytes = 8U << 20U;
            options.maximum_segments = 50'000U;
            options.maximum_intervals = 50'000U;
            options.maximum_speakers = 256U;
            options.request_speaker_separation = request_speaker_separation;
            options.report_progress = [progress](double fraction, std::string_view stage) {
                emit_progress(progress, 0.02 + 0.94 * std::clamp(fraction, 0.0, 1.0), stage);
            };
            publish_progress(0.02, "Starting local decode and recognition");
            auto result = transcription::transcribe_audio(*audio, provider.get(), options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{CompletionKind::transcription, false, transcription_error_text(*error), {}, {}, {}};
            }
            auto report = std::get<transcription::AudioTranscriptionReport>(std::move(result));
            const auto summary = transcript_summary(report, audio_name, model_name);
            publish_progress(1.0, report.coverage.partial ? "Transcript rendered; provider reported partial coverage"
                                                          : "Transcript rendered; review coverage disclosure");
            return Completion{CompletionKind::transcription, true,
                report.coverage.partial ? "Transcription finished with partial coverage."
                                         : "Transcription finished; review the coverage report.",
                summary, std::move(report), {}};
        }, CompletionKind::transcription);
    }

    void search_transcript() {
        if (!report_.has_value()) {
            set_status("Transcribe a recording before searching its transcript.");
            return;
        }
        const char* raw = search_->value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status("Enter non-empty text to search the transcript.");
            return;
        }
        const std::string query(raw);
        if (query.size() > 4'096U) {
            set_status("Search text exceeds the 4096-byte limit.");
            return;
        }
        launch([this, query](std::stop_token token) {
            if (!report_.has_value()) {
                return Completion{CompletionKind::search, false, "The transcript is no longer available.", {}, {}, {}};
            }
            publish_progress(0.0, "Searching transcript text locally");
            auto result = transcription::search_audio_transcript(*report_, query, kMaximumSearchResults, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{CompletionKind::search, false, error->message, {}, {}, {}};
            }
            publish_progress(1.0, "Transcript search completed");
            auto hits = std::get<std::vector<transcription::AudioTranscriptionSearchHit>>(std::move(result));
            std::string summary = "Search found ";
            summary.append(std::to_string(hits.size())).append(" matching segment(s). Results are capped at ")
                   .append(std::to_string(kMaximumSearchResults)).append(" hits; transcript text remains local.");
            return Completion{CompletionKind::search, true,
                hits.empty() ? "No matching transcript segments." : "Transcript search completed.",
                std::move(summary), {}, std::move(hits)};
        }, CompletionKind::search);
    }

    void choose_destination() {
        if (!report_.has_value()) {
            set_status("Transcribe the recording before choosing an output destination.");
            return;
        }
        const auto format = report_->output_format;
        const auto extension = output_extension(format);
        std::string initial;
        std::string path_error;
        const auto input = path_from_input(*audio_path_, path_error);
        if (input.has_value()) {
            auto suggested = input->parent_path() / input->stem();
            suggested += std::string(extension);
            initial = path_to_utf8(suggested);
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a new transcript destination");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(0);
        if (!initial.empty()) chooser.preset_file(initial.c_str());
        const std::string filter = "Transcript output\t*" + std::string(extension) + "\nAll files\t*";
        chooser.filter(filter.c_str());
        if (chooser.show() != 0 || chooser.filename() == nullptr) {
            if (chooser.errmsg() != nullptr) set_status("The output file picker could not open.");
            return;
        }
        std::filesystem::path selected;
        try {
            selected = std::filesystem::u8path(chooser.filename());
        } catch (const std::exception&) {
            set_status("The output path could not be represented as UTF-8.");
            return;
        }
        if (selected.filename().empty() || path_to_utf8(selected).size() > kMaximumPathBytes) {
            set_status("The output path is empty or exceeds 16 KiB.");
            return;
        }
        if (selected.extension().empty()) {
            selected += std::string(extension);
        } else {
            std::string ext = path_to_utf8(selected.extension());
            std::transform(ext.begin(), ext.end(), ext.begin(), [](char value) {
                return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
            });
            if (ext != std::string(extension)) {
                set_status("Choose a filename with the selected format extension " + std::string(extension) + ".");
                return;
            }
        }
        const auto encoded = path_to_utf8(selected);
        destination_->value(encoded.c_str());
        set_status("New destination selected; Save creates it only if the path does not already exist.");
        set_controls(true);
    }

    void save_transcript() {
        if (!report_.has_value() || !report_->output_available) {
            set_status("There is no rendered transcript to save.");
            return;
        }
        std::string error;
        auto audio_path = path_from_input(*audio_path_, error);
        auto model_path = path_from_input(*model_path_, error);
        auto output_path = path_from_input(*destination_, error);
        if (!audio_path.has_value() || !model_path.has_value() || !output_path.has_value()) {
            set_status(error);
            return;
        }
        if (output_path->extension().empty() || output_path->filename().empty()) {
            set_status("Choose a destination filename with the selected transcript extension.");
            return;
        }
        const auto expected_extension = output_extension(report_->output_format);
        std::string actual_extension = path_to_utf8(output_path->extension());
        std::transform(actual_extension.begin(), actual_extension.end(), actual_extension.begin(), [](char value) {
            return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
        });
        if (actual_extension != std::string(expected_extension)) {
            set_status("The destination extension does not match the selected output format.");
            return;
        }
        const auto model = *model_path;
        const auto audio = *audio_path;
        const auto output = *output_path;
        const auto destination_name = basename_display(output);
        launch([this, audio, model, output, destination_name](std::stop_token token) {
            if (!report_.has_value() || !report_->output_available) {
                return Completion{CompletionKind::save, false, "The rendered transcript is no longer available.", {}, {}, {}};
            }
            const ProgressSink progress = [this](double fraction, std::string_view stage) {
                publish_progress(fraction, stage);
            };
            std::string error;
            const auto& content = report_->formatted_output_utf8;
            const bool success = write_new_verified_file(audio, model, output, content, token, error, progress);
            if (!success) return Completion{CompletionKind::save, false, std::move(error), {}, {}, {}};
            std::string summary = "Saved new file: ";
            summary.append(safe_display(destination_name, 512U));
            summary.append("\nRead-back verification matched all ").append(std::to_string(content.size()))
                   .append(" output bytes. Existing files are never replaced.");
            return Completion{CompletionKind::save, true, "Transcript saved and read-back verified.",
                              std::move(summary), {}, {}};
        }, CompletionKind::save);
    }

    template <typename Work>
    void launch(Work work, CompletionKind kind) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_stage_ = "Starting local operation";
        }
        busy_ = true;
        set_controls(false);
        cancel_button_->activate();
        progress_->value(0.0F);
        worker_ = std::jthread([this, work = std::move(work), kind](std::stop_token token) mutable {
            Completion result;
            try {
                result = work(token);
            } catch (const std::exception& exception) {
                result = {kind, false,
                          std::string("Operation failed: ") + safe_display(exception.what(), 1'000U), {}, {}, {}};
            } catch (...) {
                result = {kind, false,
                          "Operation failed with an unknown safe diagnostic.", {}, {}, {}};
            }
            if (result.summary.size() > 64U << 10U) result.summary.resize(64U << 10U);
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string_view stage) {
        std::lock_guard lock(mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_stage_ = safe_display(stage, 240U);
    }

    void apply_completion(Completion completion) {
        set_status(completion.status);
        if (!completion.success) {
            if (completion.kind == CompletionKind::transcription) {
                clear_transcript(completion.status);
            } else if (completion.kind == CompletionKind::search) {
                view_kind_ = ViewKind::segments;
                search_hits_.clear();
                page_index_ = 0U;
                refresh_segments();
                summary_->value(safe_display(completion.status, 4'096U, true).c_str());
            }
            set_status(completion.status);
            return;
        }
        if (completion.kind == CompletionKind::transcription && completion.report.has_value()) {
            report_ = std::move(completion.report);
            transcription_summary_ = completion.summary;
            search_hits_.clear();
            view_kind_ = ViewKind::segments;
            page_index_ = 0U;
            destination_->value("");
            summary_->value(safe_display(completion.summary, 64U << 10U, true).c_str());
            refresh_segments();
        } else if (completion.kind == CompletionKind::search) {
            search_hits_ = std::move(completion.hits);
            view_kind_ = ViewKind::search_hits;
            page_index_ = 0U;
            std::string search_summary = completion.summary;
            if (!transcription_summary_.empty()) search_summary.append("\n\n").append(transcription_summary_);
            summary_->value(safe_display(search_summary, 64U << 10U, true).c_str());
            refresh_segments();
        } else if (completion.kind == CompletionKind::save) {
            const std::string prior = summary_->value() == nullptr ? std::string{} : std::string(summary_->value());
            std::string summary = prior;
            if (!summary.empty()) summary.append("\n\n");
            summary.append(completion.summary);
            summary_->value(safe_display(summary, 64U << 10U, true).c_str());
        }
        if (completion.kind == CompletionKind::save ||
            (report_.has_value() && report_->coverage.partial)) {
            progress_->value(100.0F);
        }
        set_controls(true);
    }

    void refresh_segments() {
        segments_->clear();
        const auto start = page_index_ * kSegmentsPerPage;
        const auto end = std::min(item_count(), start + kSegmentsPerPage);
        if (!report_.has_value()) {
            update_navigation();
            return;
        }
        for (std::size_t item = start; item < end; ++item) {
            std::size_t segment_index = item;
            if (view_kind_ == ViewKind::search_hits) segment_index = search_hits_[item].segment_index;
            if (segment_index >= report_->segments.size()) continue;
            const auto& segment = report_->segments[segment_index];
            std::string line = timestamp(segment.start_ms) + " – " + timestamp(segment.end_ms) + " | ";
            if (segment.speaker_id.has_value()) {
                line.append("speaker ").append(safe_display(*segment.speaker_id, 64U)).append(" | ");
            }
            line.append(safe_display(segment.text, kMaximumDisplayedTextPerSegment));
            segments_->add(line.c_str());
        }
        update_navigation();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_audio: choose_input(false); break;
        case Action::choose_model: choose_input(true); break;
        case Action::choose_destination: choose_destination(); break;
        case Action::transcribe: transcribe(); break;
        case Action::search: search_transcript(); break;
        case Action::save: save_transcript(); break;
        case Action::clear_result:
            clear_transcript("Transcript memory cleared; selected source and model files were not modified.");
            set_status("Transcript and search results cleared from this workspace memory.");
            set_controls(true);
            break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; local decoding, recognition, or saving will stop at a safe point.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            refresh_segments();
            break;
        case Action::next_page:
            if ((page_index_ + 1U) * kSegmentsPerPage < item_count()) ++page_index_;
            refresh_segments();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Choice* provider_choice_{};
    Fl_Box* provider_note_{};
    Fl_Input* audio_path_{};
    Fl_Input* model_path_{};
    Fl_Input* language_{};
    Fl_Choice* media_type_{};
    Fl_Choice* output_format_{};
    Fl_Check_Button* speaker_separation_{};
    Fl_Int_Input* input_cap_{};
    Fl_Input* search_{};
    Fl_Input* destination_{};
    Fl_Hold_Browser* segments_{};
    Fl_Multiline_Output* summary_{};
    Fl_Progress* progress_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Button* choose_audio_{};
    Fl_Button* choose_model_{};
    Fl_Button* choose_destination_{};
    Fl_Button* transcribe_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* search_button_{};
    Fl_Button* save_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<ActionContext*> contexts_;
    std::optional<transcription::AudioTranscriptionReport> report_;
    std::string transcription_summary_;
    std::vector<transcription::AudioTranscriptionSearchHit> search_hits_;
    ViewKind view_kind_{ViewKind::none};
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_stage_;
    bool engine_available_{};
    bool busy_{};
};

AudioTranscriberWorkspace::AudioTranscriberWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AudioTranscriberWorkspace::~AudioTranscriberWorkspace() = default;

} // namespace nudglet::desktop
