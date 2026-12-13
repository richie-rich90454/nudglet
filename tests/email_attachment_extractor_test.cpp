// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_attachment_extractor.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::EmailAttachmentExtractorOptions;
using nudglet::diagnostics::extract_email_attachments;
using nudglet::diagnostics::parse_email_attachment_manifest;
using nudglet::diagnostics::verify_email_attachment_manifest_files;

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
            path_ = base / ("nudglet-email-attachments-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code filesystem_error;
            if (std::filesystem::create_directories(path_, filesystem_error)) {
                return;
            }
        }
        throw std::filesystem::filesystem_error("Could not create temporary attachment test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] std::filesystem::path create_directory(std::string_view name) const {
        const auto directory = path_ / std::string(name);
        if (!std::filesystem::create_directory(directory)) {
            throw std::filesystem::filesystem_error("Could not create output directory", directory,
                                                    std::make_error_code(std::errc::file_exists));
        }
        return directory;
    }

    [[nodiscard]] std::filesystem::path write(std::string_view name, std::string_view bytes) const {
        const auto file = path_ / std::string(name);
        std::ofstream output(file, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not write fixture", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not finish fixture", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return file;
    }

    [[nodiscard]] std::string read(const std::filesystem::path& file) const {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            throw std::filesystem::filesystem_error("Could not read extracted attachment", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

  private:
    std::filesystem::path path_;
};

constexpr std::string_view kTwoAttachments =
    "From: sender@example.test\r\n"
    "Message-ID: <message-123@example.test>\r\n"
    "MIME-Version: 1.0\r\n"
    "Content-Type: multipart/mixed; boundary=\"part-boundary\"\r\n"
    "\r\n"
    "This is a preamble.\r\n"
    "--part-boundary\r\n"
    "Content-Type: application/pdf; name*=utf-8''..%2F..%2Fsecret.pdf\r\n"
    "Content-Disposition: attachment; filename*=utf-8''..%2F..%2Fsecret.pdf\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "\r\n"
    "aGVsbG8=\r\n"
    "--part-boundary\r\n"
    "Content-Type: application/octet-stream\r\n"
    "Content-Disposition: attachment; filename=duplicate.bin\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "\r\n"
    "aGVsbG8=\r\n"
    "--part-boundary--\r\n"
    "This is an epilogue.\r\n";

TEST_CASE("Email attachment extraction handles MIME filenames, transfer decoding, and duplicate payloads") {
    TemporaryDirectory temporary;
    const auto input = temporary.write("mail.eml", kTwoAttachments);
    const auto output_directory = temporary.create_directory("output");

    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;
    const auto report = value_of(extract_email_attachments(options));

    REQUIRE(report.messages_scanned == 1U);
    REQUIRE(report.manifest.attachments.size() == 2U);
    CHECK(report.unique_attachments_written == 1U);
    CHECK(report.duplicate_attachments == 1U);
    CHECK(report.manifest.unique_bytes_written == 5U);
    CHECK(report.manifest.attachments[0].source.message_id == "message-123@example.test");
    CHECK(report.manifest.attachments[0].source.source_filename == "mail.eml");
    CHECK(report.manifest.attachments[0].source.input_number == 1U);
    CHECK(report.manifest.attachments[0].original_filename == "../../secret.pdf");
    CHECK(report.manifest.attachments[0].duplicate_of_attachment == std::nullopt);
    CHECK(report.manifest.attachments[1].duplicate_of_attachment == 1U);
    CHECK(report.manifest.attachments[0].output_filename == report.manifest.attachments[1].output_filename);
    CHECK(report.manifest.attachments[0].output_filename.find("..") == std::string::npos);
    CHECK(temporary.read(output_directory / report.manifest.attachments[0].output_filename) == "hello");
    CHECK(std::filesystem::exists(report.manifest_path));

    const auto parsed = value_of(parse_email_attachment_manifest(temporary.read(report.manifest_path)));
    CHECK(parsed.sha256 == report.manifest.sha256);
    CHECK(value_of(verify_email_attachment_manifest_files(parsed, output_directory)));
}

TEST_CASE("Email attachment extraction reads multiple mbox messages and restores mboxrd escapes") {
    TemporaryDirectory temporary;
    const std::string mailbox =
        "From alpha@example.test Mon Jan  1 00:00:00 2024\r\n"
        "From: alpha@example.test\r\n"
        "Message-ID: <first@example.test>\r\n"
        "Content-Type: multipart/mixed; boundary=one\r\n\r\n"
        "--one\r\n"
        "Content-Type: text/plain; name=note.txt\r\n"
        "Content-Disposition: attachment; filename=note.txt\r\n"
        "Content-Transfer-Encoding: quoted-printable\r\n\r\n"
        "line=20one\r\n>From literal\r\n"
        "--one--\r\n"
        "From beta@example.test Tue Jan  2 00:00:00 2024\r\n"
        "From: beta@example.test\r\n"
        "Message-ID: <second@example.test>\r\n"
        "Content-Type: multipart/mixed; boundary=two\r\n\r\n"
        "--two\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Content-Disposition: attachment; filename=second.bin\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\n"
        "AQID\r\n"
        "--two--\r\n";
    const auto input = temporary.write("archive.mbox", mailbox);
    const auto output_directory = temporary.create_directory("extracted");
    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;

    const auto report = value_of(extract_email_attachments(options));
    REQUIRE(report.messages_scanned == 2U);
    REQUIRE(report.manifest.attachments.size() == 2U);
    CHECK(report.manifest.attachments[0].source.message_number == 1U);
    CHECK(report.manifest.attachments[1].source.message_number == 2U);
    CHECK(temporary.read(output_directory / report.manifest.attachments[0].output_filename) == "line one\r\nFrom literal");
    CHECK(temporary.read(output_directory / report.manifest.attachments[1].output_filename) == std::string("\x01\x02\x03", 3U));
}

TEST_CASE("Email attachment extraction rejects malformed transfer data and rolls back earlier outputs") {
    TemporaryDirectory temporary;
    const std::string message =
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=b\r\n\r\n"
        "--b\r\n"
        "Content-Disposition: attachment; filename=good.bin\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\n"
        "aGVsbG8=\r\n"
        "--b\r\n"
        "Content-Disposition: attachment; filename=bad.bin\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\n"
        "not base64!\r\n"
        "--b--\r\n";
    const auto input = temporary.write("broken.eml", message);
    const auto output_directory = temporary.create_directory("output");
    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;

    const auto result = extract_email_attachments(options);
    CHECK(std::holds_alternative<OperationError>(result));
    CHECK(std::filesystem::is_empty(output_directory));
}

TEST_CASE("Email attachment manifests detect changes and output files remain protected") {
    TemporaryDirectory temporary;
    const auto input = temporary.write("mail.eml", kTwoAttachments);
    const auto output_directory = temporary.create_directory("output");
    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;
    const auto report = value_of(extract_email_attachments(options));

    auto manifest_text = temporary.read(report.manifest_path);
    const auto digest_position = manifest_text.find(report.manifest.sha256);
    REQUIRE(digest_position != std::string::npos);
    manifest_text[digest_position] = manifest_text[digest_position] == '0' ? '1' : '0';
    CHECK(std::holds_alternative<OperationError>(parse_email_attachment_manifest(manifest_text)));

    const auto existing_file = output_directory / report.manifest.attachments.front().output_filename;
    const auto before = temporary.read(existing_file);
    const auto second_attempt = extract_email_attachments(options);
    CHECK(std::holds_alternative<OperationError>(second_attempt));
    CHECK(temporary.read(existing_file) == before);

    std::ofstream damaged(existing_file, std::ios::binary | std::ios::trunc);
    damaged << "changed";
    damaged.close();
    CHECK(std::holds_alternative<OperationError>(verify_email_attachment_manifest_files(report.manifest, output_directory)));
}

TEST_CASE("Email attachment extraction traverses attached multipart and message entities") {
    TemporaryDirectory temporary;
    const std::string message =
        "From: sender@example.test\r\n"
        "Message-ID: <outer@example.test>\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=outer\r\n\r\n"
        "--outer\r\n"
        "Content-Type: multipart/mixed; boundary=attached\r\n"
        "Content-Disposition: attachment; filename=forwarded-container.mime\r\n\r\n"
        "--attached\r\n"
        "Content-Type: message/rfc822\r\n"
        "Content-Disposition: attachment; filename=forwarded-message.eml\r\n\r\n"
        "From: forwarded@example.test\r\n"
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=inside\r\n\r\n"
        "--inside\r\n"
        "Content-Type: text/plain; name=inside.txt\r\n"
        "Content-Disposition: attachment; filename=../../inside.txt\r\n"
        "Content-Transfer-Encoding: base64\r\n\r\n"
        "bmVzdGVk\r\n"
        "--inside\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "unmarked\r\n"
        "--inside--\r\n"
        "--attached--\r\n"
        "--outer--\r\n";
    const auto input = temporary.write("nested.eml", message);
    const auto output_directory = temporary.create_directory("nested-output");
    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;

    const auto report = value_of(extract_email_attachments(options));
    REQUIRE(report.manifest.attachments.size() == 2U);
    const auto& record = report.manifest.attachments.front();
    CHECK(record.original_filename == "../../inside.txt");
    CHECK(record.output_filename.find("..") == std::string::npos);
    CHECK(record.source.source_filename == "nested.eml");
    CHECK(record.source.message_id == "outer@example.test");
    CHECK(record.part_number == 5U);
    CHECK(temporary.read(output_directory / record.output_filename) == "nested");
    CHECK(report.manifest.attachments[1].original_filename == "attachment-2.bin");
    CHECK(report.manifest.attachments[1].part_number == 6U);
    CHECK(temporary.read(output_directory / report.manifest.attachments[1].output_filename) == "unmarked");
    CHECK(value_of(verify_email_attachment_manifest_files(report.manifest, output_directory)));
}

TEST_CASE("Email attachment nested traversal enforces depth, part, and decoded-container byte caps") {
    TemporaryDirectory temporary;
    const std::string message =
        "MIME-Version: 1.0\r\n"
        "Content-Type: multipart/mixed; boundary=outer\r\n\r\n"
        "--outer\r\n"
        "Content-Type: multipart/mixed; boundary=attached\r\n"
        "Content-Disposition: attachment; filename=container.mime\r\n\r\n"
        "--attached\r\n"
        "Content-Type: message/rfc822\r\n"
        "Content-Disposition: attachment; filename=forwarded.eml\r\n\r\n"
        "From: forwarded@example.test\r\n"
        "Content-Type: text/plain; name=inside.txt\r\n"
        "Content-Disposition: attachment; filename=inside.txt\r\n\r\n"
        "payload\r\n"
        "--attached--\r\n"
        "--outer--\r\n";
    const auto input = temporary.write("bounded-nested.eml", message);

    SECTION("depth cap") {
        const auto output_directory = temporary.create_directory("depth-output");
        EmailAttachmentExtractorOptions options;
        options.input_files = {input};
        options.output_directory = output_directory;
        options.maximum_nesting_depth = 2U;
        CHECK(std::holds_alternative<OperationError>(extract_email_attachments(options)));
        CHECK(std::filesystem::is_empty(output_directory));
    }

    SECTION("part-count cap") {
        const auto output_directory = temporary.create_directory("parts-output");
        EmailAttachmentExtractorOptions options;
        options.input_files = {input};
        options.output_directory = output_directory;
        options.maximum_mime_parts = 4U;
        CHECK(std::holds_alternative<OperationError>(extract_email_attachments(options)));
        CHECK(std::filesystem::is_empty(output_directory));
    }

    SECTION("per-container byte cap") {
        const auto output_directory = temporary.create_directory("bytes-output");
        EmailAttachmentExtractorOptions options;
        options.input_files = {input};
        options.output_directory = output_directory;
        options.maximum_nested_entity_bytes = 8U;
        CHECK(std::holds_alternative<OperationError>(extract_email_attachments(options)));
        CHECK(std::filesystem::is_empty(output_directory));
    }
}

TEST_CASE("Email attachment nested traversal honors cancellation") {
    TemporaryDirectory temporary;
    const auto input = temporary.write("cancelled-nested.eml", kTwoAttachments);
    const auto output_directory = temporary.create_directory("cancelled-output");
    EmailAttachmentExtractorOptions options;
    options.input_files = {input};
    options.output_directory = output_directory;
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto result = extract_email_attachments(options, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
    CHECK(std::filesystem::is_empty(output_directory));
}

} // namespace
