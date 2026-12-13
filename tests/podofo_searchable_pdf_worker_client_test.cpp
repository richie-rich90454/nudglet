// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/process.h"
#include "nudglet/workers/podofo_searchable_pdf_worker_client.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

using namespace nudglet;
using namespace nudglet::workers;
using Json = nlohmann::json;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return std::filesystem::path(encoded);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    const auto encoded = encode_worker_frame({kWorkerProtocolVersion, type, std::string(request_id), payload.dump()});
    const auto* frame = std::get_if<std::vector<std::uint8_t>>(&encoded);
    if (frame == nullptr) return false;
    std::cout.write(reinterpret_cast<const char*>(frame->data()), static_cast<std::streamsize>(frame->size()));
    std::cout.flush();
    return static_cast<bool>(std::cout);
}

int worker_mode(int argc, char** argv) {
    if (argc != 2 || std::string_view(argv[1]) != "--protocol-stdio-v1") return -1;
    WorkerFrameDecoder decoder;
    std::vector<WorkerMessage> messages;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t total = 0U;
    for (;;) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read = std::cin.gcount();
        if (read > 0) {
            const auto amount = static_cast<std::size_t>(read);
            if (amount > (2U << 20U) - total) return 40;
            total += amount;
            const auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
            if (std::holds_alternative<OperationError>(decoded)) return 41;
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
    if (!request.is_object() || !request.contains("pages") || !request.at("pages").is_array()) return 44;
    if (!write_frame(WorkerMessageType::hello, messages[1].request_id, Json::object())) return 45;

    const auto& pages = request.at("pages");
    std::size_t block_count = 0U;
    std::size_t no_text_page_count = 0U;
    for (const auto& page : pages) {
        if (!page.contains("blocks") || !page.at("blocks").is_array()) return 46;
        block_count += page.at("blocks").size();
        if (page.contains("state") && page.at("state") == "no_text") ++no_text_page_count;
    }
    if (!write_frame(WorkerMessageType::progress, messages[1].request_id,
                     Json{{"phase", "write_text_layer"}, {"completed_pages", pages.size()},
                          {"total_pages", pages.size()}})) return 47;
    const auto output_path = request.at("output_path").get<std::string>();
    auto release = std::string{"1.1.3"};
    if (path_from_utf8(output_path).filename() == std::filesystem::path("wrong-release.pdf")) release = "1.1.2";
    const Json response{{"operation", "add_searchable_text"},
                        {"protocol_version", kPodofoSearchablePdfWorkerProtocolVersion},
                        {"podofo_api_release", release},
                        {"source_bytes", 123U},
                        {"output_bytes", 2048U},
                        {"page_count", pages.size()},
                        {"text_block_count", block_count},
                        {"no_text_page_count", no_text_page_count},
                        {"output_path", output_path},
                        {"original_page_content_retained", true},
                        {"text_rendering_mode", "invisible"},
                        {"visual_preservation_independently_verified", false},
                        {"limitations", Json::array({"Visual preservation is verified by the separate PDFium provider."})}};
    return write_frame(WorkerMessageType::result, messages[1].request_id, response) ? 0 : 48;
}

[[nodiscard]] bool check(bool condition, std::string_view message) {
    if (!condition) std::cerr << "PoDoFo searchable-PDF client protocol test failed: " << message << '\n';
    return condition;
}

[[nodiscard]] bool create_fixture_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream file(path, std::ios::binary | std::ios::out | std::ios::trunc);
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(file);
}

int client_tests() {
    const auto executable = platform::current_executable_path();
    if (!check(std::holds_alternative<std::filesystem::path>(executable), "resolve the isolated fixture executable")) return 1;
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = std::filesystem::temp_directory_path() /
                      ("nudglet-podofo-worker-client-" + std::to_string(unique));
    std::error_code filesystem_error;
    if (!std::filesystem::create_directory(root, filesystem_error) || filesystem_error) {
        return check(false, "create the isolated test directory") ? 0 : 2;
    }
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{root};
    const auto input = root / "source.pdf";
    const auto font = root / "font.ttf";
    if (!create_fixture_file(input, "local PDF fixture") || !create_fixture_file(font, "local font fixture")) {
        return check(false, "create local input and font paths") ? 0 : 3;
    }

    PodofoSearchablePdfWorkerClientOptions options;
    options.executable = std::get<std::filesystem::path>(executable);
    options.timeout = std::chrono::seconds{10};
    const PodofoSearchablePdfWorkerClient client(options);
    PodofoSearchablePdfWorkerRequest request;
    request.input_path_utf8 = path_to_utf8(input);
    request.output_path_utf8 = path_to_utf8(root / "output.pdf");
    request.font_path_utf8 = path_to_utf8(font);
    request.maximum_output_bytes = 4096U;
    PodofoSearchablePdfPage page;
    page.page_index = 0U;
    page.display_width_points = 612.0;
    page.display_height_points = 792.0;
    page.state = PodofoSearchablePdfPageState::complete;
    page.blocks.push_back({"block-1", "Recognized text", 20.0, 30.0, 100.0, 14.0, 0U, 0.98, "en"});
    request.pages.push_back(page);

    std::size_t completed_pages = 0U;
    const auto result = client.add_invisible_text(request, "podofo-success-1",
                                                   [&](const PodofoSearchablePdfWorkerProgress& progress) {
                                                       completed_pages = progress.completed_pages;
                                                   });
    const auto* metadata = std::get_if<PodofoSearchablePdfWorkerResult>(&result);
    if (!check(metadata != nullptr, "decode the exact pinned PoDoFo release and bounded result metadata")) return 4;
    if (!check(metadata->podofo_api_release == "1.1.3" && metadata->source_bytes == 123U &&
                   metadata->output_bytes == 2048U && metadata->page_count == 1U &&
                   metadata->text_block_count == 1U && metadata->text_is_invisible &&
                   metadata->original_page_content_retained && !metadata->visual_preservation_independently_verified &&
                   !metadata->limitations.empty() && metadata->output_path == root / "output.pdf" &&
                   completed_pages == 1U,
               "preserve counts, invisible-mode claim, explicit limitation, and bounded progress")) return 5;

    auto wrong_release_request = request;
    wrong_release_request.output_path_utf8 = path_to_utf8(root / "wrong-release.pdf");
    const auto wrong_release = client.add_invisible_text(wrong_release_request, "podofo-wrong-release-1");
    const auto* wrong_release_error = std::get_if<OperationError>(&wrong_release);
    if (!check(wrong_release_error != nullptr && wrong_release_error->code == OperationErrorCode::io_error,
               "reject a worker result from an unpinned PoDoFo release")) return 6;

    auto invalid_request = request;
    invalid_request.maximum_output_bytes = options.maximum_output_bytes + 1U;
    const auto rejected = client.add_invisible_text(invalid_request, "podofo-cap-1");
    const auto* rejected_error = std::get_if<OperationError>(&rejected);
    if (!check(rejected_error != nullptr && rejected_error->code == OperationErrorCode::invalid_input,
               "reject caller output limits that exceed the client bound before launching a worker")) return 7;
    return 0;
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    static_cast<void>(::_setmode(::_fileno(stdin), _O_BINARY));
    static_cast<void>(::_setmode(::_fileno(stdout), _O_BINARY));
#endif
    const auto mode_result = worker_mode(argc, argv);
    if (mode_result >= 0) return mode_result;
    return client_tests();
}
