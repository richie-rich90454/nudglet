// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/process.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/worker_protocol.h"
#include "near_duplicate_pdfium_provider.h"
#include "table_rescue_pdfium_provider.h"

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
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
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

[[nodiscard]] bool write_fixture_artifact_exclusive(const std::filesystem::path& path) {
    const std::array<std::uint8_t, 6U> pixels{255U, 0U, 0U, 0U, 255U, 0U};
#if defined(_WIN32)
    const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0U;
    const bool okay = WriteFile(handle, pixels.data(), static_cast<DWORD>(pixels.size()), &written, nullptr) != 0 &&
                      written == pixels.size() && FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    if (!okay) DeleteFileW(path.c_str());
    return okay;
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) return false;
    std::size_t offset = 0U;
    bool okay = true;
    while (offset < pixels.size()) {
        const auto written = ::write(descriptor, pixels.data() + offset, pixels.size() - offset);
        if (written <= 0) { okay = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (okay && ::fsync(descriptor) != 0) okay = false;
    ::close(descriptor);
    if (!okay) static_cast<void>(std::filesystem::remove(path));
    return okay;
#endif
}

int worker_mode(int argc, char** argv) {
    const bool pdfium_mode = argc == 2 && std::string_view(argv[1]) == "--protocol-stdio-v1";
    const bool tesseract_mode = argc == 1;
    if (!pdfium_mode && !tesseract_mode) return -1;
    if (tesseract_mode && std::cin.peek() == std::char_traits<char>::eof()) {
        std::cin.clear();
        return -1;
    }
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
            if (const auto* error = std::get_if<OperationError>(&decoded)) return 41;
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

    if (tesseract_mode) {
        if (operation == "list_languages") {
            return write_frame(WorkerMessageType::result, messages[1].request_id,
                               Json{{"protocol_version", kTesseractOcrWorkerProtocolVersion},
                                    {"tessdata_directory_available", true},
                                    {"tesseract_version", "5.5.0"},
                                    {"installed_languages", Json::array({"eng"})}}) ? 0 : 50;
        }
        if (operation == "recognize_rgb24") {
            const auto width = request.at("width").get<std::uint32_t>();
            const auto height = request.at("height").get<std::uint32_t>();
            const auto language = request.at("languages").at(0).get<std::string>();
            return write_frame(WorkerMessageType::result, messages[1].request_id,
                               Json{{"protocol_version", kTesseractOcrWorkerProtocolVersion},
                                    {"width", width}, {"height", height}, {"status", "complete"},
                                    {"blocks", Json::array({Json{{"text", "Local OCR fixture"},
                                        {"left", 0U}, {"top", 0U}, {"right", width},
                                        {"bottom", height}, {"order", 0U}, {"confidence", 0.92},
                                        {"language", language}}})}}) ? 0 : 51;
        }
        return write_frame(WorkerMessageType::error, messages[1].request_id,
                           Json{{"protocol_version", kTesseractOcrWorkerProtocolVersion},
                                {"code", "unsupported"}, {"message", "Unsupported test operation."}}) ? 0 : 52;
    }

    const auto input_path = request.at("input_path").get<std::string>();
    if (path_from_utf8(input_path).filename() == std::filesystem::path("encrypted.pdf")) {
        return write_frame(WorkerMessageType::error, messages[1].request_id,
                           Json{{"error_code", "unsupported"}}) ? 0 : 46;
    }
    Json response{{"operation", operation}, {"input_bytes", 123U}, {"page_count", 2U}};
    if (operation == "inspect") {
        response["pages"] = Json::array({Json{{"page_index", 0U}, {"width_points", 612.0}, {"height_points", 792.0}},
                                          Json{{"page_index", 1U}, {"width_points", 420.0}, {"height_points", 595.0}}});
    } else if (operation == "extract_text") {
        const bool hybrid_scanned_page = messages[1].request_id == "near-duplicate-hybrid-pdf-text-1";
        response["page_index"] = request.at("page_index");
        response["page_character_count"] = hybrid_scanned_page ? 0U : 14U;
        response["text_truncated"] = false;
        response["text_utf8"] = hybrid_scanned_page ? "" : "Fixture — text";
    } else if (operation == "extract_text_layout") {
        response["page_index"] = request.at("page_index");
        response["page_width_points"] = 612.0;
        response["page_height_points"] = 792.0;
        response["layout_truncated"] = false;
        const auto first_x = messages[1].request_id == "pdfium-layout-invalid" ? -1.0 : 20.0;
        response["spans"] = Json::array({
            Json{{"text_utf8", "Amount"}, {"x_points", first_x}, {"y_points", 30.0},
                 {"width_points", 35.0}, {"height_points", 12.0}, {"line_index", 0U}},
            Json{{"text_utf8", "42.00"}, {"x_points", 430.0}, {"y_points", 30.0},
                 {"width_points", 28.0}, {"height_points", 12.0}, {"line_index", 0U}},
            Json{{"text_utf8", "Total"}, {"x_points", 20.0}, {"y_points", 50.0},
                 {"width_points", 25.0}, {"height_points", 12.0}, {"line_index", 1U}},
            Json{{"text_utf8", "84.00"}, {"x_points", 430.0}, {"y_points", 50.0},
                 {"width_points", 28.0}, {"height_points", 12.0}, {"line_index", 1U}},
        });
    } else if (operation == "render_rgb24") {
        const auto output_path = path_from_utf8(request.at("output_path").get<std::string>());
        if (!write_fixture_artifact_exclusive(output_path)) {
            return write_frame(WorkerMessageType::error, messages[1].request_id,
                               Json{{"error_code", "invalid_input"}}) ? 0 : 47;
        }
        response["page_index"] = request.at("page_index");
        response["dpi"] = request.at("dpi");
        response["width_pixels"] = 2U;
        response["height_pixels"] = 1U;
        response["pixel_format"] = "rgb24";
        response["row_stride_bytes"] = 6U;
        response["byte_count"] = 6U;
        response["page_width_points"] = 1.0;
        response["page_height_points"] = 1.0;
    } else {
        return write_frame(WorkerMessageType::error, messages[1].request_id,
                           Json{{"error_code", "unsupported"}}) ? 0 : 48;
    }
    return write_frame(WorkerMessageType::result, messages[1].request_id, response) ? 0 : 49;
}

[[nodiscard]] bool check(bool condition, std::string_view message) {
    if (!condition) std::cerr << "PDFium worker client protocol test failed: " << message << '\n';
    return condition;
}

int client_tests() {
    const auto executable = platform::current_executable_path();
    if (!check(std::holds_alternative<std::filesystem::path>(executable), "resolve the isolated fixture executable")) return 1;
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = std::filesystem::temp_directory_path() /
                      ("nudglet-pdfium-worker-client-" + std::to_string(unique));
    std::error_code filesystem_error;
    if (!std::filesystem::create_directory(root, filesystem_error) || filesystem_error) {
        return check(false, "create the private test directory") ? 0 : 2;
    }
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{root};
    const auto input = root / "fixture.pdf";
    {
        std::ofstream file(input, std::ios::binary | std::ios::out | std::ios::trunc);
        file << "not parsed by the protocol fixture";
        if (!file) return check(false, "create a local input path for the fake worker") ? 0 : 3;
    }
    PdfiumWorkerClientOptions options;
    options.executable = std::get<std::filesystem::path>(executable);
    options.timeout = std::chrono::seconds{10};
    const PdfiumWorkerClient client(options);

    const auto inspected = client.inspect_document(input, "pdfium-inspect-1");
    const auto* info = std::get_if<PdfiumDocumentInfo>(&inspected);
    if (!check(info != nullptr, "decode inspect response through the framed child-process protocol")) return 4;
    if (!check(info->page_count == 2U && info->pages.size() == 2U && info->input_bytes == 123U &&
                   info->pages[1].width_points == 420.0,
               "preserve bounded document and page metadata")) return 5;

    const auto text = client.extract_page_text(input, 1U, "pdfium-text-1");
    const auto* page_text = std::get_if<PdfiumPageText>(&text);
    if (!check(page_text != nullptr && page_text->page_index == 1U && page_text->page_count == 2U &&
                   page_text->text_utf8 == "Fixture — text" && !page_text->truncated &&
                   page_text->input_bytes == 123U,
               "decode selected-page UTF-8 extraction and preserve its input-size cross-check")) return 6;

    const auto layout = client.extract_page_text_layout(input, 0U, "pdfium-layout-1");
    const auto* page_layout = std::get_if<PdfiumPageTextLayout>(&layout);
    if (!check(page_layout != nullptr && page_layout->page_index == 0U && page_layout->page_count == 2U &&
                   page_layout->input_bytes == 123U && page_layout->page_width_points == 612.0 &&
                   page_layout->page_height_points == 792.0 && !page_layout->truncated &&
                   page_layout->spans.size() == 4U && page_layout->spans[1].text_utf8 == "42.00" &&
                   page_layout->spans[1].x_points == 430.0 && page_layout->spans[1].line_index == 0U,
               "decode bounded positioned text spans with page geometry")) return 11;

    const auto invalid_layout = client.extract_page_text_layout(input, 0U, "pdfium-layout-invalid");
    const auto* invalid_layout_error = std::get_if<OperationError>(&invalid_layout);
    if (!check(invalid_layout_error != nullptr &&
                   invalid_layout_error->code == OperationErrorCode::invalid_input,
               "reject positioned-text spans with coordinates outside the page coordinate domain")) return 12;

    std::vector<std::byte> staged_pdf_bytes(123U, static_cast<std::byte>('x'));
    auto pdfium_table_provider = nudglet::desktop::make_table_rescue_pdfium_provider(
        options, root / "pdfium-provider-cache");
    nudglet::diagnostics::TableRescueSourceView table_source;
    table_source.source_reference = "fixture.pdf";
    table_source.source_kind = nudglet::diagnostics::TableRescueSourceKind::pdf_document;
    table_source.document_bytes = staged_pdf_bytes;
    const auto table_evidence = pdfium_table_provider.evidence(table_source, 1U, 4U, {});
    const auto* candidates = std::get_if<std::vector<nudglet::diagnostics::TableRescueCandidateEvidence>>(
        &table_evidence);
    if (!check(candidates != nullptr && candidates->size() == 1U &&
                   candidates->front().page_number == 1U && candidates->front().rows.size() == 2U &&
                   candidates->front().expected_column_count == 2U &&
                   candidates->front().rows[1][1].display_text == "84.00",
               "build review-only PDF table evidence from repeated positioned-text alignment")) return 13;
    if (!check(std::filesystem::exists(root / "pdfium-provider-cache") &&
                   std::filesystem::directory_iterator(root / "pdfium-provider-cache") ==
                       std::filesystem::directory_iterator(),
               "remove the private PDF staging workspace after extraction")) return 14;

    staged_pdf_bytes[0] = static_cast<std::byte>('%');
    staged_pdf_bytes[1] = static_cast<std::byte>('P');
    staged_pdf_bytes[2] = static_cast<std::byte>('D');
    staged_pdf_bytes[3] = static_cast<std::byte>('F');
    staged_pdf_bytes[4] = static_cast<std::byte>('-');
    auto pdfium_near_duplicate_extractor =
        nudglet::desktop::make_near_duplicate_pdfium_text_extractor(options,
                                                                     root / "near-duplicate-provider-cache");
    const auto extracted_near_duplicate_text = pdfium_near_duplicate_extractor(staged_pdf_bytes, 4'096U, {});
    const auto* extracted_text = std::get_if<std::string>(&extracted_near_duplicate_text);
    if (!check(extracted_text != nullptr && *extracted_text == "Fixture — text\nFixture — text",
               "extract real page text through the bounded isolated PDFium worker adapter")) return 15;
    if (!check(std::filesystem::exists(root / "near-duplicate-provider-cache") &&
                   std::filesystem::directory_iterator(root / "near-duplicate-provider-cache") ==
                       std::filesystem::directory_iterator(),
               "remove the private near-duplicate PDF staging workspace after extraction")) return 16;
    const auto capped_near_duplicate_text = pdfium_near_duplicate_extractor(staged_pdf_bytes, 4U, {});
    if (!check(std::holds_alternative<OperationError>(capped_near_duplicate_text),
               "reject PDFium output that exceeds the requested aggregate text budget")) return 17;
    if (!check(std::filesystem::directory_iterator(root / "near-duplicate-provider-cache") ==
                   std::filesystem::directory_iterator(),
               "clean the private staging file after a PDFium output-limit failure")) return 18;
    const auto absent_worker = nudglet::desktop::make_near_duplicate_pdfium_text_extractor(
        PdfiumWorkerClientOptions{}, root / "near-duplicate-no-worker-cache");
    if (!check(!absent_worker, "leave PDF extraction unconfigured when the optional worker is absent")) return 19;

    const auto tessdata = root / "tessdata";
    std::filesystem::create_directory(tessdata, filesystem_error);
    if (!check(!filesystem_error, "create an explicit local tessdata directory for the OCR fixture")) return 20;
    {
        std::ofstream model(tessdata / "eng.traineddata", std::ios::binary | std::ios::out | std::ios::trunc);
        model << "fixture";
        if (!check(static_cast<bool>(model), "create the selected local language model fixture")) return 21;
    }
    TesseractOcrWorkerClientOptions ocr_options;
    ocr_options.executable = std::get<std::filesystem::path>(executable);
    ocr_options.timeout = std::chrono::seconds{10};
    PdfiumWorkerClientOptions pdf_ocr_options = options;
    auto ocr_extractor = nudglet::desktop::make_near_duplicate_tesseract_ocr_extractor(
        ocr_options, tessdata, {"eng"}, pdf_ocr_options, root / "near-duplicate-ocr-cache");
    if (!check(static_cast<bool>(ocr_extractor), "configure the isolated local OCR provider")) return 22;

    std::vector<std::uint8_t> bmp(62U, 0U);
    bmp[0U] = 'B'; bmp[1U] = 'M';
    const auto store_u16 = [&](std::size_t offset, std::uint16_t value) {
        bmp[offset] = static_cast<std::uint8_t>(value & 0xffU);
        bmp[offset + 1U] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
    };
    const auto store_u32 = [&](std::size_t offset, std::uint32_t value) {
        for (std::size_t byte = 0U; byte < 4U; ++byte) {
            bmp[offset + byte] = static_cast<std::uint8_t>((value >> (byte * 8U)) & 0xffU);
        }
    };
    store_u32(2U, 62U); store_u32(10U, 54U); store_u32(14U, 40U);
    store_u32(18U, 2U); store_u32(22U, 1U); store_u16(26U, 1U); store_u16(28U, 24U);
    store_u32(34U, 8U); store_u32(38U, 2'835U); store_u32(42U, 2'835U);
    const auto image_bytes = std::span<const std::byte>{reinterpret_cast<const std::byte*>(bmp.data()), bmp.size()};
    const auto image_text = ocr_extractor(image_bytes, 4'096U, {});
    const auto* recognized_image = std::get_if<std::string>(&image_text);
    if (!check(recognized_image != nullptr && *recognized_image == "Local OCR fixture",
               "decode a bounded local raster and pass its private RGB24 artifact through isolated Tesseract")) return 23;
    if (!check(std::filesystem::exists(root / "near-duplicate-ocr-cache") &&
                   std::filesystem::directory_iterator(root / "near-duplicate-ocr-cache") ==
                       std::filesystem::directory_iterator(),
               "remove local OCR image staging artifacts after recognition")) return 24;

    const auto pdf_ocr_text = ocr_extractor(staged_pdf_bytes, 4'096U, {});
    const auto* recognized_pdf = std::get_if<std::string>(&pdf_ocr_text);
    if (!check(recognized_pdf != nullptr && *recognized_pdf == "Local OCR fixture\nLocal OCR fixture",
               "render every scanned PDF page through isolated PDFium and recognize with local Tesseract")) return 25;
    if (!check(std::filesystem::directory_iterator(root / "near-duplicate-ocr-cache") ==
                   std::filesystem::directory_iterator(),
               "remove all PDF and OCR render artifacts after local OCR")) return 26;

    PdfiumWorkerClientOptions hybrid_pdfium_options = options;
    TesseractOcrWorkerClientOptions hybrid_ocr_options = ocr_options;
    const auto hybrid_extractor =
        nudglet::desktop::make_near_duplicate_pdfium_tesseract_document_extractor(
            hybrid_pdfium_options, hybrid_ocr_options, tessdata, {"eng"},
            root / "near-duplicate-hybrid-cache");
    if (!check(static_cast<bool>(hybrid_extractor),
               "configure the combined local PDF text and OCR provider")) return 27;
    const auto hybrid_result = hybrid_extractor(staged_pdf_bytes, 4'096U, {});
    const auto* hybrid_evidence = std::get_if<nudglet::diagnostics::NearDuplicateLocalDocumentExtraction>(
        &hybrid_result);
    if (!check(hybrid_evidence != nullptr &&
                   hybrid_evidence->text == "Fixture — text\nLocal OCR fixture" && hybrid_evidence->ocr_used,
               "preserve searchable PDF page text and OCR only the scanned page")) return 28;
    if (!check(std::filesystem::exists(root / "near-duplicate-hybrid-cache") &&
                   std::filesystem::directory_iterator(root / "near-duplicate-hybrid-cache") ==
                       std::filesystem::directory_iterator(),
               "remove private PDF and RGB24 work artifacts after mixed-page extraction")) return 29;

    const auto artifact = root / "render.rgb24";
    const auto rendered = client.render_page_rgb24(input, 0U, 144U, artifact, "pdfium-render-1");
    const auto* page = std::get_if<PdfiumRenderedPage>(&rendered);
    if (!check(page != nullptr && page->width_pixels == 2U && page->height_pixels == 1U &&
                   page->row_stride_bytes == 6U && page->byte_count == 6U && page->artifact_path == artifact,
               "validate exact RGB24 output metadata and the exclusive artifact")) return 7;

    const auto existing_artifact = root / "keep.rgb24";
    {
        std::ofstream file(existing_artifact, std::ios::binary | std::ios::out | std::ios::trunc);
        file << "preserve";
    }
    const auto refused = client.render_page_rgb24(input, 0U, 144U, existing_artifact, "pdfium-render-existing");
    const auto* refused_error = std::get_if<OperationError>(&refused);
    if (!check(refused_error != nullptr && refused_error->code == OperationErrorCode::invalid_input,
               "reject a pre-existing output artifact")) return 8;
    {
        std::ifstream file(existing_artifact, std::ios::binary);
        const std::string contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (!check(contents == "preserve", "leave the pre-existing artifact unchanged")) return 9;
    }

    const auto encrypted_input = root / "encrypted.pdf";
    {
        std::ofstream file(encrypted_input, std::ios::binary | std::ios::out | std::ios::trunc);
        file << "fixture";
    }
    const auto unsupported = client.inspect_document(encrypted_input, "pdfium-encrypted-1");
    const auto* unsupported_error = std::get_if<OperationError>(&unsupported);
    if (!check(unsupported_error != nullptr && unsupported_error->code == OperationErrorCode::unsupported,
               "preserve an explicit unsupported-engine response")) return 10;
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
