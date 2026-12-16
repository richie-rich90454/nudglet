// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/batch_link_extractor.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::BatchLinkExportFormat;
using nudglet::diagnostics::BatchLinkExportOptions;
using nudglet::diagnostics::BatchLinkExtractOptions;
using nudglet::diagnostics::BatchLinkReport;
using nudglet::diagnostics::BatchLinkTextSource;
using nudglet::diagnostics::export_batch_links;
using nudglet::diagnostics::extract_batch_links;
using nudglet::diagnostics::extract_batch_links_from_files;

template <typename T> T value_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-batch-links-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) {
                return;
            }
        }
        throw std::filesystem::filesystem_error("Could not create a temporary test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] std::filesystem::path write(std::string_view name, std::string_view bytes) const {
        const auto file = path_ / std::filesystem::path(name);
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not open temporary test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not write temporary test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return file;
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

TEST_CASE("Batch Link Extractor normalizes, deduplicates, and preserves first-source locations") {
    const std::string text = "Read https://EXAMPLE.com:443/a?utm_source=mail and "
                             "(https://example.com/a), then visit www.example.org/docs.";
    const std::vector<BatchLinkTextSource> sources{{"notes.md", text}};
    const auto report = value_of(extract_batch_links(sources));

    REQUIRE(report.links.size() == 2U);
    CHECK(report.links[0].url == "https://example.com/a");
    CHECK(report.links[0].occurrences == 2U);
    CHECK(report.links[0].first_source == "notes.md");
    CHECK(report.links[0].first_byte_offset == text.find("https://EXAMPLE"));
    CHECK(report.links[1].url == "https://www.example.org/docs");
    CHECK(report.links[1].occurrences == 1U);
    CHECK(report.sources_processed == 1U);
    CHECK(report.candidates_seen == 3U);
    CHECK(report.invalid_candidates == 0U);
    CHECK(report.duplicates_removed == 1U);
}

TEST_CASE("Batch Link Extractor preserves stable input ordering across sources") {
    const std::vector<BatchLinkTextSource> sources{
        {"first.txt", "https://first.example/x https://shared.example/y"},
        {"second.txt", "https://shared.example/y https://last.example/z"},
    };
    const auto report = value_of(extract_batch_links(sources));

    REQUIRE(report.links.size() == 3U);
    CHECK(report.links[0].url == "https://first.example/x");
    CHECK(report.links[1].url == "https://shared.example/y");
    CHECK(report.links[1].first_source == "first.txt");
    CHECK(report.links[1].occurrences == 2U);
    CHECK(report.links[2].url == "https://last.example/z");
}

TEST_CASE("Batch Link Extractor skips invalid candidates but rejects malformed UTF-8 and binary text") {
    const std::vector<BatchLinkTextSource> credentialed{
        {"input", "https://user:pass@example.com/ https://good.example/"}};
    const auto report = value_of(extract_batch_links(credentialed));
    REQUIRE(report.links.size() == 1U);
    CHECK(report.links[0].url == "https://good.example/");
    CHECK(report.candidates_seen == 2U);
    CHECK(report.invalid_candidates == 1U);

    const std::string invalid_utf8("bad \xF0\x28\x8C\x28", 8U);
    const std::vector<BatchLinkTextSource> malformed{{"input", invalid_utf8}};
    CHECK(error_of(extract_batch_links(malformed)).code == OperationErrorCode::invalid_input);

    const std::string binary("text\0https://hidden.example", 27U);
    const std::vector<BatchLinkTextSource> binary_source{{"input", binary}};
    CHECK(error_of(extract_batch_links(binary_source)).code == OperationErrorCode::unsupported);
}

TEST_CASE("Batch Link Extractor enforces source, aggregate, candidate, and unique URL limits") {
    const std::vector<BatchLinkTextSource> source{{"input", "https://one.example/ https://two.example/"}};
    BatchLinkExtractOptions bytes_limit;
    bytes_limit.maximum_source_bytes = 8U;
    CHECK(error_of(extract_batch_links(source, bytes_limit)).code == OperationErrorCode::invalid_input);

    BatchLinkExtractOptions aggregate_limit;
    aggregate_limit.maximum_input_bytes = 15U;
    const std::vector<BatchLinkTextSource> two_sources{{"one", "12345678"}, {"two", "12345678"}};
    CHECK(error_of(extract_batch_links(two_sources, aggregate_limit)).code ==
          OperationErrorCode::invalid_input);

    BatchLinkExtractOptions candidate_limit;
    candidate_limit.maximum_candidates = 1U;
    CHECK(error_of(extract_batch_links(source, candidate_limit)).code == OperationErrorCode::invalid_input);

    BatchLinkExtractOptions url_limit;
    url_limit.maximum_urls = 1U;
    CHECK(error_of(extract_batch_links(source, url_limit)).code == OperationErrorCode::invalid_input);

    BatchLinkExtractOptions invalid_options;
    invalid_options.maximum_urls = nudglet::diagnostics::kBatchLinkMaximumUrls + 1U;
    CHECK(error_of(extract_batch_links(source, invalid_options)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Batch Link Extractor checks cancellation before work") {
    std::stop_source stop_source;
    stop_source.request_stop();
    const std::vector<BatchLinkTextSource> sources{{"input", "https://example.com/"}};
    CHECK(error_of(extract_batch_links(sources, {}, stop_source.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Batch Link Extractor reads only bounded, supported regular text files") {
    TemporaryDirectory directory;
    const auto text_file = directory.write("links.txt", "https://file.example/path\n");
    const std::vector<std::filesystem::path> selected_file{text_file};
    const auto report = value_of(extract_batch_links_from_files(selected_file));
    REQUIRE(report.links.size() == 1U);
    CHECK(report.links[0].url == "https://file.example/path");
    CHECK(report.links[0].first_source == text_file.generic_string());

    const auto unsupported_file = directory.write("image.png", "https://ignored.example/");
    const std::vector<std::filesystem::path> unsupported_selection{unsupported_file};
    CHECK(error_of(extract_batch_links_from_files(unsupported_selection)).code ==
          OperationErrorCode::unsupported);

    const auto large_file = directory.write("large.md", "123456789");
    const std::vector<std::filesystem::path> large_selection{large_file};
    BatchLinkExtractOptions small_file_limit;
    small_file_limit.maximum_source_bytes = 8U;
    CHECK(error_of(extract_batch_links_from_files(large_selection, small_file_limit)).code ==
          OperationErrorCode::invalid_input);

    const auto directory_with_text_extension = directory.path() / "folder.txt";
    std::filesystem::create_directory(directory_with_text_extension);
    const std::vector<std::filesystem::path> directory_selection{directory_with_text_extension};
    CHECK(error_of(extract_batch_links_from_files(directory_selection)).code ==
          OperationErrorCode::invalid_input);

    const auto malformed_file = directory.write("malformed.txt", std::string("\xF0\x28\x8C\x28", 4U));
    const std::vector<std::filesystem::path> malformed_selection{malformed_file};
    CHECK(error_of(extract_batch_links_from_files(malformed_selection)).code ==
          OperationErrorCode::invalid_input);

    const auto missing_file = directory.path() / "missing.txt";
    const std::vector<std::filesystem::path> missing_selection{missing_file};
    const auto missing = extract_batch_links_from_files(missing_selection);
    CHECK(error_of(missing).code == OperationErrorCode::not_found);
}

TEST_CASE("Batch Link Extractor refuses symlinked files when the platform can create them") {
    TemporaryDirectory directory;
    const auto target = directory.write("target.txt", "https://target.example/");
    const auto link = directory.path() / "link.txt";
    std::error_code error;
    std::filesystem::create_symlink(target, link, error);
    if (!error) {
        const std::vector<std::filesystem::path> selection{link};
        CHECK(error_of(extract_batch_links_from_files(selection)).code == OperationErrorCode::unsupported);
    }
}

TEST_CASE("Batch Link Extractor exports bounded plain, CSV, JSON, and Markdown results") {
    const std::string source_name = "input, \"one\"\n.md";
    const std::vector<BatchLinkTextSource> sources{
        {source_name, "https://example.com/?q=a%26b https://second.example/"}};
    const auto report = value_of(extract_batch_links(sources));

    const auto plain = value_of(export_batch_links(report, BatchLinkExportFormat::plain_text));
    CHECK(plain == "https://example.com/?q=a%26b\nhttps://second.example/\n");

    const auto csv = value_of(export_batch_links(report, BatchLinkExportFormat::csv));
    CHECK(csv.starts_with("url,occurrences,first_source,first_byte_offset\r\n"));
    CHECK(csv.find("\"input, \"\"one\"\"\n.md\"") != std::string::npos);

    const auto json = value_of(export_batch_links(report, BatchLinkExportFormat::json));
    CHECK(json.find("\"first_source\":\"input, \\\"one\\\"\\n.md\"") != std::string::npos);
    CHECK(json.find("\"duplicates_removed\":0") != std::string::npos);

    const auto markdown = value_of(export_batch_links(report, BatchLinkExportFormat::markdown));
    CHECK(markdown == "- <https://example.com/?q=a%26b> (1 occurrence)\n"
                      "- <https://second.example/> (1 occurrence)\n");

    BatchLinkExportOptions tiny_output;
    tiny_output.maximum_output_bytes = 1U;
    CHECK(error_of(export_batch_links(report, BatchLinkExportFormat::json, tiny_output)).code ==
          OperationErrorCode::invalid_input);
    tiny_output.maximum_output_bytes = nudglet::diagnostics::kBatchLinkMaximumOutputBytes + 1U;
    CHECK(error_of(export_batch_links(report, BatchLinkExportFormat::json, tiny_output)).code ==
          OperationErrorCode::invalid_input);
}

TEST_CASE("Batch Link Extractor export validates externally constructed reports") {
    BatchLinkReport malformed;
    malformed.sources_processed = 1U;
    malformed.candidates_seen = 1U;
    malformed.links.push_back({"https://one.example/", 1U, "input", 0U});
    malformed.duplicates_removed = 1U;

    const auto result = export_batch_links(malformed, BatchLinkExportFormat::json);
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Batch Link Extractor CSV keeps formula-like source labels inert") {
    const std::vector<BatchLinkTextSource> sources{{"=1+1", "https://example.com/"}};
    const auto report = value_of(extract_batch_links(sources));
    const auto csv = value_of(export_batch_links(report, BatchLinkExportFormat::csv));

    CHECK(csv.find("\"https://example.com/\",1,\"'=1+1\",0\r\n") != std::string::npos);
}

} // namespace
