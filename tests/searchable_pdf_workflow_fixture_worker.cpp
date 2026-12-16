// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <array>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace nudglet::workers;

[[nodiscard]] fs::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return fs::path(encoded);
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    const auto encoded = encode_worker_frame({kWorkerProtocolVersion, type, std::string(request_id), payload.dump()});
    const auto* frame = std::get_if<std::vector<std::uint8_t>>(&encoded);
    if (frame == nullptr) return false;
    std::cout.write(reinterpret_cast<const char*>(frame->data()), static_cast<std::streamsize>(frame->size()));
    std::cout.flush();
    return static_cast<bool>(std::cout);
}

[[nodiscard]] bool write_exclusive(const fs::path& path, std::string_view contents) {
#if defined(_WIN32)
    const auto file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < contents.size()) {
        DWORD written = 0U;
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        if (!::WriteFile(file, contents.data() + offset, amount, &written, nullptr) || written == 0U) {
            okay = false;
            break;
        }
        offset += written;
    }
    if (okay && !::FlushFileBuffers(file)) okay = false;
    ::CloseHandle(file);
    if (!okay) static_cast<void>(::DeleteFileW(path.c_str()));
    return okay;
#else
    const auto descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                   S_IRUSR | S_IWUSR);
    if (descriptor < 0) return false;
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < contents.size()) {
        const auto written = ::write(descriptor, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            okay = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && ::fsync(descriptor) != 0) okay = false;
    ::close(descriptor);
    if (!okay) static_cast<void>(::unlink(path.c_str()));
    return okay;
#endif
}

[[nodiscard]] std::string read_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] bool write_render(const fs::path& path, bool corrupt_visual) {
    const std::array<char, 3U> normal{'\x12', '\x34', '\x56'};
    const std::array<char, 3U> altered{'\x12', '\x34', '\x57'};
    const auto& pixels = corrupt_visual ? altered : normal;
    return write_exclusive(path, std::string_view(pixels.data(), pixels.size()));
}

int worker_mode(int argc, char** argv) {
    const bool framed_worker = argc == 2 && std::string_view(argv[1]) == "--protocol-stdio-v1";
    const bool tesseract_worker = argc == 1;
    if (!framed_worker && !tesseract_worker) return -1;
    WorkerFrameDecoder decoder;
    std::vector<WorkerMessage> messages;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t total{};
    for (;;) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read = std::cin.gcount();
        if (read > 0) {
            const auto amount = static_cast<std::size_t>(read);
            if (amount > (2U << 20U) - total) return 40;
            total += amount;
            const auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
            if (std::holds_alternative<nudglet::OperationError>(decoded)) return 41;
            const auto& batch = std::get<std::vector<WorkerMessage>>(decoded);
            messages.insert(messages.end(), batch.begin(), batch.end());
        }
        if (std::cin.eof()) break;
        if (!std::cin) return 42;
    }
    if (decoder.buffered_bytes() != 0U || messages.size() != 2U ||
        messages[0].type != WorkerMessageType::hello || messages[1].type != WorkerMessageType::request ||
        messages[0].request_id != messages[1].request_id) return 43;
    const auto request = Json::parse(messages[1].payload_json);
    if (!request.is_object() || !request.contains("operation") || !request.at("operation").is_string()) return 44;
    const auto& operation = request.at("operation").get_ref<const std::string&>();
    if (!write_frame(WorkerMessageType::hello, messages[1].request_id, Json::object())) return 45;

    if (tesseract_worker) {
        if (!request.contains("protocol_version") ||
            request.at("protocol_version") != nudglet::workers::kTesseractOcrWorkerProtocolVersion) return 46;
        if (operation == "list_languages") {
            return write_frame(WorkerMessageType::result, messages[1].request_id,
                Json{{"protocol_version", 1U}, {"tessdata_directory_available", true},
                     {"tesseract_version", "fixture"}, {"installed_languages", Json::array({"eng"})}}) ? 0 : 47;
        }
        if (operation != "recognize_rgb24") return 48;
        const auto width = request.at("width").get<std::uint32_t>();
        const auto height = request.at("height").get<std::uint32_t>();
        const Json block{{"text", "Recognized fixture"}, {"left", 0U}, {"top", 0U},
                         {"right", width}, {"bottom", height}, {"order", 0U},
                         {"confidence", 0.99}, {"language", "eng"}};
        const Json response{{"protocol_version", 1U}, {"width", width}, {"height", height},
                            {"status", "complete"}, {"blocks", Json::array({block})}};
        return write_frame(WorkerMessageType::result, messages[1].request_id, response) ? 0 : 49;
    }

    if (operation == "add_searchable_text") {
        const auto input_path = path_from_utf8(request.at("input_path").get<std::string>());
        const auto output_path = path_from_utf8(request.at("output_path").get<std::string>());
        std::error_code error;
        const auto input_bytes = fs::file_size(input_path, error);
        if (error || !request.contains("pages") || !request.at("pages").is_array()) return 50;
        const auto source_contents = read_file(input_path);
        std::string body = source_contents;
        if (body.empty() || body.back() != '\n') body.push_back('\n');
        body.append("TEXT:");
        std::size_t block_count{};
        std::size_t no_text_page_count{};
        for (const auto& page : request.at("pages")) {
            if (page.at("state") == "no_text") ++no_text_page_count;
            for (const auto& block : page.at("blocks")) {
                body.append(block.at("text").get<std::string>()).push_back('\n');
                ++block_count;
            }
        }
        if (!write_exclusive(output_path, body)) return 51;
        if (!write_frame(WorkerMessageType::progress, messages[1].request_id,
                         Json{{"phase", "write_text_layer"},
                              {"completed_pages", request.at("pages").size()},
                              {"total_pages", request.at("pages").size()}})) return 52;
        const Json response{{"operation", operation}, {"protocol_version", 1U},
            {"podofo_api_release", "1.1.3"}, {"source_bytes", input_bytes},
            {"output_bytes", body.size()}, {"page_count", request.at("pages").size()},
            {"text_block_count", block_count}, {"no_text_page_count", no_text_page_count},
            {"output_path", request.at("output_path")}, {"original_page_content_retained", true},
            {"text_rendering_mode", "invisible"}, {"visual_preservation_independently_verified", false},
            {"limitations", Json::array({"Fixture writer; independent visual verification is performed by PDFium."})}};
        return write_frame(WorkerMessageType::result, messages[1].request_id, response) ? 0 : 53;
    }

    if (!request.contains("input_path")) return 54;
    const auto input_path = path_from_utf8(request.at("input_path").get<std::string>());
    std::error_code error;
    const auto input_bytes = fs::file_size(input_path, error);
    if (error) return 55;
    const auto contents = read_file(input_path);
    const bool corrupt_visual = contents.find("VERIFYFAIL") != std::string::npos &&
                                contents.find("TEXT:") != std::string::npos;
    Json response{{"operation", operation}, {"input_bytes", input_bytes}, {"page_count", 1U}};
    if (operation == "inspect") {
        response["pages"] = Json::array({Json{{"page_index", 0U}, {"width_points", 612.0},
                                               {"height_points", 792.0}}});
    } else if (operation == "extract_text") {
        const auto marker = contents.find("TEXT:");
        const std::string text = marker == std::string::npos ? std::string{} : contents.substr(marker + 5U);
        response["page_index"] = request.at("page_index");
        response["page_character_count"] = text.size();
        response["text_truncated"] = false;
        response["text_utf8"] = text;
    } else if (operation == "render_rgb24") {
        const auto output_path = path_from_utf8(request.at("output_path").get<std::string>());
        if (!write_render(output_path, corrupt_visual)) return 56;
        response["page_index"] = request.at("page_index");
        response["dpi"] = request.at("dpi");
        response["width_pixels"] = 1U;
        response["height_pixels"] = 1U;
        response["pixel_format"] = "rgb24";
        response["row_stride_bytes"] = 3U;
        response["byte_count"] = 3U;
    } else {
        return 57;
    }
    return write_frame(WorkerMessageType::result, messages[1].request_id, response) ? 0 : 58;
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    static_cast<void>(::_setmode(::_fileno(stdin), _O_BINARY));
    static_cast<void>(::_setmode(::_fileno(stdout), _O_BINARY));
#endif
    return worker_mode(argc, argv);
}
