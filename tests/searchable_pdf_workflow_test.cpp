// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/searchable_pdf_workflow.h"

#include "nudglet/platform/user_directories.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <variant>

#ifndef NUDGLET_SEARCHABLE_PDF_WORKFLOW_FIXTURE_PATH
#error "The workflow test requires its local multi-provider worker fixture executable path."
#endif

namespace {

namespace fs = std::filesystem;

struct FixtureFiles {
    fs::path root;
    fs::path source;
    fs::path font;
    fs::path tessdata;
    fs::path private_root;
    fs::path output;
};

struct CleanupDirectory {
    fs::path path;
    ~CleanupDirectory() {
        if (!path.empty()) {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }
    }
};

[[nodiscard]] bool write_new_file(const fs::path& path, std::string_view contents) {
    std::ofstream file(path, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!file) return false;
    file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    file.flush();
    return static_cast<bool>(file);
}

[[nodiscard]] FixtureFiles make_fixture_files(std::string_view source_contents) {
    static std::atomic<std::uint64_t> sequence{0U};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() /
        ("nudglet-searchable-workflow-" + std::to_string(tick) + "-" +
         std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
    std::error_code error;
    if (!fs::create_directory(root, error) || error) return {};
    const auto source = root / "source.pdf";
    const auto font = root / "font.ttf";
    const auto tessdata = root / "tessdata";
    const auto private_root = root / "private-data";
    const auto output = root / "output.pdf";
    if (!fs::create_directory(tessdata, error) || error || !write_new_file(source, source_contents)) {
        fs::remove_all(root, error);
        return {};
    }
    constexpr std::array<char, 12U> font_header{
        '\0', '\1', '\0', '\0', 'f', 'i', 'x', 't', 'u', 'r', 'e', '!'};
    if (!write_new_file(font, std::string_view(font_header.data(), font_header.size()))) {
        fs::remove_all(root, error);
        return {};
    }
    const auto private_result = nudglet::platform::ensure_private_directory(private_root);
    if (const auto* error_result = std::get_if<nudglet::OperationError>(&private_result)) {
        (void)error_result;
        fs::remove_all(root, error);
        return {};
    }
    return {root, source, font, tessdata, private_root, output};
}

[[nodiscard]] nudglet::diagnostics::SearchablePdfWorkflowRequest request_for(const FixtureFiles& files) {
    nudglet::diagnostics::SearchablePdfWorkflowRequest request;
    request.source_pdf_path = files.source;
    request.font_file_path = files.font;
    request.tessdata_directory = files.tessdata;
    request.private_workspace_root = files.private_root;
    request.output_pdf_path = files.output;
    request.languages = {{"eng", "en"}};
    request.ocr_dpi = 150U;
    return request;
}

[[nodiscard]] nudglet::diagnostics::SearchablePdfWorkflowOptions options_for_fixture() {
    const fs::path fixture{NUDGLET_SEARCHABLE_PDF_WORKFLOW_FIXTURE_PATH};
    nudglet::diagnostics::SearchablePdfWorkflowOptions options;
    options.pdfium.executable = fixture;
    options.tesseract.executable = fixture;
    options.podofo.executable = fixture;
    options.pdfium.timeout = std::chrono::seconds{15};
    options.tesseract.timeout = std::chrono::seconds{15};
    options.podofo.timeout = std::chrono::seconds{15};
    return options;
}

[[nodiscard]] std::string read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("Searchable PDF workflow composes local providers and independently verifies publication") {
    auto files = make_fixture_files("%PDF-1.7\nSOURCE\n");
    REQUIRE(!files.root.empty());
    CleanupDirectory cleanup{files.root};

    std::string progress_metadata;
    const auto progress = [&progress_metadata](const nudglet::diagnostics::SearchablePdfWorkflowProgress& value) {
        progress_metadata.append(std::to_string(value.stage_percent)).push_back(';');
    };
    const auto result = nudglet::diagnostics::make_searchable_pdf_from_file(
        request_for(files), options_for_fixture(), progress);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::SearchablePdfWorkflowReport>(result));
    const auto& report = std::get<nudglet::diagnostics::SearchablePdfWorkflowReport>(result);
    CHECK(report.page_count == 1U);
    CHECK(report.text_block_count == 1U);
    REQUIRE(report.minimum_block_confidence.has_value());
    CHECK(*report.minimum_block_confidence == 0.99);
    REQUIRE(report.mean_block_confidence.has_value());
    CHECK(*report.mean_block_confidence == 0.99);
    CHECK(report.output_structure_verified);
    CHECK(report.searchable_text_verified);
    CHECK(report.page_geometry_preserved);
    CHECK(report.page_visuals_preserved);
    CHECK(report.final_persisted_bytes_match_attested_bytes);
    CHECK(report.output_bytes == fs::file_size(files.output));
    CHECK(read_file(files.output).starts_with("%PDF-"));
    CHECK_FALSE(progress_metadata.empty());
    CHECK(progress_metadata.find("Recognized fixture") == std::string::npos);
    CHECK(std::none_of(report.provider_limitations.begin(), report.provider_limitations.end(),
                       [](const std::string& value) {
                           return value.find("Recognized fixture") != std::string::npos;
                       }));
    REQUIRE(fs::is_empty(files.private_root));
}

TEST_CASE("Searchable PDF workflow cancels and withholds output when output verification fails") {
    SECTION("pre-cancelled workflow") {
        auto files = make_fixture_files("%PDF-1.7\nSOURCE\n");
        REQUIRE(!files.root.empty());
        CleanupDirectory cleanup{files.root};
        std::stop_source cancellation;
        cancellation.request_stop();
        const auto cancelled = nudglet::diagnostics::make_searchable_pdf_from_file(
            request_for(files), options_for_fixture(), {}, cancellation.get_token());
        REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
        CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
        CHECK_FALSE(fs::exists(files.output));
        CHECK(fs::is_empty(files.private_root));
    }

    SECTION("independent visual mismatch") {
        auto files = make_fixture_files("%PDF-1.7\nVERIFYFAIL\n");
        REQUIRE(!files.root.empty());
        CleanupDirectory cleanup{files.root};
        const auto failed = nudglet::diagnostics::make_searchable_pdf_from_file(
            request_for(files), options_for_fixture());
        REQUIRE(std::holds_alternative<nudglet::OperationError>(failed));
        CHECK(std::get<nudglet::OperationError>(failed).code == nudglet::OperationErrorCode::unsupported);
        CHECK_FALSE(fs::exists(files.output));
        CHECK(fs::is_empty(files.private_root));
    }
}

TEST_CASE("Searchable PDF workflow never replaces output and progress contains no recognized text") {
    auto files = make_fixture_files("%PDF-1.7\nSOURCE\n");
    REQUIRE(!files.root.empty());
    CleanupDirectory cleanup{files.root};
    REQUIRE(write_new_file(files.output, "keep-existing-output"));

    std::string progress_metadata;
    const auto progress = [&progress_metadata](const nudglet::diagnostics::SearchablePdfWorkflowProgress& value) {
        progress_metadata.append(std::to_string(static_cast<int>(value.stage))).push_back(';');
        progress_metadata.append(std::to_string(value.stage_percent)).push_back(';');
    };
    const auto result = nudglet::diagnostics::make_searchable_pdf_from_file(
        request_for(files), options_for_fixture(), progress);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(read_file(files.output) == "keep-existing-output");
    CHECK(progress_metadata.empty());
    CHECK(fs::is_empty(files.private_root));
}
