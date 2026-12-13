// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>
#include <tesseract/baseapi.h>
#include <tesseract/pageiterator.h>
#include <tesseract/resultiterator.h>
#include <tesseract/publictypes.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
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
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using Json = nlohmann::json;

inline constexpr std::size_t kMaximumRequestBytes = 2U << 20U;
inline constexpr std::size_t kMaximumTessdataLanguages = 256U;
inline constexpr std::size_t kMaximumVersionBytes = 128U;
inline constexpr std::uint32_t kMinimumDpi = 36U;
inline constexpr std::uint32_t kMaximumDpi = 600U;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message = "The bounded OCR worker request is invalid.") {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message = "A local OCR worker file operation failed.") {
    return error(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return error(OperationErrorCode::unsupported, std::move(message));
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

[[nodiscard]] bool valid_path(const std::filesystem::path& path, std::size_t maximum_bytes) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= maximum_bytes && encoded.find('\0') == std::string::npos;
}

[[nodiscard]] bool valid_language(std::string_view language) noexcept {
    if (language.empty() || language.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguageBytes) {
        return false;
    }
    for (const char character : language) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) return false;
    }
    return true;
}

[[nodiscard]] bool unsigned_member(const Json& object, std::string_view name, std::uint64_t& output) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key)) return false;
    const auto& value = object.at(key);
    if (value.is_number_unsigned()) {
        output = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) return false;
        output = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    return false;
}

struct OcrRequest {
    std::string operation;
    std::filesystem::path tessdata_directory;
    std::filesystem::path input_path;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t stride{};
    std::uint32_t dpi{};
    std::vector<std::string> languages;
};

[[nodiscard]] OperationResult<OcrRequest> parse_request(std::string_view payload) {
    try {
        const auto json = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!json.is_object() || !json.contains("protocol_version") ||
            !json.at("protocol_version").is_number_unsigned() ||
            json.at("protocol_version").get<std::uint64_t>() !=
                nudglet::workers::kTesseractOcrWorkerProtocolVersion ||
            !json.contains("operation") || !json.at("operation").is_string() ||
            !json.contains("tessdata_directory") || !json.at("tessdata_directory").is_string()) {
            return invalid();
        }
        OcrRequest request;
        request.operation = json.at("operation").get<std::string>();
        const auto& tessdata = json.at("tessdata_directory").get_ref<const std::string&>();
        if (tessdata.find('\0') != std::string::npos ||
            tessdata.size() > nudglet::workers::kTesseractOcrWorkerMaximumTessdataPathBytes) return invalid();
        request.tessdata_directory = path_from_utf8(tessdata);
        if (!valid_path(request.tessdata_directory,
                        nudglet::workers::kTesseractOcrWorkerMaximumTessdataPathBytes)) return invalid();

        if (request.operation == "list_languages") {
            if (json.size() != 3U) return invalid();
            return request;
        }
        if (request.operation != "recognize_rgb24" || json.size() != 9U ||
            !json.contains("input_path") || !json.at("input_path").is_string() ||
            !json.contains("languages") || !json.at("languages").is_array()) return invalid();

        const auto& input_path = json.at("input_path").get_ref<const std::string&>();
        if (input_path.find('\0') != std::string::npos ||
            input_path.size() > nudglet::workers::kTesseractOcrWorkerMaximumPathBytes) return invalid();
        request.input_path = path_from_utf8(input_path);
        std::uint64_t width{};
        std::uint64_t height{};
        std::uint64_t stride{};
        std::uint64_t dpi{};
        if (!unsigned_member(json, "width", width) || !unsigned_member(json, "height", height) ||
            !unsigned_member(json, "stride", stride) || !unsigned_member(json, "dpi", dpi) ||
            width == 0U || height == 0U || width > nudglet::workers::kTesseractOcrWorkerMaximumDimension ||
            height > nudglet::workers::kTesseractOcrWorkerMaximumDimension ||
            width * height > nudglet::workers::kTesseractOcrWorkerMaximumPixels ||
            width * 3U != stride || stride * height > nudglet::workers::kTesseractOcrWorkerMaximumImageBytes ||
            dpi < kMinimumDpi || dpi > kMaximumDpi || width > static_cast<std::uint64_t>(INT_MAX) ||
            height > static_cast<std::uint64_t>(INT_MAX) || stride > static_cast<std::uint64_t>(INT_MAX)) {
            return invalid();
        }
        request.width = static_cast<std::uint32_t>(width);
        request.height = static_cast<std::uint32_t>(height);
        request.stride = static_cast<std::size_t>(stride);
        request.dpi = static_cast<std::uint32_t>(dpi);
        if (!valid_path(request.input_path, nudglet::workers::kTesseractOcrWorkerMaximumPathBytes)) return invalid();

        const auto& languages = json.at("languages");
        if (languages.empty() || languages.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguages) {
            return invalid();
        }
        std::set<std::string> unique;
        for (const auto& value : languages) {
            if (!value.is_string()) return invalid();
            auto language = value.get<std::string>();
            if (!valid_language(language) || !unique.insert(language).second) return invalid();
            request.languages.push_back(std::move(language));
        }
        return request;
    } catch (const Json::exception&) {
        return invalid();
    }
}

[[nodiscard]] OperationResult<std::vector<std::string>> installed_languages(
    const std::filesystem::path& directory, bool& directory_available) {
    directory_available = false;
    std::error_code error_code;
    const auto status = std::filesystem::symlink_status(directory, error_code);
    if (error_code == std::errc::no_such_file_or_directory ||
        (!error_code && !std::filesystem::is_directory(status)) || std::filesystem::is_symlink(status)) {
        return std::vector<std::string>{};
    }
    if (error_code) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The selected local OCR language-data directory cannot be inspected."};
    }
    directory_available = true;
    std::vector<std::string> result;
    std::filesystem::directory_iterator iterator(directory, std::filesystem::directory_options::skip_permission_denied,
                                                 error_code);
    if (error_code) {
        directory_available = false;
        return OperationError{OperationErrorCode::permission_denied,
                              "The selected local OCR language-data directory cannot be read."};
    }
    const std::filesystem::directory_iterator end;
    for (; iterator != end; iterator.increment(error_code)) {
        if (error_code) {
            directory_available = false;
            return OperationError{OperationErrorCode::io_error,
                                  "The selected local OCR language-data directory could not be enumerated."};
        }
        const auto filename = path_to_utf8(iterator->path().filename());
        constexpr std::string_view suffix{".traineddata"};
        if (filename.size() <= suffix.size() || !filename.ends_with(suffix)) continue;
        const auto language = filename.substr(0U, filename.size() - suffix.size());
        if (!valid_language(language)) continue;
        std::error_code entry_error;
        const auto entry_status = iterator->symlink_status(entry_error);
        if (entry_error || std::filesystem::is_symlink(entry_status) ||
            !std::filesystem::is_regular_file(entry_status)) continue;
        result.push_back(language);
        if (result.size() > kMaximumTessdataLanguages) {
            return unsupported("The selected local language directory has more data files than the worker can report.");
        }
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

#if defined(_WIN32)
struct UniqueHandle {
    HANDLE value{INVALID_HANDLE_VALUE};
    ~UniqueHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    UniqueHandle() = default;
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;
};
#else
struct UniqueFd {
    int value{-1};
    ~UniqueFd() { if (value >= 0) ::close(value); }
    UniqueFd() = default;
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
};
#endif

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_rgb24_file(const OcrRequest& request) {
    const auto expected_size = request.stride * static_cast<std::size_t>(request.height);
    std::vector<std::uint8_t> bytes(expected_size);
#if defined(_WIN32)
    UniqueHandle file;
    file.value = CreateFileW(request.input_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file.value == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return OperationError{OperationErrorCode::not_found, "The rendered OCR image artifact was not found."};
        }
        if (code == ERROR_ACCESS_DENIED) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The rendered OCR image artifact is not accessible."};
        }
        return io_error();
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (!GetFileInformationByHandleEx(file.value, FileAttributeTagInfo, &tag_info, sizeof(tag_info)) ||
        (tag_info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        return invalid("OCR input must be a regular local image artifact without a reparse point.");
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value, &size) || size.QuadPart < 0 ||
        static_cast<std::uint64_t>(size.QuadPart) != expected_size) {
        return io_error("The rendered OCR image size does not match its declared RGB24 geometry.");
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read_bytes{};
        if (!ReadFile(file.value, bytes.data() + offset, chunk, &read_bytes, nullptr) || read_bytes == 0U) {
            return io_error("The rendered OCR image could not be read completely.");
        }
        offset += read_bytes;
    }
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    UniqueFd file;
    file.value = ::open(request.input_path.c_str(), flags);
    if (file.value < 0) {
        if (errno == ENOENT) {
            return OperationError{OperationErrorCode::not_found, "The rendered OCR image artifact was not found."};
        }
        if (errno == EACCES) {
            return OperationError{OperationErrorCode::permission_denied,
                                  "The rendered OCR image artifact is not accessible."};
        }
        if (errno == ELOOP) {
            return invalid("OCR input must be a regular local image artifact without a symbolic link.");
        }
        return io_error();
    }
    struct stat metadata {};
    if (::fstat(file.value, &metadata) != 0 || !S_ISREG(metadata.st_mode) || metadata.st_size < 0 ||
        static_cast<std::uint64_t>(metadata.st_size) != expected_size) {
        return io_error("OCR input is not a regular artifact with the declared RGB24 byte count.");
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(file.value, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return io_error("The rendered OCR image could not be read completely.");
        offset += static_cast<std::size_t>(count);
    }
#endif
    return bytes;
}

[[nodiscard]] OperationResult<Json> perform_language_query(const OcrRequest& request) {
    bool directory_available = false;
    auto found = installed_languages(request.tessdata_directory, directory_available);
    if (const auto* failure = std::get_if<OperationError>(&found)) return *failure;
    auto languages = std::get<std::vector<std::string>>(std::move(found));
    const auto* version = tesseract::TessBaseAPI::Version();
    std::string version_text = version == nullptr ? std::string{} : std::string(version);
    if (version_text.empty() || version_text.size() > kMaximumVersionBytes) {
        return OperationError{OperationErrorCode::internal_error,
                              "The local Tesseract engine did not report a supported version string."};
    }
    return Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                {"tessdata_directory_available", directory_available},
                {"tesseract_version", std::move(version_text)},
                {"installed_languages", std::move(languages)}};
}

[[nodiscard]] OperationResult<Json> perform_recognition(const OcrRequest& request) {
    bool directory_available = false;
    auto found = installed_languages(request.tessdata_directory, directory_available);
    if (const auto* failure = std::get_if<OperationError>(&found)) return *failure;
    if (!directory_available) {
        return OperationError{OperationErrorCode::not_found,
                              "The selected local Tesseract language-data directory is unavailable."};
    }
    const auto& available = std::get<std::vector<std::string>>(found);
    for (const auto& language : request.languages) {
        if (!std::binary_search(available.begin(), available.end(), language)) {
            return OperationError{OperationErrorCode::not_found,
                                  "One or more selected Tesseract language-data files are not installed locally."};
        }
    }
    auto rgb_result = read_rgb24_file(request);
    if (const auto* failure = std::get_if<OperationError>(&rgb_result)) return *failure;
    auto pixels = std::get<std::vector<std::uint8_t>>(std::move(rgb_result));

    std::string language_argument;
    for (const auto& language : request.languages) {
        if (!language_argument.empty()) language_argument.push_back('+');
        language_argument.append(language);
    }
    const auto tessdata_path_utf8 = path_to_utf8(request.tessdata_directory);
    tesseract::TessBaseAPI api;
    if (api.Init(tessdata_path_utf8.c_str(), language_argument.c_str(), tesseract::OEM_LSTM_ONLY) != 0) {
        return OperationError{OperationErrorCode::unsupported,
                              "Tesseract could not initialize with the selected locally installed language data."};
    }
    api.SetSourceResolution(static_cast<int>(request.dpi));
    api.SetPageSegMode(tesseract::PSM_AUTO);
    api.SetImage(pixels.data(), static_cast<int>(request.width), static_cast<int>(request.height), 3,
                 static_cast<int>(request.stride));
    if (api.Recognize(nullptr) != 0) {
        return OperationError{OperationErrorCode::unsupported,
                              "Tesseract could not recognize text in the rendered local page image."};
    }
    std::unique_ptr<tesseract::ResultIterator> iterator(api.GetIterator());
    Json blocks = Json::array();
    if (!iterator) {
        return Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                    {"width", request.width}, {"height", request.height}, {"status", "no_text"},
                    {"blocks", std::move(blocks)}};
    }

    std::size_t total_text_bytes = 0U;
    std::uint32_t order = 0U;
    do {
        std::unique_ptr<char[]> word(iterator->GetUTF8Text(tesseract::RIL_WORD));
        if (!word) continue;
        std::string text(word.get());
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' ||
                                 text.back() == '\n')) text.pop_back();
        std::size_t first = 0U;
        while (first < text.size() && (text[first] == ' ' || text[first] == '\t' ||
                                       text[first] == '\r' || text[first] == '\n')) ++first;
        if (first > 0U) text.erase(0U, first);
        if (text.empty()) continue;

        int left{};
        int top{};
        int right{};
        int bottom{};
        if (!iterator->BoundingBox(tesseract::RIL_WORD, &left, &top, &right, &bottom) || left < 0 || top < 0 ||
            right <= left || bottom <= top || right > static_cast<int>(request.width) ||
            bottom > static_cast<int>(request.height)) {
            return OperationError{OperationErrorCode::unsupported,
                                  "Tesseract returned text with invalid page coordinates."};
        }
        const char* word_language_raw = iterator->WordRecognitionLanguage();
        std::string word_language = word_language_raw == nullptr ? std::string{} : std::string(word_language_raw);
        if (word_language.empty() && request.languages.size() == 1U) word_language = request.languages.front();
        if (!valid_language(word_language) ||
            std::find(request.languages.begin(), request.languages.end(), word_language) == request.languages.end()) {
            return OperationError{OperationErrorCode::unsupported,
                                  "Tesseract did not return an unambiguous selected language for each text block."};
        }
        const auto confidence = iterator->Confidence(tesseract::RIL_WORD);
        if (!std::isfinite(confidence) || confidence < 0.0F || confidence > 100.0F) {
            return OperationError{OperationErrorCode::unsupported,
                                  "Tesseract returned an invalid text confidence value."};
        }
        if (blocks.size() >= nudglet::workers::kTesseractOcrWorkerMaximumBlocks ||
            text.size() > nudglet::workers::kTesseractOcrWorkerMaximumTextBytes - total_text_bytes) {
            return unsupported("OCR text exceeds the bounded worker response capacity; no partial page was returned.");
        }
        total_text_bytes += text.size();
        blocks.push_back(Json{{"text", std::move(text)}, {"left", static_cast<std::uint32_t>(left)},
                              {"top", static_cast<std::uint32_t>(top)},
                              {"right", static_cast<std::uint32_t>(right)},
                              {"bottom", static_cast<std::uint32_t>(bottom)}, {"order", order++},
                              {"confidence", static_cast<double>(confidence) / 100.0},
                              {"language", std::move(word_language)}});
    } while (iterator->Next(tesseract::RIL_WORD));

    return Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                {"width", request.width}, {"height", request.height},
                {"status", blocks.empty() ? "no_text" : "complete"}, {"blocks", std::move(blocks)}};
}

[[nodiscard]] OperationResult<Json> process_request(const OcrRequest& request) {
    if (request.operation == "list_languages") return perform_language_query(request);
    return perform_recognition(request);
}

[[nodiscard]] std::string error_code_name(OperationErrorCode code) {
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
        const auto encoded_payload = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        auto frame = nudglet::workers::encode_worker_frame(
            WorkerMessage{nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id), encoded_payload});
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
                                 "The isolated local OCR worker could not complete the operation."};
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                            {"code", error_code_name(failure.code)}, {"message", failure.message}});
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
    if (!write_frame(WorkerMessageType::progress, request_message.request_id,
                     Json{{"percent", 5U}, {"stage", "validating"}})) return 3;

    auto parsed = parse_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    const auto& request = std::get<OcrRequest>(parsed);
    if (request.operation == "recognize_rgb24" &&
        !write_frame(WorkerMessageType::progress, request_message.request_id,
                     Json{{"percent", 25U}, {"stage", "initializing"}})) return 3;

    auto result = process_request(request);
    if (const auto* failure = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    if (request.operation == "recognize_rgb24" &&
        !write_frame(WorkerMessageType::progress, request_message.request_id,
                     Json{{"percent", 95U}, {"stage", "complete"}})) return 3;
    if (!write_frame(WorkerMessageType::result, request_message.request_id,
                     std::get<Json>(std::move(result)))) {
        return send_error(request_message.request_id,
                          unsupported("OCR result exceeded the bounded worker response frame; no partial page was returned."))
                   ? 0
                   : 3;
    }
    return 0;
}
