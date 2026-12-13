// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/archive_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <archive.h>
#include <archive_entry.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::json;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::ArchiveWorkerEntryKind;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using namespace nudglet::workers;

inline constexpr std::size_t kMaximumRequestBytes = 1U << 20U;

struct Request {
    std::filesystem::path archive_path;
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message = "The bounded archive listing request is invalid.") {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message = "A local archive worker file operation failed.") {
    return error(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return error(OperationErrorCode::unsupported, std::move(message));
}

[[nodiscard]] OperationError internal(std::string message) {
    return error(OperationErrorCode::internal_error, std::move(message));
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return std::filesystem::path(encoded);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= kArchiveWorkerMaximumArchivePathBytes &&
           encoded.find('\0') == std::string::npos;
}

[[nodiscard]] bool unsigned_member(const Json& object, const char* name, std::uint64_t& output) {
    if (!object.contains(name)) return false;
    const auto& value = object.at(name);
    if (value.is_number_unsigned()) {
        output = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto number = value.get<std::int64_t>();
        if (number < 0) return false;
        output = static_cast<std::uint64_t>(number);
        return true;
    }
    return false;
}

[[nodiscard]] bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) return false;
    result = left + right;
    return true;
}

[[nodiscard]] OperationResult<Request> parse_request(std::string_view payload) {
    if (payload.empty() || payload.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("Archive listing request is empty or exceeds its JSON bound.");
    }
    try {
        const auto value = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!value.is_object() || value.size() != 3U || !value.contains("protocol_version") ||
            !value.contains("operation") || !value.contains("archive_path") ||
            !value.at("operation").is_string() || value.at("operation") != "list_entries" ||
            !value.at("archive_path").is_string()) {
            return invalid("Archive listing request has an unsupported shape or operation.");
        }
        std::uint64_t version{};
        if (!unsigned_member(value, "protocol_version", version) ||
            version != kArchiveWorkerProtocolVersion) {
            return invalid("Archive listing request protocol version is unsupported.");
        }
        const auto& archive_text = value.at("archive_path").get_ref<const std::string&>();
        if (archive_text.empty() || archive_text.size() > kArchiveWorkerMaximumArchivePathBytes ||
            archive_text.find('\0') != std::string::npos) {
            return invalid("Archive input path is empty or exceeds its bounded length.");
        }
        Request request{path_from_utf8(archive_text)};
        if (!valid_path(request.archive_path)) {
            return invalid("Archive input must be an absolute normalized local path.");
        }
        return request;
    } catch (const Json::exception&) {
        return invalid("Archive listing request JSON is malformed.");
    } catch (const std::filesystem::filesystem_error&) {
        return invalid("Archive input path could not be represented safely.");
    }
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_bounded_no_follow(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::string_view description) {
    if (!valid_path(path)) return invalid(std::string(description) + " path is outside its supported bounds.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                   ? OperationResult<std::vector<std::uint8_t>>{
                         OperationError{OperationErrorCode::not_found, std::string(description) + " was not found."}}
                   : OperationResult<std::vector<std::uint8_t>>{
                         io_error(std::string(description) + " could not be opened.")};
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER file_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) != 0 &&
                             GetFileSizeEx(handle, &file_size) != 0;
    if (!metadata_ok || (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U || file_size.QuadPart <= 0 ||
        static_cast<unsigned long long>(file_size.QuadPart) > maximum_bytes) {
        CloseHandle(handle);
        return invalid(std::string(description) + " is not an ordinary bounded local file.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size.QuadPart));
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD received{};
        okay = ReadFile(handle, bytes.data() + offset, amount, &received, nullptr) != 0 && received != 0U;
        offset += received;
    }
    std::uint8_t extra{};
    DWORD extra_count{};
    okay = okay && ReadFile(handle, &extra, 1U, &extra_count, nullptr) != 0 && extra_count == 0U;
    CloseHandle(handle);
    if (!okay || offset != bytes.size()) {
        return io_error(std::string(description) + " changed or could not be read completely.");
    }
    return bytes;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        if (errno == ENOENT) {
            return OperationError{OperationErrorCode::not_found, std::string(description) + " was not found."};
        }
        if (errno == ELOOP) return invalid(std::string(description) + " cannot be a symbolic link.");
        return io_error(std::string(description) + " could not be opened.");
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(descriptor);
        return invalid(std::string(description) + " is not an ordinary bounded local file.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(info.st_size));
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const auto received = ::read(descriptor, bytes.data() + offset,
                                     std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) okay = false;
        else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t extra{};
    const auto extra_count = okay ? ::read(descriptor, &extra, 1U) : -1;
    okay = okay && extra_count == 0;
    ::close(descriptor);
    if (!okay || offset != bytes.size()) {
        return io_error(std::string(description) + " changed or could not be read completely.");
    }
    return bytes;
#endif
}

using ArchiveReader = std::unique_ptr<struct archive, decltype(&archive_read_free)>;

[[nodiscard]] OperationResult<ArchiveWorkerEntryKind> entry_kind(const struct archive_entry* entry) {
    if (archive_entry_hardlink(entry) != nullptr) return ArchiveWorkerEntryKind::hard_link;
    switch (archive_entry_filetype(entry)) {
    case AE_IFREG: return ArchiveWorkerEntryKind::regular_file;
    case AE_IFDIR: return ArchiveWorkerEntryKind::directory;
    case AE_IFLNK: return ArchiveWorkerEntryKind::symbolic_link;
    default:
        return unsupported("An archive entry is a special file the listing worker does not report.");
    }
}

[[nodiscard]] OperationResult<Json> process_request(const Request& request) {
    auto input = read_bounded_no_follow(request.archive_path, kArchiveWorkerMaximumInputBytes, "Archive input");
    if (const auto* failure = std::get_if<OperationError>(&input)) return *failure;
    const auto& bytes = std::get<std::vector<std::uint8_t>>(input);

    ArchiveReader reader{archive_read_new(), &archive_read_free};
    if (!reader) return internal("The archive reader could not be initialized.");
    if (archive_read_support_filter_all(reader.get()) != ARCHIVE_OK ||
        archive_read_support_format_all(reader.get()) != ARCHIVE_OK) {
        return unsupported("The installed archive engine could not enable its supported formats and filters.");
    }
    if (archive_read_open_memory(reader.get(), bytes.data(), bytes.size()) != ARCHIVE_OK) {
        return invalid("The selected input could not be opened as a supported local archive.");
    }

    std::string format_name;
    Json entries = Json::array();
    std::uint64_t total_declared = 0U;
    std::size_t report_bytes = 128U;
    while (true) {
        struct archive_entry* raw_entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &raw_entry);
        if (status == ARCHIVE_EOF) break;
        if (status != ARCHIVE_OK || raw_entry == nullptr) {
            return invalid("The selected archive directory is damaged or incomplete.");
        }
        if (archive_format(reader.get()) == ARCHIVE_FORMAT_RAW) {
            return unsupported("The selected input is not a recognized archive format.");
        }
        if (format_name.empty()) {
            const char* format = archive_format_name(reader.get());
            if (format == nullptr || std::string_view{format} == "raw" ||
                std::string_view{format}.size() > kArchiveWorkerMaximumFormatNameBytes) {
                return unsupported("The selected input is not a recognized archive format.");
            }
            format_name.assign(format);
            report_bytes += format_name.size();
        }
        if (entries.size() >= kArchiveWorkerMaximumEntries) {
            return invalid("The selected archive contains more entries than the worker can list.");
        }

        const char* raw_path = archive_entry_pathname_utf8(raw_entry);
        if (raw_path == nullptr) raw_path = archive_entry_pathname(raw_entry);
        if (raw_path == nullptr) return invalid("An archive entry has no usable path name.");
        const auto normalized = normalized_archive_entry_path(raw_path);
        if (!normalized) {
            return invalid("An archive entry path is absolute, escapes the archive root, or exceeds its "
                           "bounded length.");
        }
        if (archive_entry_is_encrypted(raw_entry) == 1) {
            return unsupported("Encrypted archive entries cannot be listed without decryption keys.");
        }
        auto kind = entry_kind(raw_entry);
        if (const auto* failure = std::get_if<OperationError>(&kind)) return *failure;

        const la_int64_t signed_size = archive_entry_size(raw_entry);
        if (signed_size < 0 && std::get<ArchiveWorkerEntryKind>(kind) == ArchiveWorkerEntryKind::regular_file) {
            return invalid("A regular archive entry has an invalid size.");
        }
        const std::uint64_t declared_size = signed_size < 0 ? 0U : static_cast<std::uint64_t>(signed_size);
        std::uint64_t next_total = 0U;
        if (declared_size > kArchiveWorkerMaximumEntryBytes ||
            !checked_add(total_declared, declared_size, next_total) ||
            next_total > kArchiveWorkerMaximumTotalBytes) {
            return invalid("An archive entry exceeds the worker size limit.");
        }
        total_declared = next_total;

        // The listing never extracts or writes: skipping advances past the entry payload.
        if (archive_read_data_skip(reader.get()) != ARCHIVE_OK) {
            return invalid("An archive entry is damaged or uses an unavailable decoder.");
        }

        report_bytes += normalized->size() + 96U;
        if (report_bytes > kArchiveWorkerMaximumReportBytes) {
            return unsupported("The archive listing exceeds the bounded worker response; no partial listing "
                               "was returned.");
        }
        entries.push_back(Json{{"path", *normalized},
                               {"kind", std::string(to_string(std::get<ArchiveWorkerEntryKind>(kind)))},
                               {"size", declared_size}});
    }
    if (format_name.empty()) {
        if (archive_format(reader.get()) == ARCHIVE_FORMAT_RAW) {
            return unsupported("The selected input is not a recognized archive format.");
        }
        const char* format = archive_format_name(reader.get());
        if (format == nullptr || std::string_view{format} == "raw" ||
            std::string_view{format}.size() > kArchiveWorkerMaximumFormatNameBytes) {
            return unsupported("The selected input is not a recognized archive format.");
        }
        format_name.assign(format);
    }
    const auto entry_count = entries.size();
    return Json{{"protocol_version", kArchiveWorkerProtocolVersion},
                {"format_name", std::move(format_name)},
                {"entry_count", entry_count},
                {"total_declared_bytes", total_declared},
                {"entries", std::move(entries)}};
}

[[nodiscard]] const char* error_code_name(OperationErrorCode code) noexcept {
    switch (code) {
    case OperationErrorCode::invalid_input: return "invalid_input";
    case OperationErrorCode::not_found: return "not_found";
    case OperationErrorCode::permission_denied: return "permission_denied";
    case OperationErrorCode::io_error: return "io_error";
    case OperationErrorCode::cancelled: return "cancelled";
    case OperationErrorCode::unsupported: return "unsupported";
    case OperationErrorCode::internal_error: return "internal_error";
    }
    return "internal_error";
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    try {
        const auto encoded = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        auto frame = nudglet::workers::encode_worker_frame(
            WorkerMessage{nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id), encoded});
        const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&frame);
        if (bytes == nullptr) return false;
        std::cout.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        std::cout.flush();
        return static_cast<bool>(std::cout);
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] bool send_error(std::string_view request_id, OperationError failure) {
    if (failure.message.empty() || failure.message.size() > 512U) {
        failure = OperationError{OperationErrorCode::internal_error,
                                 "The isolated local archive worker could not complete the operation."};
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", kArchiveWorkerProtocolVersion},
                            {"code", error_code_name(failure.code)},
                            {"message", failure.message}});
}

[[nodiscard]] bool read_request_frames(std::vector<WorkerMessage>& messages) {
    WorkerFrameDecoder decoder;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t received_bytes = 0U;
    while (std::cin) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read_count = std::cin.gcount();
        if (read_count < 0) return false;
        const auto amount = static_cast<std::size_t>(read_count);
        if (amount == 0U) break;
        if (amount > kMaximumRequestBytes - received_bytes) return false;
        received_bytes += amount;
        auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
        auto* values = std::get_if<std::vector<WorkerMessage>>(&decoded);
        if (values == nullptr || values->size() > 2U - messages.size()) return false;
        messages.insert(messages.end(), std::make_move_iterator(values->begin()),
                        std::make_move_iterator(values->end()));
    }
    return !std::cin.bad() && decoder.buffered_bytes() == 0U && messages.size() == 2U &&
           messages[0].type == WorkerMessageType::hello && messages[1].type == WorkerMessageType::request &&
           messages[0].request_id == messages[1].request_id;
}

} // namespace

int main() {
#if defined(_WIN32)
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::vector<WorkerMessage> messages;
    if (!read_request_frames(messages)) return 2;
    const auto& request_message = messages[1];
    if (!write_frame(WorkerMessageType::hello, request_message.request_id, Json::object())) return 3;
    auto parsed = parse_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    auto result = process_request(std::get<Request>(parsed));
    if (const auto* failure = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    return write_frame(WorkerMessageType::result, request_message.request_id,
                       std::get<Json>(std::move(result)))
               ? 0
               : 3;
}
