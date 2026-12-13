// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/markdown_asset_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::MarkdownAssetAuditOptions;
using nudglet::diagnostics::MarkdownAssetAuditReport;
using nudglet::diagnostics::MarkdownAssetFindingKind;
using nudglet::diagnostics::audit_markdown_project;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-markdown-asset-audit-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U, std::memory_order_relaxed)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) return;
        }
        throw std::filesystem::filesystem_error("Could not create the Markdown audit test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_file(const std::filesystem::path& path, std::string_view contents) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::filesystem::filesystem_error("Could not create a Markdown audit fixture", path,
                                                std::make_error_code(std::errc::io_error));
    }
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) {
        throw std::filesystem::filesystem_error("Could not write a Markdown audit fixture", path,
                                                std::make_error_code(std::errc::io_error));
    }
}

[[nodiscard]] bool has_kind(const MarkdownAssetAuditReport& report, MarkdownAssetFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) return true;
    }
    return false;
}

} // namespace

TEST_CASE("Markdown asset audit reports all requested local project issues") {
    TemporaryDirectory temporary;
    const auto root = temporary.path();
    write_file(root / "index.md",
               "# Project\n"
               "![missing](images/not-there.png)\n"
               "![logo](images/logo.svg)\n"
               "[wrong case](Guide.md#good)\n"
               "[missing page](absent.md)\n"
               "[missing anchor](guide.md#unknown)\n"
               "[one](guide.md#good) [two](guide.md#good)\n"
               "[duplicate]: guide.md\n"
               "[duplicate]: guide.md\n"
               "[defined][duplicate]\n");
    write_file(root / "guide.md", "# Good\n");
    write_file(root / "images" / "Logo.SVG", "<svg></svg>");
    write_file(root / "images" / "unused.png", "image");

    const auto result = audit_markdown_project(root);
    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error == nullptr);
    const auto& report = std::get<MarkdownAssetAuditReport>(result);

    CHECK(report.markdown_files_scanned == 2U);
    CHECK(report.image_assets_scanned == 2U);
    CHECK(report.references_scanned >= 7U);
    CHECK(has_kind(report, MarkdownAssetFindingKind::missing_image));
    CHECK(has_kind(report, MarkdownAssetFindingKind::broken_relative_link));
    CHECK(has_kind(report, MarkdownAssetFindingKind::path_case_mismatch));
    CHECK(has_kind(report, MarkdownAssetFindingKind::missing_anchor));
    CHECK(has_kind(report, MarkdownAssetFindingKind::unused_asset));
    CHECK(has_kind(report, MarkdownAssetFindingKind::duplicate_reference));
}

TEST_CASE("Markdown asset audit skips code, comments, and generated dependency trees") {
    TemporaryDirectory temporary;
    const auto root = temporary.path();
    write_file(root / "index.md",
               "`[inline](missing-inline.md)`\n"
               "```md\n[code](missing-code.md)\n```\n"
               "<!-- [comment](missing-comment.md) -->\n"
               "[real](page.md#chapter)\n");
    write_file(root / "page.md", "# Chapter\n");
    write_file(root / "node_modules" / "package" / "ignored.md", "[ignored](missing.md)\n");

    const auto result = audit_markdown_project(root);
    REQUIRE(std::holds_alternative<MarkdownAssetAuditReport>(result));
    const auto& report = std::get<MarkdownAssetAuditReport>(result);

    CHECK(report.markdown_files_scanned == 2U);
    CHECK(report.references_scanned == 1U);
    CHECK(report.findings.empty());
    CHECK(report.limitations.empty());
}

TEST_CASE("Markdown asset audit resolves reference definitions and HTML asset links") {
    TemporaryDirectory temporary;
    const auto root = temporary.path();
    write_file(root / "index.md",
               "[guide]: docs/guide.md#intro\n"
               "[Read][guide]\n"
               "<img src=\"images/hero.png\" alt=\"hero\">\n"
               "<a href=\"docs/guide.md#missing\">missing anchor</a>\n");
    write_file(root / "docs" / "guide.md", "# Intro\n");
    write_file(root / "images" / "hero.png", "image");

    const auto result = audit_markdown_project(root);
    REQUIRE(std::holds_alternative<MarkdownAssetAuditReport>(result));
    const auto& report = std::get<MarkdownAssetAuditReport>(result);

    CHECK(report.references_scanned == 3U);
    CHECK(has_kind(report, MarkdownAssetFindingKind::missing_anchor));
    CHECK_FALSE(has_kind(report, MarkdownAssetFindingKind::missing_image));
    CHECK_FALSE(has_kind(report, MarkdownAssetFindingKind::unused_asset));
}

TEST_CASE("Markdown asset audit checks responsive HTML assets and common local resource tags") {
    TemporaryDirectory temporary;
    const auto root = temporary.path();
    write_file(root / "index.md",
               "<img srcset=\"images/hero-1x.png 1x, images/hero-2x.png 2x\" alt=\"hero\">\n"
               "<picture><source srcset=\"images/missing.webp 1x, images/hero.webp 2x\"></picture>\n"
               "<img srcset=\"images/hero-1x.png 3x\" alt=\"same asset\">\n"
               "<link rel=\"icon\" href=\"icons/site.png\">\n"
               "<script src=\"scripts/missing.js\"></script>\n"
               "<video poster=\"images/missing-poster.png\"></video>\n"
               "<a href=\"/docs/guide.md#intro\">guide</a>\n");
    write_file(root / "images" / "hero-1x.png", "image");
    write_file(root / "images" / "hero-2x.png", "image");
    write_file(root / "images" / "hero.webp", "image");
    write_file(root / "icons" / "site.png", "image");
    write_file(root / "docs" / "guide.md", "# Intro\n");

    const auto result = audit_markdown_project(root);
    REQUIRE(std::holds_alternative<MarkdownAssetAuditReport>(result));
    const auto& report = std::get<MarkdownAssetAuditReport>(result);

    CHECK(report.references_scanned == 9U);
    CHECK(has_kind(report, MarkdownAssetFindingKind::missing_image));
    CHECK(has_kind(report, MarkdownAssetFindingKind::broken_relative_link));
    CHECK(has_kind(report, MarkdownAssetFindingKind::duplicate_reference));
    CHECK_FALSE(has_kind(report, MarkdownAssetFindingKind::missing_anchor));
    CHECK_FALSE(has_kind(report, MarkdownAssetFindingKind::unused_asset));

    MarkdownAssetAuditOptions limited_options;
    limited_options.maximum_references = 3U;
    const auto limited_result = audit_markdown_project(root, limited_options);
    REQUIRE(std::holds_alternative<MarkdownAssetAuditReport>(limited_result));
    const auto& limited_report = std::get<MarkdownAssetAuditReport>(limited_result);
    CHECK(limited_report.references_scanned == 3U);
    CHECK(limited_report.references_truncated);
    CHECK_FALSE(has_kind(limited_report, MarkdownAssetFindingKind::unused_asset));
}

TEST_CASE("Markdown asset audit enforces caller limits and honors cancellation") {
    TemporaryDirectory temporary;
    write_file(temporary.path() / "index.md", "# Home\n");

    MarkdownAssetAuditOptions invalid_options;
    invalid_options.maximum_references = 0U;
    const auto invalid = audit_markdown_project(temporary.path(), invalid_options);
    const auto* invalid_error = std::get_if<OperationError>(&invalid);
    REQUIRE(invalid_error != nullptr);
    CHECK(invalid_error->code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = audit_markdown_project(temporary.path(), {}, cancellation.get_token());
    const auto* cancelled_error = std::get_if<OperationError>(&cancelled);
    REQUIRE(cancelled_error != nullptr);
    CHECK(cancelled_error->code == nudglet::OperationErrorCode::cancelled);

    const auto missing = audit_markdown_project(temporary.path() / "not-a-folder");
    const auto* missing_error = std::get_if<OperationError>(&missing);
    REQUIRE(missing_error != nullptr);
    CHECK(missing_error->code == nudglet::OperationErrorCode::not_found);
}

